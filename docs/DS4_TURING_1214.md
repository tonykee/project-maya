# DeepSeek V4.1 Flash 1214 Maya-XS optimizations on Turing TP2

## Scope and status

The measured deployment used two GeForce RTX 2080 Ti cards with 22 GiB each, a Xeon E5-2696 v4 (22 physical cores), CUDA 12.8, SM75, Maya-XS GGUF and a 393216-token maximum context. The validated engine was built from 1d975b7f869920c550ad9a0d29d088351f3daeea with the experimental source changes. The production executable SHA-256 was 24041e1544b7dbc2cc76ef6a6cc7860a16fcc38db5820ae360a8c616f55c42df.

This branch ports those changes onto upstream main 51748ca0 (Maya 1.2.35). Upstream changes to prompt scratch aliasing, the parallel drafter, EXL3 token overlap, Blackwell/multi-head attention and profiling are retained. The performance tables describe the tested production revision; the main-based port requires its own full-model A/B before production use. New tuning switches are opt-in, with CUDA-only kernels gated out of portable backends.

## Changes

1. Keep the TP2 prompt ring and attention scratch in expert slots lent during prefill, restoring the slots before decode. Keep an immutable host expert mirror and use mapped views of the member-specific down projection during flow/restore. This recovered about 272 GPU expert slots per card on the measured configuration.
2. Use exact AVX2 Q8_K quantization after checks and fixed IQ1_S loops for 5120/2304 widths on the CPU lane. Keep the physical-core pool and the original fallback paths.
3. Losslessly rearrange eligible Q6_K dense matrices in a way suited to SM75, and use guarded SM75 packed-index, sparse-attention and top-k selection. The weight format, candidate limits and selection ordering are preserved.
4. Use exact segmented top-k=20 sampled selection for the covered vocabulary and sampling conditions, including the speculative bonus draw; stop subsequent draft-head rows at the existing confidence cut and permit sampled retry after an empty draft.
5. Use validated existing GPU expert pair/persistent-grid settings and FP32 AR2/HC post fusion. In the GGUF T=1 path, move the CPU response wait after device-local down rows and before the original combine.
6. Preserve an optional 192-token restore point beside the 512-token point for long reused prefixes.

The GGUF wait-order benchmark compared both implementations on each GPU across 84 combinations of widths, expert formats, resident counts and signal delays. Each card passed 1,290,240 bitwise output comparisons. For 120–400 us simulated CPU response delay, the median saving per layer was about 29–33 us; the ready-response cases were essentially unchanged. The separate expert grid/pair tests, FP32 reduction and fused post tests also compared complete exact outputs.

## Single-session results

High reasoning, temperature 0.6, top-k 20, top-p 0.95. Rates are total emitted tokens divided by generation time across all engine segments; elapsed times include prompt input. The primary groups contained ten bilingual development tasks each. A qualifying request stops naturally, passes the content checks and exceeds 50 tok/s. Output lengths, dynamic expert cache and thermal state vary across runs.

| Workload | Initial median | map1 median | Final median | Qualifying final requests | Final weighted tok/s | Final sum of elapsed seconds |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Short | 47.33 | 58.20 | 61.41 | 9/10 | 63.12 | 109.06 |
| Reused 26K | 44.30 | 55.92 | 60.89 | 9/10 | 60.31 | 147.05 |
| Reused 96K | — | 55.00 | 57.45 | 9/10 | 57.95 | 162.00 |
| Independent Beacon 36K | — | 52.02 | 54.76 | 8/10 | 53.04 | 219.09 |
| Fresh independent Atlas 37K | — | — | 54.80 | 9/10 | 54.08 | 360.74 |

All 30 primary tasks passed their content checks. The original Beacon group had a slow request and a 1536-token capped response; supplemental natural-stop runs gave 54.53 and 52.34 tok/s respectively. All ten fresh Atlas requests exceeded 50 tok/s, with one Unity test initialization issue conservatively excluded from the pass count. The first capacity request processed 386127 input tokens (96173 reused; 480.94 s end to end); the next reused 385935 input tokens and generated at 61.49 tok/s in 4.705 s end to end. The lookup answers were correct.

Vision, tool round-trip, streaming, greedy, other top-k, penalties, logit bias and subsequent-turn reuse were checked. Repeated tests did not change fan, clock or power settings, and thermal throttling was observed. The measured data is a workload distribution, not a minimum for every possible prompt.

## Reproduction

A separate CUDA build, with the GGML source checkout supplied if needed:

```sh
cmake -S . -B build-turing -G Ninja -DCMAKE_BUILD_TYPE=Release -DMAYA_ENABLE_CUDA=ON -DCMAKE_CUDA_ARCHITECTURES=75 -DMAYA_NATIVE_EXPERTS=ON -DMAYA_BUILD_TESTS=ON -DMAYA_GGML_DIR=/path/to/llama.cpp
cmake --build build-turing --target maya-ds4 ds4_gguf_test -j4
```

