# Storam

Storam's first component is a fixed-capacity, native file-backed byte store,
with no third-party runtime dependencies. It is not virtual memory, a swap
driver, a memory map, or a replacement for physical RAM.

## Build and test

Requires CMake 3.20+ and a C++23 compiler. For Windows x64 MinGW-w64 with
Ninja (run inside a shell with the x64 UCRT toolchain on PATH):

```powershell
cmake -S . -B build/mingw -G Ninja -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=Release
cmake --build build/mingw --parallel 1
ctest --test-dir build/mingw --output-on-failure
```

If using a Windows x64 Visual Studio toolchain instead:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

For Linux:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

## Optional bounded read cache

`CachedFileStore` exclusively owns a FileStore and optionally caches up to 64
4 KiB pages (256 KiB payload plus metadata and allocator overhead). Pass zero
pages to bypass it. Writes go to the backing file and invalidate overlapping
cached pages before I/O, so affected cached data is not retained after a
partial write failure. The cache does not buffer dirty data, allow external
writers, or change the meaning of `sync()`.

## In-process extent allocation

`ExtentAllocator(store.capacity())` partitions a byte range into disjoint
contiguous extents. It uses deterministic lowest-offset first fit. Alignment
is relative to byte zero and must be a power of two from 1 byte through
64 MiB. A zero-length request is invalid; an oversized or fragmented request
returns an empty optional, as does metadata exhaustion (256 live extents) or
exhaustion of the arena's nonreused lease IDs. Released neighbors immediately
form one available gap. Allocation, release, and statistics serialize.

Release requires the exact, live lease from that arena. A copied lease names
the same allocation, not another allocation; only the first release succeeds.
A lease does not release automatically, keep an arena alive, or persist across
processes. Creating an arena does not scan or reserve the backing file, and new
arenas have independent metadata even over the same file. The caller must
coordinate other users of the byte range and concurrent I/O before releasing a
lease. Recycling an extent does not zero its previous bytes. No allocation
metadata is written to disk, and this does not add durability or a file format.

## Leased region store

`RegionStore::create_new(path, capacity)` exclusively creates a fresh backing
file and manages an in-process extent allocator over it. Reads and writes
take a live lease and a byte offset relative to that lease. A stale or foreign
lease throws `std::invalid_argument`; a transfer beyond a valid lease throws
`std::out_of_range`. Both reject even empty spans, before backing I/O. A live
lease accepts empty transfers at its end. Public operations serialize so an
old lease cannot access a new allocation at the same offset.

Before returning a lease, allocation writes zeros through the entire extent
in fixed 4 KiB chunks. If initializing the extent fails, no lease is published
and the allocator remains unchanged; the underlying OS error is preserved and
some unleased bytes may already have changed. A retry zeroes the full extent.
Release only changes the in-process allocator, not the file. Ordinary region
reads and writes preserve FileStore transfer-progress errors, and `sync()`
only requests a backing-file flush.

Lease metadata is volatile. There is no region-store reopen, persistent
allocator catalog, secure erasure, OS isolation boundary, crash recovery, or
extra durability guarantee. Other processes must not mutate backing bytes.

### Bounded batches

`read_batch` and `write_batch` accept up to 64 lease-relative requests and
64 MiB of cumulative requested bytes, counting repeated ranges each time.
Either limit throws `std::length_error`. The entire request list is
validated before any backing transfer, including leases in empty requests.
Execution then follows list order without interleaving operations on the
same RegionStore. Overlapping write ranges and read output buffers are
processed in order; later transfers can overwrite earlier data.

A backing transfer failure stops the batch. `BatchTransferError` preserves
the `std::system_error` code and operation text. `completed_requests()` is
the number of preceding requests that completed, counting preceding empty
ones. `confirmed_bytes_in_request()` is the confirmed prefix of the failing
request, not an exact count of its possible side effects. Later requests are
not issued. No bytes are rolled back and no implicit flush occurs. The caller
must supply valid buffers and prevent concurrent mutation of request storage
or buffers throughout the call.

### Bounded overlap-safe copy

`copy(source, source_offset, destination, destination_offset, length)` copies
within one RegionStore using at most 4 KiB of scratch. Both complete ranges
are checked before I/O, under the same lock used for the transfer. Identical
ranges and empty transfers are no-ops after validation. Overlap within one
lease has memmove-style semantics on success. No other operation on this
RegionStore interleaves the copy.

On an I/O failure, `RegionCopyError` preserves the OS error and identifies
whether the failing chunk was being read or written. `completed_bytes()` is
the number of bytes in fully written chunks: a leading prefix in ascending
order, a trailing suffix in descending order. `failed_chunk_offset()` is
relative to the requested copy range, and `failed_chunk_size()` is the
size of that chunk. A failed write can additionally have confirmed a prefix
of that chunk, reported as `confirmed_in_failed_chunk()`; a failed source
read always reports zero here and does not write that chunk. Other bytes can
have been affected by an unsuccessful native write. This is not atomic,
rollback-capable, durable, or safe to retry blindly after overlap.

### Bounded byte fill

`fill(lease, offset, length, value)` assigns one byte value over the
specified range without requiring a caller buffer. It validates the live
lease and complete range before I/O, including empty fills. The operation
serializes with other operations on the same RegionStore and uses a fixed
4 KiB pattern. A valid zero-length fill issues no backing transfer.

