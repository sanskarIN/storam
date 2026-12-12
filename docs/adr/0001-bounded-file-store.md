# ADR 0001: bounded, offset-based file store for the first prototype

Status: accepted for the first user-space milestone increment; not a claim
that a prototype, benchmark, or 128 GB target has already passed.

## Decision

Expose explicit logical byte offsets with bounded read/write operations.
Do not expose raw pointers into file views at this stage, alter the system
page file, or pretend that storage capacity is RAM. The first store owns
one exclusively created file, uses a fixed-size initialization buffer,
checks interval and OS-offset arithmetic, and serializes I/O. Keep file
lifecycle, error context, and explicit flush separate from the public
logical size. A new store must not truncate an existing pathname.

For Windows, use ordinary user-space buffered file I/O. Begin with a
small cap and initialize bytes explicitly: file extension alone is not a
portable promise of zero data. Only test reopening and integrity after
explicit sync and close. Sync is not a crash-atomic transaction. Document
errors before introducing page-cache eviction, dirty-page transactions,
or asynchronous work. Shared access by other processes is outside the
first prototype's ownership model unless explicitly tested.

C++23 and CMake are the project baseline; prefer standard-library test and
benchmark tools. Keep platform handle details private, and never use
runtime cache, driver, registry or system page-file settings as part of
normal development.

## Why not directly promise a larger RAM allocation?

Virtual address reservation, commitment, and current working set are
different measures. A file-backed view can also fault in physical pages
and consume OS-managed cache. A very large logical span does not prove
data is readable or durable across it. Windows volume capabilities vary;
do not assume sparse files, hard links or allocation behavior from an
NTFS machine apply to exFAT. Direct mapped I/O is an honest **comparison
baseline**, not an automatically lower-memory or faster implementation.

- [VirtualAlloc reservation and commitment](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-virtualalloc)
- [File extension semantics](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-setendoffile)
- [FlushViewOfFile durability limits](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-flushviewoffile)
- [Windows filesystem features](https://learn.microsoft.com/en-us/windows/win32/fileio/file-system-functionality-comparison)

## Verification and progression

1. Small native tests: exclusive create leaves existing data unchanged,
   boundary arithmetic (including overflow), zero/round-trip integrity,
   persistence after reopen, serialized concurrent I/O, native error
   propagation and ownership cleanup. Use unique test paths only.
2. Tiny reproducible benchmark: use the same bytes and access trace for
   in-memory, buffered file, and mapped file paths; separate write,
   read and flush timing, record repetitions and observed cache state.
   Prefer median and tail latency to a single speed number.
3. Track logical extent, touched bytes and on-disk allocation separately.
   Record process working set, private commit, CPU and operating-system
   cache caveats. Advance physical-write and logical-capacity tests one
   bounded tier at a time, only on a suitable volume and with sufficient
   disk and memory. Reserve 128 GB as a future verification target, not
   as a property of this slice.