Use the same GGUF Maya-XS pack and the original model weights. Engine options for the measured run: `--tp 2 --max-context 393216 --dspark on --prefill-chunk 8192`. The optional ablation direction was loaded with default off; it is not part of these changes. The environment overrides relative to the original deployed configuration were:

```json
{
  "MAYA_DS4_LANE_PAR_QUANT": "0",
  "MAYA_DS4_CPU_PREPARE_ROWS": "1",
  "DS4_AHEAD": "0",
  "MAYA_DS4_KEEP_RAM_COPY": "1",
  "MAYA_DS4_EXACT_Q8K": "1",
  "DS4_CACHE_DECAY": "0.4",
  "DS4_CACHE_MARGIN": "1.02",
  "DS4_CACHE_INFLIGHT": "25",
  "DS4_CACHE_THREADS": "2",
  "MAYA_DS4_HC_MIX_SPLIT": "2",
  "MAYA_DS4_KV_ONE": "1",
  "MAYA_DS4_FIN_FOLD": "1",
  "MAYA_DS4_DECODE_TRIM": "15",
  "MAYA_DS4_RESTORE_TAIL": "512",
  "DS4_EXTRA_TAIL": "192",
  "MAYA_DS4_RESTORE_POINTS": "6",
  "DS4_DSPARK_SAMPLE": "1",
  "MAYA_DS4_DSPARK_CUM": "0.45",
  "DS4_FLOW_TP": "1",
  "MAYA_DS4_TP_BORROW": "1",
  "MAYA_DS4_FLOW_COPY_DMA": "1",
  "MAYA_DS4_TP_CHECK": "1",
  "MAYA_DS4_HC_FUSE": "2",
  "MAYA_DS4_HC_MSN": "1",
  "MAYA_IQ_Q6_LPR8": "1",
  "MAYA_DS4_Q6_TILE": "1",
  "DS4_INDEX_TURING": "8",
  "DS4_ATTN_TURING": "3",
  "MAYA_DS4_IQ1_SHAPES": "1",
  "MAYA_DS4_FAST20": "1",
  "MAYA_DS4_TP_DRAFT_CUT": "1",
  "MAYA_DS4_DRAFT_RETRY": "1",
  "DS4_TOPK_TURING": "1",
  "MAYA_DS4_TP_WORK": "1",
  "MAYA_DS4_TP_GATHER": "1",
  "MAYA_IQ_DN_PAIR": "1",
  "MAYA_DS4_IQ_PERSIST": "1",
  "DS4_AR2_DECODE": "1",
  "DS4_AR_POST": "1",
  "MAYA_DS4_MOE_DOWN_WAIT": "1"
}
```

The table in [SETTINGS.md](SETTINGS.md) covers the new switches. To revert, restore the previous engine binary and original configuration. Do not replace a working live engine before measuring the new executable on the intended hardware. Benchmark in an idle service window, keep the same model and settings on both arms, record per-request prompt reuse, output length, elapsed time and natural-stop/content verdicts.

## Unretained experiments

Alternative confidence thresholds, adaptive draft scheduling, shorter draft blocks, large extra pinned down-weight copies, huge pages, CPU worker scheduling and short sleep policies, generic GPU stream waits, and global cache-slot redistribution were measured. None were selected for this profile due to inconsistent gains, memory pressure, or tail latency. A separate router-row-size benchmark indicated a possible future shape-specific improvement, which is not enabled here.


## Main-based port validation (1.2.35)

Code commit 92b23574 was transplanted onto 51748ca0; all seven merge conflict sites were reconciled while retaining upstream behavior. The CUDA SM75 build of both maya-ds4 and ds4_gguf_test succeeded. The production GGUF pack's metadata was accepted by the new executable.

| Check | Result |
| --- | --- |
| HIP CUDA-name/attribute compatibility lint | Passed |
| Intel source-pass unit/configure tests | 5/5 passed |
| Qwen4 documentation parity inventory | Passed |
| CUDA 12.8, SM75, maya-ds4 and ds4_gguf_test build | Passed |
| CPU lane check (IQ1_S and IQ2_XXS, four threads, exact Q8_K and shape options) | Passed |
| CUDA ds4_gguf_test --index-ref with DS4_INDEX_TURING=8 and DS4_TOPK_TURING=1 | Passed, 0 failed |
| CUDA ds4_gguf_test --trims | Passed, 0 failed |

The original two-card delayed CPU-response benchmark was bit-exact on the measured production revision. Its test program also links against the main-based port's CUDA objects; the separate test context had only 48 MiB free, below the test's 64 MiB admission threshold, so it did not execute on the live host. The production service was maintained during these checks. Full-model A/B on the port and real AMD, Intel and Metal hardware validation are still needed before claiming cross-backend or new-main performance.
