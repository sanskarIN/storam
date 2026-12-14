# Reproduce the Region16 bounded-I/O evidence

The opt-in targets generate disposable inputs in memory. They do not allocate
a 16 GiB file, modify the system pagefile, or use a production dataset.

```
cmake -S . -B build/region16-evidence -DSTORAM_BUILD_REGION16_EVIDENCE=ON -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build/region16-evidence --parallel 2
ctest --test-dir build/region16-evidence -C Release --output-on-failure
```

From the build directory (add `Release/` and `.exe` when applicable):

```
./storam_region16_property_stress 12000 55123
./storam_region16_arithmetic_stress 120000 77391
./storam_region16_pack_bench baseline 2048 31 tail
./storam_region16_pack_bench direct 2048 31 tail
```

The pack stress driver compares exact bytes with an independent per-byte map,
including requests through materialized pages and malformed packs. The
arithmetic test checks range coverage and staging limits against a 128-bit
oracle. CMake skips that oracle when the compiler lacks the integer type; the
other two drivers are still built. The decode-only microbenchmark runs the
map and direct-scan paths over the same synthetic pack. Compare their checksums
before comparing timings. It does not measure hashing, Windows file I/O,
durability, or end-to-end application speed.
