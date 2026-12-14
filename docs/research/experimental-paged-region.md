# Experimental transaction-backed regions

The existing `storam` target and the bounded raw `FileStore` format are unchanged. The optional `storam::paged` CMake target exposes `storam::PagedRegion` from `storam/paged_region.hpp`. Its files have their own headers and journal/transaction sidecars; do not use FileStore to open them or treat this as an on-disk migration.

Configure a separate build with `-DSTORAM_ENABLE_EXPERIMENTAL_PAGED_REGION=ON`. The API remains off in default builds; its background prefetch depth is separately **zero by default**. Explicit opt-in never delegates authority to prefetch: generation and transaction epoch check speculative data before cache insertion. Canceling drops a stale queued request but does not instantly cancel a kernel I/O already issued. A joined worker preserves handle lifetime. The residency counter measures cached page data, not entire process or kernel memory.

On Windows use an NTFS scratch volume that supports sparse files for disposable test backing files, even if source and build outputs are elsewhere. With CMake `-DSTORAM_BUILD_PAGED_REGION_BENCHMARKS=ON`, the acceptance tool takes logical GiB, physically written MiB and a **fresh private NTFS directory**. Treat 128 GiB logical with 64 MiB written as a sparse test, never as 128 GiB of RAM or of verified physical writes.

Commit and recovery tests verify disposable child-process exits and reopens, not durability through all driver failures or a physical power cut. Never point tests or benchmarks at user files. Do not enable prefetch by default or infer a speedup from latency measured after a speculative worker has already finished.

Provenance: reviewed standalone package SHA-256 `EFEDE42DB9292D99B191423070E5AB398034C28622AB58C2AD11C7BCA2355A0D`, isolated bundle commit `32fc5c890a53962a0dc7458d6b2588ef6a4a1a1688e092d3e58489cd93e7339b`. The integration is separate from the existing raw backend and excludes packaged binaries, historical receipts and unreviewed scripts.
