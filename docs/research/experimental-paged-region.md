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
