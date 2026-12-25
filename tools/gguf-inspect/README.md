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

### Optional tensor directory report

Run `storam-gguf-inspect --tensor-directory FILE` to read the bounded
v3 little-endian prefix and tensor descriptors. The default invocation still
reads metadata only. The opt-in report lists each tensor name, shape, raw type
code, and offset relative to the start of the tensor data region.

The opt-in mode accepts up to 4,096 descriptors and 256 KiB of descriptor
bytes, in addition to the metadata limit. Its parser rejects duplicate,
empty, overlong, or non-printable names, ranks outside 1–4, zero dimensions,
and misaligned offsets. It uses alignment 32 when the metadata does not
specify an alignment. If specified, the alignment must be a nonzero uint32
multiple of 8. Unknown type codes are reported as raw values, not treated as supported.

Neither mode reads tensor weights. The directory mode stops before padding.
For machine reading, `--tensor-directory-tsv` emits a header followed by one row
per descriptor in file order. Columns are `index`, `name`, `rank`, `dim1` through
`dim4`, `type_code`, and `relative_offset`. Indices start at zero; unused
dimension columns are empty, not zero. Integers are decimal. The validated
name is literal printable ASCII and cannot contain tabs or line breaks. Read
this as plain tab-separated text without CSV quoting, and accept platform line
endings. A valid empty directory has just the header. A parser refusal emits
no table on stdout; check exit status before trusting output.

The optional `--tensor-summary` mode uses the same bounded parser and reports
rank and raw type-code counts, largest relative offset, and how many descriptors
repeat a previously observed offset. These are descriptive statistics, not
checks for storage aliasing or overlap. The checked logical element total is
the sum of shape products; it reports overflow explicitly and is not a byte
size or runtime-memory estimate.

It does not validate tensor sizes, packed layout, storage overlap or file
extents, and cannot establish that a model can be loaded or run.
