# Experimental transaction-backed regions

The existing `storam` target and the bounded raw `FileStore` format are unchanged. The optional `storam::paged` CMake target exposes `storam::PagedRegion` from `storam/paged_region.hpp`. Its files have their own headers and journal/transaction sidecars; do not use FileStore to open them or treat this as an on-disk migration.

Configure a separate build with `-DSTORAM_ENABLE_EXPERIMENTAL_PAGED_REGION=ON`. The API remains off in default builds; its background prefetch depth is separately **zero by default**. Explicit opt-in never delegates authority to prefetch: generation and transaction epoch check speculative data before cache insertion. Canceling drops a stale queued request but does not instantly cancel a kernel I/O already issued. A joined worker preserves handle lifetime. The residency counter measures cached page data, not entire process or kernel memory.

On Windows use an NTFS scratch volume that supports sparse files for disposable test backing files, even if source and build outputs are elsewhere. With CMake `-DSTORAM_BUILD_PAGED_REGION_BENCHMARKS=ON`, the acceptance tool takes logical GiB, physically written MiB and a **fresh private NTFS directory**. Treat 128 GiB logical with 64 MiB written as a sparse test, never as 128 GiB of RAM or of verified physical writes.

Commit and recovery tests verify disposable child-process exits and reopens, not durability through all driver failures or a physical power cut. Never point tests or benchmarks at user files. Do not enable prefetch by default or infer a speedup from latency measured after a speculative worker has already finished.

Provenance: reviewed standalone package SHA-256 `EFEDE42DB9292D99B191423070E5AB398034C28622AB58C2AD11C7BCA2355A0D`, isolated bundle commit `32fc5c890a53962a0dc7458d6b2588ef6a4a1a1688e092d3e58489cd93e7339b`. The integration is separate from the existing raw backend and excludes packaged binaries, historical receipts and unreviewed scripts.


## Windows workspace initialization CLI

The optional `storam-paged.exe` gives Windows users a command to initialize a new
workspace using the existing PagedRegion format. Enable both build options:

```powershell
cmake -S . -B build/paged-win -G Ninja -DSTORAM_ENABLE_EXPERIMENTAL_PAGED_REGION=ON -DSTORAM_ENABLE_PAGED_WORKSPACE_CLI=ON
cmake --build build/paged-win --target storam_paged_workspace --parallel 1
# Choose a new backing filename in an existing private local NTFS directory.
& .\build\paged-win\storam-paged.exe init C:\scratch\workspace.stor --capacity-gib 16
```

Use `16` or `128` GiB of **logical file-backed capacity** and, optionally,
`--cache-mib 1..64` (default 4 MiB). The cache option limits retained page data in
this invocation; it is not saved in the file or a process-wide memory limit.
After creation, the command closes and reopens the new backing and checks
generation zero and zero-valued bytes at both ends. One JSON line reports
`logical_bytes`, `page_cache_budget_bytes`, and Windows-reported
`backing_allocated_bytes` for the backing file only. Allocation is `null` if
Windows cannot report it; it is not the file's apparent length, future disk
usage, or space reserved. This command does not increase Windows RAM, reserve
all logical bytes on disk, or modify the pagefile.

Initialization refuses existing files or journal sidecars, parent traversal
(`..`), and parent directories reached through a reparse point, including a
junction. Use an existing, private directory you control. Do not rename or
replace that directory or any ancestor, or change backing or sidecar files,
while the command runs. Ancestor and sidecar checks are observations, not an
atomic no-follow path walk or a claim of protection against concurrent changes;
the library uses exclusive creation to protect an existing target file.
A creation, resize, header, or flush failure can leave an incomplete backing;
the failure diagnostic tells you that any such file was retained. The command
does not remove files or retry on your behalf. A non-sparse-capable volume
such as exFAT is refused before creating backing data.

The optional native test uses `%TEMP%` on a sparse-capable Windows volume; it
does not write dense 16 or 128 GiB data. To test the unsupported-volume path,
invoke the same script from CMake with `-DMODE=exfat` and an explicitly chosen
private exFAT scratch parent, for example:

```powershell
cmake "-DPAGED_CLI=$PWD/build/paged-win/storam-paged.exe" -DMODE=exfat "-DSCRATCH_BASE=E:/private-scratch" -P tests/paged_workspace_cli.cmake
```

### Open a clean workspace and work with bounded payloads

These commands use the generation already committed to a private workspace:

