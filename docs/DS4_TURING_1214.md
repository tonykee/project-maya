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

The original two-card delayed CPU-response benchmark was bit-exact on the measured production revision. Its test program also links against the main-based port's CUDA objects; the separate test context had only 48 MiB free, below the test's 64 MiB admission threshold, so it did not execute on the live host. The production service was maintained during these checks. The subsequent full-model A/B on the port is recorded below. Real AMD, Intel and Metal hardware validation remains pending.

### Full-model A/B, prefill, and long-prefix reuse

The 1.2.35 port at 711bb34e was exercised on the same two GPUs with the same GGUF, 384K context, high reasoning and default temperature 0.6 as the validated downwait101 deployment. Each temporary trial used a separate service configuration and synthetic slot store. The prior deployment was restored between trials.

| Workload | Production median decode tok/s | Port median decode tok/s | Port requests >50, correct and natural stop | API wall time, production / port (s) |
| --- | ---: | ---: | ---: | ---: |
| Short, 10 prompts | 61.41 | 64.52 | 10/10 | 109.06 / 118.84 |
| Reused 26K, 10 prompts | 60.89 | 59.54 | 9/10 | 147.05 / 149.34 |
| Reused 96K, 10 prompts | 57.45 | 57.76 | 9/10 | 162.00 / 159.11 |
| Independent Atlas 37K, 10 prompts | 54.80 | 54.92 | 9/10 | 360.74 / 787.25 |

All 30 main prompts were correct. Image, tool call, multi-turn, streaming, greedy, top-k, penalty and logit-bias checks passed. All 10 Atlas requests exceeded 50 tok/s. Manual review marked one Unity initialization-order example incorrect and confirmed the Lua answer's correct manual move for a case that failed the automated keyword check. The port's default restore policy caused the 37K prompts to reread their shared prefix, explaining the wall-time regression.

| Prompt fill scenario | Newly read tokens | Production prompt time / tok/s | Port default prompt time / tok/s |
| --- | ---: | ---: | ---: |
| Cold 26K | 26,605 | 31.17 s / 853.53 | 33.46 s / 795.02 |
| Cold 96K | 96,365 | 108.96 s / 884.43 | 102.12 s / 943.64 |
| 386,127 input, 96,173 reused | 289,954 | 475.70 s / 609.53 | 407.43 s / 711.67 |

Prefill throughput is newly read tokens divided by engine prompt-processing time, including applicable restore overhead. With the previous production build, a different question at the 386K tail reused 385,935 tokens, took 2.56 seconds for prompt processing and 4.71 seconds end-to-end, and decoded at 61.49 tok/s. With the port's default policy a different second question reused only 96,173 tokens and took 398.60 seconds end-to-end.

For long shared-prefix workloads on this host, set the existing 1.2.35 environment option in addition to the profile above:

```json
"MAYA_DS4_RESTORE_TAIL_AUTO": "0"
```

The default adaptive policy logged a tail-stop cost of 7.5 times the time per token of a long read, and subsequently omitted tail restore points. Setting the option to zero keeps them on every read. Three different 37K follow-up questions with this setting reused 36,912 tokens each, with 2.65–2.66 s prompt processing, 56.59–64.41 tok/s decode, and 12.53–21.94 s end-to-end. All three answered correctly and ended naturally. This 37K retest inherited a nice +5 process priority by mistake, so its decode-speed differences cannot be attributed solely to the option. The following new 386K pair and restored production used normal nice 0. A first 386K retest exactly matched prior individual prompts and demonstrated full-cache recovery. A separate pair of genuinely new tail questions was used to test shared-prefix reuse.

| New 386K tail question, adaptive omission disabled | Reused / input tokens | Prompt processing (s) | Decode tok/s | API wall time (s) |
| --- | ---: | ---: | ---: | ---: |
| New question 1 | 96,173 / 386,127 | 331.22 | 45.86 | 335.49 |
| Different question 2 | 385,935 / 386,127 | 2.20 | 58.71 | 4.20 |

Both answers were correct and stopped naturally. The first actually read 289,954 new tokens (875.41 tok/s) and created a tail checkpoint. The second hit 99.95% of its input, exceeding the 98% reuse threshold and reading only 192 new tokens. The first question's decode speed was below 50 tok/s. This two-request check establishes shared-prefix recovery at near capacity. A broader distribution of decode speed at near capacity requires a larger set of prompts. The main three groups and full Atlas comparison used the port defaults. The focused 37K and 386K reuse retests used the added setting.

The validated downwait101 production build remains selected. Use the extra option when evaluating the port for workloads similar to these shared long prefixes.
