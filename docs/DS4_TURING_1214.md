# DeepSeek V4.1 Flash 1214 Maya-XS optimizations on Turing TP2

## Scope and status

The measured deployment used two GeForce RTX 2080 Ti cards with 22 GiB each, a Xeon E5-2696 v4 (22 physical cores), CUDA 12.8, SM75, Maya-XS GGUF and a 393216-token maximum context. The validated engine was built from 1d975b7f869920c550ad9a0d29d088351f3daeea with the experimental source changes. The production executable SHA-256 was 24041e1544b7dbc2cc76ef6a6cc7860a16fcc38db5820ae360a8c616f55c42df.

This branch ports those changes onto upstream main 51748ca0 (Maya 1.2.35). Upstream changes to prompt scratch aliasing, the parallel drafter, EXL3 token overlap, Blackwell/multi-head attention and profiling are retained. The first performance tables describe the earlier production revision. The full-model port validation, prefill follow-up and deployment are documented below. New tuning switches are opt-in, with CUDA-only kernels gated out of portable backends.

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

After this initial validation the downwait101 production build was restored. The later controlled qualification and deployment are recorded below.

### Controlled prefill regression and snapshot preallocation

A subsequent isolated A/B used equivalent model settings and the same initial expert profile, independent slots, and independent calibration files. The 1.2.32 production build and the original port read two fresh prompts at each size. The optional preallocation candidate was then tested after natural cooldown. The fan, power and temperature control policy were left at the host's existing settings.

| Cold input | Production samples (tok/s) | Original port samples (tok/s) | Preallocation candidate samples (tok/s) | Candidate median change vs production |
| --- | ---: | ---: | ---: | ---: |
| 26K | 969.28 / 949.36 | 891.48 / 862.58 | 991.43 / 969.45 | +2.20% |
| 96K | 996.03 / 962.59 | 1027.42 / 973.20 | 1083.55 / 1041.25 | +8.48% |

The respective production and candidate medians were 959.32 and 980.44 tok/s for 26K, and 979.31 and 1062.40 tok/s for 96K.

The original port was warmer at the first cold prompt (GPU 0 at 64°C vs 37°C). The preallocation candidate started at 42°C after natural cooldown. Its second 96K prompt used a different prefix marker, leaving previously saved 1.2.32 synthetic slots available for a separate migration check.

The lower 26K throughput coincided with a split near the tail checkpoint. The upstream #1912 capacity check for `Model::marks_inside` can refuse optional extra snapshots after expert placement fills VRAM. Commit `072ddd91` adds opt-in allocation of three snapshot positions before expert placement, using the existing allocation function. The expert pool then accounts for that VRAM, and the existing capacity check still protects any additional snapshots. Restoring the approximately 6,652-token chunk partition removes the observed 26K cold-prefill regression while retaining the same model and precision.

```json
{
  "MAYA_DS4_RESTORE_TAIL_AUTO": "0",
  "MAYA_DS4_MARKS_PREALLOC": "3"
}
```

The adaptive tail option also exists in 1.2.32. Its omission of restore points was observed in the 1.2.35 port in this workload.

| Paired decode workload (three prompts each) | Production median tok/s | Candidate median tok/s | Production / candidate weighted tok/s | Production / candidate wall time (s) |
| --- | ---: | ---: | ---: | ---: |
| Short | 60.63 | 61.66 | 60.21 / 65.37 | 37.14 / 29.42 |
| Reused 26K | 57.26 | 55.35 | 59.24 / 57.53 | 45.94 / 48.53 |
| Reused 96K | 53.55 | 58.96 | 57.21 / 58.97 | 45.69 / 45.75 |

The nine paired requests combined averaged 58.83 and 59.93 weighted decode tok/s, respectively, with 128.77 and 123.70 seconds of wall time. All answers passed the content and natural-stop checks. The small 26K decode sample had a lower median; output length, sampling and thermal variation affect these measurements. A genuine 1.2.32 synthetic slot was copied to the isolated 1.2.35 candidate and restored for a different 96,371-token prompt. It reused 96,158 tokens (99.78%), answered correctly, decoded at 53.0 tok/s, and completed in 5.872 seconds.

