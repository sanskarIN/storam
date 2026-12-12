# Bounded file-store benchmark

Opt-in comparison of Storam's FileStore with a preallocated vector using the
same fixed trace. Run in a private writable scratch directory. The program
removes its own files after successful trials; a failing trial may retain
its backing file.

Windows x64 (verified with MinGW GCC 16.2 and Ninja):

```powershell
cmake -S benchmarks -B bench-build -G Ninja -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=Release
cmake --build bench-build --parallel 1 --target storam_benchmark
ctest --test-dir bench-build --no-tests=error -R "^storam_benchmark_integrity$" --output-on-failure
Set-Location bench-build
.\storam_benchmark.exe . > benchmark.csv
```

Windows x64 (alternative Visual Studio generator):

```powershell
cmake -S benchmarks -B bench-build -A x64
cmake --build bench-build --config Release
ctest --test-dir bench-build -C Release --output-on-failure
Set-Location bench-build
.\Release\storam_benchmark.exe . > benchmark.csv
```

Linux:

```sh
cmake -S benchmarks -B bench-build -DCMAKE_BUILD_TYPE=Release
cmake --build bench-build
ctest --test-dir bench-build --output-on-failure
cd bench-build
./storam_benchmark . > benchmark.csv
```

The optional `--verify` runs one pair. The default runs four, alternating
backend order. Capacity is 1 MiB. A fixed seed drives 128 aligned writes and
128 reads of 4 KiB each (repeats allowed). Writes precede reads; all four pairs
produce 6 MiB of application writes including file initialization, excluding
storage amplification. Setup includes zero-initialization; writes, file sync,
and warm reads are measured separately. RAM sync is not applicable. The trace
and verification buffers are prepared outside timing; the entire final image
and individual read observations must match a model and fixed diagnostic
FNV-1a checksums. Final image verification is not timed.

This does not measure cold reads, crash durability, mapping, RAM pressure,
concurrency, or large file performance. Report raw trials with platform,
filesystem, compiler, and the tested capacity.