```powershell
& .\build\paged-win\storam-paged.exe write-file C:\scratch\workspace.stor --offset 4294967296 --input C:\scratch\input.bin
& .\build\paged-win\storam-paged.exe read C:\scratch\workspace.stor --offset 4294967296 --count 16
& .\build\paged-win\storam-paged.exe verify-file C:\scratch\workspace.stor --offset 4294967296 --input C:\scratch\input.bin
```

`write-file` explicitly changes the selected workspace in one commit. It
snapshots 1–1,048,576 input bytes before the first write. Only the named
workspace may change; the input stays opened read-only with no write/delete
sharing. `read` returns 1–64 committed bytes as lowercase hexadecimal in JSON;
`verify-file` compares 1–1,048,576 bytes to the supplied input using 64 KiB
chunks, returns exit 3 for mismatch, and does not echo file contents. Offsets
and counts are canonical unsigned decimal; invalid ranges exit before
backing writes. Even read and verify require the library's exclusive native
read/write access to the backing file; they preserve content but do not
support read-only ACLs or guarantee protection from external writable
mappings. The command-line IO operations use a 4 MiB page-cache budget, no
spill and no prefetch. If a no-spill write cannot fit its entire dirty-page set in the
cache, Storam rejects it before staging any bytes from that call; earlier
private writes remain available. This guarantee is specific to dirty-page
admission, not allocation or I/O errors, and does not apply with spill
enabled. This is not a physical RAM or whole-file integrity claim.

The CLI uses the library's explicit `open_clean_existing` path. After native
exclusive acquisition it rejects pending WAL, staging or spill entries and
does not replay or delete them. This is not an atomic defense against an
external process editing the directory; operate only in a private,
quiescent directory. The library's ordinary `open_existing` still performs
recovery. There is no implicit recovery command in this CLI. If a commit
reports an error its outcome may already be committed; do not retry
automatically or delete sidecars to force progress. Investigate or arrange an
explicit recovery first.


### Reproduce the Windows workflow without installing anything

Use PowerShell 7.2 or newer and a trusted `storam-paged.exe` you built locally
from the Storam source. The demo executes this binary; its reported SHA-256
records which bytes ran, not whether the executable is authentic. The
repository and executable may live on E: exFAT, but **the scratch parent must
be an existing private folder on a local fixed NTFS volume**, not a junction or
a drive root. The script checks that you own the parent and that its ACL does
not grant mutation to unrelated identities. On a typical Windows setup you
can create a folder under your local app-data directory for this:

```powershell
$scratch = Join-Path $env:LOCALAPPDATA 'StoramScratch'
if (-not (Test-Path -LiteralPath $scratch)) {
    New-Item -ItemType Directory -Path $scratch | Out-Null
}
.\examples\paged-workspace\windows-usage-demo.ps1 -Cli 'E:\path\to\build\storam-paged.exe' -ScratchRoot $scratch -CapacityGiB 16
```

If you use MinGW and Windows reports a missing runtime DLL, put the matching
MinGW `bin` folder on PATH before calling the demo. It does not install,
download, elevate, change the pagefile, or add system RAM. Optional
`-CapacityGiB 128` changes only the logical size.

Each run exclusively creates its own random, owner/System-only subdirectory
inside the supplied parent. It writes four distinct markers (0, 4, 8 GiB and
the final byte), then one deterministic unaligned 1 MiB payload. Separate
processes verify the bulk bytes, read back all markers **after** all writes,
and confirm an unwritten gap reads as zero. No pre-existing workspace or
input is used. The script removes only its own two plain fixture files and
its exact empty subdirectory. If it sees an unexpected entry, a pending
journal, or cannot confirm its child stopped, it leaves the fixture and
reports the path. If removal of a known file fails, some earlier known files
may already have been removed, and the script reports incomplete cleanup.
It checks existing ancestors for reparse points and verifies ownership and
mutation ACLs on the supplied parent; these checks do not lock any ancestor.
Do not move, rename, remount, or let other processes edit the scratch path
or its ancestors during the run.

The JSON result includes the executable's SHA-256, actual backing file
allocation after each commit, configurable logical capacity, known payload
size, and per-child wall time and peak working set (if Windows reports it).
The wall time includes process startup and is not storage throughput; working
set is not cache usage or system RAM added. The CLI's 4 MiB page-cache **budget**
is reported separately; no peak cache usage is inferred. The 8 MiB allocation
limit applies to the backing file at the sample points, not NTFS metadata,
temporary journal peaks, or any separate tool. For a separate in-process
cache/working-set measurement with 64 MiB written, use the existing
`storam_large_capacity_acceptance` benchmark; its results do not measure
these CLI child processes.