### Sustained workload and near-capacity validation

The preallocation candidate then ran the full development workload after natural cooldown to 42°C. The production reference is the original complete downwait101 acceptance run. API wall times include prompt processing and generation; sampled output lengths differ.

| Workload | Production median / weighted tok/s | Candidate median / weighted tok/s | Candidate qualifying requests | Production / candidate total API wall seconds |
| --- | ---: | ---: | ---: | ---: |
| Short | 61.41 / 63.12 | 65.26 / 65.92 | 9/10 | 109.06 / 104.65 |
| Reused 26K, exact original prefix, questions and seeds | 60.89 / 60.31 | 58.75 / 59.17 | 9/10 | 147.05 / 151.36 |
| Reused 96K | 57.45 / 57.95 | 57.39 / 58.22 | 9/10 | 162.00 / 170.16 |
| Independent Atlas 37K | 54.80 / 54.08 | 55.43 / 54.36 | 9/10 | 360.74 / 339.78 |

An initial sustained 26K group with a changed prefix marker had 9/10 requests above 50 tok/s, median 60.35 and weighted 59.73 tok/s. One elapsed-time answer incorrectly divided seconds by 1000, yielding 9/10 content checks and 8/10 qualifying requests. The entire original group was rerun independently with the exact production prefix, questions and seeds, yielding 10/10 content checks and 9/10 qualifying requests (table above). An additional question specifying units explicitly passed at 59.98 tok/s. Both runs are retained as independent evidence. The exact 26K retest read its cold prompt at 976.73 tok/s, with reused decode weighted speed about 1.9% below the production reference. All ten Atlas requests exceeded 50 tok/s. One Unity answer's regression example incorrectly constructed and called a MonoBehaviour, so nine qualified, matching the reference content result.

The original groups produced 5,970 / 7,340 / 7,762 / 17,919 tokens. The candidate groups produced 5,955 / 7,557 / 8,399 / 16,877 tokens. The 96K group's API wall time rose by 8.16 seconds with 637 additional output tokens and slightly higher weighted decode speed. Image, tool calls, multi-turn, streaming, greedy, top-k, penalties and logit bias passed. The three groups used for final comparison (candidate short and 96K groups and the exact original 26K retest) passed all 30 content checks.

| Near-capacity scenario | Input / reused tokens | Prompt seconds | Decode tok/s | End-to-end seconds |
| --- | ---: | ---: | ---: | ---: |
| Production first | 386127 / 96173 | 475.70 | 42.07 | 480.94 |
| Candidate first | 386129 / 96175 | 411.80 | 46.09 | 418.36 |
| Production different follow-up | 386127 / 385935 | 2.56 | 61.49 | 4.71 |
| Candidate different follow-up | 386129 / 385937 | 2.36 | 63.31 | 5.04 |

Both candidate capacity questions answered correctly and stopped naturally. After the sustained workload the first read 289,954 new tokens at 704.12 tok/s. The different follow-up reused 99.95% of its input, read only 192 new tokens and generated 118 tokens (83 for the earlier production follow-up). Its decode speed exceeded 50 tok/s; the first large-input decode was below 50. This is a two-request capacity check.

The final tested source was `072ddd91e68ba990396aad7511a49e5c38ed21af`, binary SHA-256 `b588035f87199fad1aaa64c7a86169dc065e62eb4a34af23b046ee161c82006d`. The four reference groups each achieved at least 9/10 qualifying requests. Prefill and near-capacity reuse improved, with small variations in decode speed and generated length, and the earlier 1.2.32 synthetic slot restored in practice.

### Deployment and rollback

After the final checks the tested 1.2.35 build was deployed on the measured host with the two environment settings above. The launcher was kept at its original project entry point, with a pinned source worktree and the tested binary in the release directory. The live service health, actual executable, 393216-token context, high reasoning and default temperature 0.6 were verified. The new engine accepted all 263 copied prior conversation slots. The earlier executable, configuration, launcher and slot directory remain available for rollback. The host-specific rollback script in the release directory switches only an idle service, restores the prior files and verifies health. The release metadata identifies the exact tested commit and binary hash.