On failure, `TransferError::confirmed_bytes()` includes all earlier complete
chunks and the confirmed prefix of the failing write. As with regular write,
an unsuccessful native call may have affected more bytes than reported.
Fill does not imply rollback, atomicity, an implicit flush, or durability.
Allocation still withholds the lease until internal zero initialization has
succeeded and reports initialization failures as a backing error without
public transfer progress.

### Conditional update

`write_if_equal(lease, offset, expected, replacement)` compares the current
region bytes with `expected` and writes `replacement` only on a complete
match. The buffers must have equal lengths. The operation validates the lease
and entire range before I/O, compares with at most 4 KiB of scratch and
holds the same RegionStore lock throughout. An empty validated update
returns true without I/O. A mismatch returns false and performs no writes.

A comparison I/O failure preserves the underlying `std::system_error` but
does not report private read progress as replacement progress; no write has
started. If replacement fails, the usual `TransferError` reports its
confirmed prefix and other bytes may have changed. This prevents in-process
interleaving through the same RegionStore; it is not a storage transaction,
cross-process compare-and-swap, durability guarantee, or constant-time
comparison. Callers must keep both input buffers valid and unchanged
through the call.

### Opt-in cache for regions

The named `RegionStore::create_new_cached(path, capacity, cache_pages)`
opts into the existing write-through read cache using up to 64 pages of
4 KiB. The original two-argument factory and an explicit zero page count
keep the direct file path.
`cache_stats()` reports the store-wide backing cache counters (all zero for
the direct path). They count attempted absolute file-page lookups, not leases
or disk I/O. A failed refill counts as a miss; a full cache can evict its
LRU page even if the refill fails. Invalidation is not a capacity eviction.
Multiple leases can
share a cache page. Every write, fill, copy destination, batch write and
allocation zeroing goes through the same backing owner and invalidates
touched pages before writing, including on partial failure. A stale or
foreign lease is still rejected before any backing call.

Cached reads report only bytes already copied into the calling operation's
buffer, not partial fills of an internal page. A miss reads the full in-file
page, so a small cached read can fail where a narrow direct read would not;
only the checked slice is returned. The copy and conditional
update APIs continue to distinguish private read work from confirmed writes.
Cache settings are in-process only. There is no dirty writeback, changed
file format, performance, transaction, or added durability guarantee.

### Resume a trusted region layout

`RegionStore::resume_existing(path, capacity, layout, leases, cache_pages = 0)`
opens an existing private regular file with exactly the supplied capacity.
That check validates length, not file identity, checksums, or crash consistency.
Provide up to 256 disjoint positive-length `{offset, length}` extents, in any
order. Invalid layouts fail before opening the file. Successful reopen leaves
file bytes unchanged and replaces the output vector with fresh leases in
input order. Failed validation or checked open leaves the output unchanged.
Old leases cannot be reused. Unlisted bytes are free, and later allocations
still zero their ranges. No layout is persisted, inferred, authenticated, or
crash-recovered. Keep the layout with your own trusted application metadata,
do not add concurrent writers, and ensure it belongs to the backing file.

## Transfer failures

A FileStore or CachedFileStore read/write I/O failure throws `storam::TransferError`,
a `std::system_error` subclass that preserves the existing error code and
operation text. Its `confirmed_bytes()` returns a lower bound on the contiguous
prefix transferred: an unsuccessful native call can affect additional bytes.
With the read cache enabled it counts only bytes copied into the caller's
buffer, not bytes partially read into a private cache page. A cache-disabled
read and write-through operations report the backing FileStore's progress.
This is not rollback, atomicity, or a durability guarantee. Bounds errors still
throw `std::out_of_range` before I/O; creation, opening, and sync retain their
existing error contracts.

## File contract

- `storam::FileStore::create_new(path, bytes)` exclusively creates a new file
  with 1 byte to 64 MiB of logical capacity. It never truncates an existing
  file. Creation writes zero-valued bytes throughout the requested capacity in bounded
  chunks. A failed creation may leave an incomplete file at that path; Storam
  does not delete it implicitly.
- `open_existing(path)` opens a regular file read/write and uses its actual
  length as capacity. The file is a raw byte array without a header, checksum,
  or identity marker; only open a file you intend to use as writable storage.
  Windows device namespace paths are rejected. Use the checked overload
  `open_existing(path, expected_capacity)` to reject both shorter and longer
  files, including short files left by failed initialization. A matching length
  does not validate contents, identity, or same-length partial writes.
- `read` and `write` use byte offsets and spans. A range outside capacity throws
  `std::out_of_range` before I/O. Empty spans are accepted at any valid offset,
  including the end. Bad sizes/paths throw `std::invalid_argument`; OS and
  short-transfer errors throw `std::system_error`. On I/O error a transfer may
  partially modify the output buffer or file, with no rollback.
- Read, write, and sync are serialized within one instance. Concurrent lifetime
  changes and external file changes are unsupported. Windows holds a
  non-sharing handle; POSIX does not enforce cross-process exclusion.
- `sync()` requests an OS flush of file data (`FlushFileBuffers` or `fsync`).
  Destruction closes the handle; it does not call sync. Sync is not transaction,
  atomic update, directory durability, or a guarantee against all power losses.

The current capacity ceiling is an intentionally bounded prototype limit, not a
benchmark result or a claim about the largest usable backing file.

Design context: [initial decision](docs/adr/0001-bounded-file-store.md) and
[Windows memory and I/O research](docs/research/windows-memory-and-io.md).
