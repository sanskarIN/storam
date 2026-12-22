# Fixed Qwen local logit qualification

This streams captured output; it cannot attest a model URI, file, binary,
tokens, CPU, or successful process exit. It does not load model or backing
weights, tokenize, sample, or generate text.

Supply exactly six raw stdout files in this order: staged Storam batch,
staged Storam split, direct authenticated Storam batch, direct authenticated
Storam split, pinned stock llama.cpp batch, same stock split. Batch is four
tokens at once; split feeds three then one. All inputs must be fresh guarded
Windows processes on the exact independently SHA-pinned Qwen2.5-Coder 1.5B base
GGUF, fixed token IDs 16,100,1000,151000 at positions 0..3, no BOS/EOS,
tokenizer or sampling, CPU-only, single-thread and F32 KV with stock flash
attention off. Save raw stdout and stderr separately without re-encoding.

Before comparison separately validate source/binary/installed model SHA-256,
successful producer exits, exact modes, and raw artifact SHA-256. Check
authenticated_direct and zero workspace payload for direct, pinned provider
and no fallback for staged, exact full stock revision for the reference.
Do not substitute missing inputs. This tool cannot establish raw file custody.

Expect exactly 151,936 newline-terminated finite binary32 values per capture
in token-ID order (LF or CRLF), no headers. The control rejects malformed,
overlong, nonfinite, clipped and extra input before reporting, streams all
inputs once with fixed line buffers, computes max/mean/RMS absolute errors
and top-1/top-10 overlap with ascending token-ID ties. Same-mode native
staged/direct must match bitwise, including signed zero. Within each native
provider its batch/split exploratory tolerance is
1e-5 + 2e-6 * max(abs(a),abs(b)); this is not a stock threshold.
Stock comparisons and reference batch/split drift remain observational until
an independent numerical acceptance threshold is justified and preregistered.
Exit 0 means valid inputs and native consistency, not stock parity. Exit 1
rejects input or report write errors; exit 2 indicates failed native checks.

Use a new guarded scratch build; do not change the previous partial build.
Configure -DSTORAM_BUILD_QWEN_PARITY=ON -DBUILD_TESTING=ON, leave
STORAM_ENABLE_TOKEN_ADAPTER off for this comparator-only build, and build
only storam_qwen_parity serial. Run ctest --test-dir BUILD --output-on-failure
-R '^storam_qwen_parity_control$' once for the synthetic controls.
Supply the six raw stdout paths after the six approved producer runs.
Any heavier stage is subject to the original root-approved RAM/disk guards.
