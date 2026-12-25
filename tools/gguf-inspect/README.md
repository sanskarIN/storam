# Optional GGUF metadata inspection

Enable `-DSTORAM_BUILD_GGUF_INSPECT=ON` to build `storam-gguf-inspect`.
The separate opt-in tool uses only the standard library. It has no runtime,
model download, or integration with FileStore. The default build is unchanged.

```powershell
cmake -S . -B build/gguf-inspect -G Ninja -DCMAKE_CXX_COMPILER=g++ -DSTORAM_BUILD_GGUF_INSPECT=ON
cmake --build build/gguf-inspect --parallel 1
ctest --test-dir build/gguf-inspect --output-on-failure
.\build\gguf-inspect\tools\gguf-inspect\storam-gguf-inspect.exe path-to-file.gguf
```

Inspect only explicitly selected, regular files you can read. The tool opens
the file read-only and uses a bounded sequential parser for the little-endian
version 3 header and metadata (wire format reference: [GGUF specification](https://github.com/ggml-org/ggml/blob/master/docs/gguf.md)).
It consumes at most 8 MiB of prefix, accepts at most 4,096 metadata entries,
and declines header tensor counts above one million. It bounds array counts
and rejects nested arrays, unsafe architecture identifiers, duplicate keys,
and unsupported, too large, or truncated representations. It reports an
architecture name, if present, with any valid architecture-scoped context,
embedding and block counts. Selected dimensions must be positive and bounded
unsigned 32-bit fields; missing fields are not inferred or defaulted. The
program does not print arbitrary metadata values such as tokenizer text.

The parser stops after the metadata; it does not parse tensor descriptors,
read weight payload on a well-formed input, seek to weights, map the file,
or infer. Reads declared as metadata by malformed input may walk into later
bytes but cannot exceed the same prefix budget. The tool is a non-mutating
inspection, not an atomic snapshot or proof of no concurrent modification.
The announced tensor count and dimensions are not authenticated, layout
verified, or compatibility-checked. An 8 MiB budget may reject otherwise
legitimate large tokenizer metadata. This deliberately limited tool cannot
certify a 32 GiB model, determine RAM requirements, or enable inference.
Tests use small invented metadata strings only, never real models.
