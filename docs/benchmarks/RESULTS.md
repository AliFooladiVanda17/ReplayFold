# ReplayFold Release-Mode Benchmark Results

All numbers below are generated deterministically from [raw/results.json](raw/results.json) via `benchmarks/analyze_benchmarks.py`. No numbers are hand-edited, extrapolated, or captured from sanitizer/debug builds. All results are **simulation evidence** on synthetic discrete-event traces.

## 1. Environment & Provenance

| Field | Value |
| --- | --- |
| Timestamp (UTC) | `2026-12-21T16:13:56Z` |
| Git revision | `d24519a` (working tree dirty: `True`) |
| OS | `Windows-11-10.0.26300-SP0 (AMD64)` |
| CPU | `13th Gen Intel(R) Core(TM) i7-13650HX` (20 logical CPUs; nominal MHz: `2803`) |
| RAM (total / available at start) | 24283.87 MiB / 13944.67 MiB |
| Compiler & build | `MSVC 19.44.35229.0`, `Release`, C++`20`, flags `/O2 /Ob2 /DNDEBUG` |
| Measured binary | `D:\ReplayFold\build\win-msvc-release\replayfold.exe` (563,200 bytes, SHA-256 `9c02897f1b523926...`) |
| Python runner | `Python 3.13.3` (stdlib only) |
| Wall clock | `time.perf_counter_ns` (reported resolution: `100.0` ns) |
| Peak memory API | `Windows K32GetProcessMemoryInfo (PeakWorkingSetSize / PeakPagefileUsage)` |
| Seed | `17` |
| Protocol | `1` warmup + `5` interleaved reps (standard/custom/clean) or `3` interleaved reps (2048 & 10k-100k replay) rotated round-robin per repetition; 1M `--stream`: `1` warmup + `3` reps per workload (temp file removed after each workload); `single_delete` N=2048 cap: budget=`3000`, timeout=`60.0s` |

## 2. Reproduction Command

```powershell
python benchmarks\run_benchmarks.py
python benchmarks\analyze_benchmarks.py --verify docs\benchmarks\RESULTS.md
```

Quick smoke test (~10 s, skips 2048/50k/100k/1M `--stream` and does not overwrite published `results.json` unless `--out` is passed):
```powershell
python benchmarks\run_benchmarks.py --smoke
```

## 3. Measurement Boundaries & Spawn Baseline

- **Excluded from timing**: Trace fixture generation (`replayfold generate` or Python custom-fixture writer) and fixture validity checks (`replay --policy faulty` / `fixed`) run once per workload before timing begins; generation times are recorded separately in `results.json`.
- **Included in `reduce` wall time**: Full Windows subprocess execution of `replayfold reduce` — process launch/CRT startup, input JSONL file read & strict parse, baseline replay, optional `BuildDependencyHint`, reducer loop (in-memory candidate replays, plus cache lookup/store for `ddmin_cached`), atomic reduced-trace write, cold re-parse & cold replay verification from disk, and JSON verification serialization to stdout. The CLI does not emit internal phase timestamps, so spawn + file I/O + replay + reduction are **not** split inside a single `reduce` call.
- **Included in `replay` / `replay --stream` wall time**: Full subprocess execution of `replayfold replay` — process launch, JSONL file read & strict parse, simulation, tail validation through EOF (including after an early simulation halt on `standard` profiles), and JSON stdout output. For 1M `--stream`, `generate --stream` time and peak RSS are measured separately before replay timing; `Records/s` reports `event_count / (replay_ms / 1000)` (full record-validation throughput, matching `events_processed / s` on `clean` profiles).
- **Cache telemetry**: The CLI emits `hits` and `misses` on stderr when `--checkpoint-cache` is enabled; `evictions`, `stores`, `events_reused`, and `events_replayed` are not emitted by the CLI and are recorded as `null` in raw JSON (never inferred).
- **Statistics**: Median, min, max, and IQR (`Q3 - Q1`, linear type-7 interpolation). Tail percentiles (`p95`/`p99`) are intentionally omitted because sample sizes (`n=3` or `n=5`) are too small for reliable tail estimation.
- **Subprocess spawn baseline (`replayfold --version`, n=5)**: median **20.27 ms** (min 17.63, max 28.05, IQR 1.71 ms), peak RSS median **4.57 MiB**. Any 512-event reduction near ~20.27 ms is therefore heavily dominated by fixed process-spawn overhead rather than reducer CPU work.

## 4. Falsifiable Hypotheses & Results

- **H1 (Isolated-noise eval reduction >10x vs `single_delete`)**: **Partially supported / refuted on at least one case**. `retry_std_512`: ddmin=3.9x (136 vs 529), hierarchical=7.2x (73 vs 529), dependency=88.2x (6 vs 529); `retry_std_2048`: ddmin=14.8x (140 vs 2065), hierarchical=27.5x (75 vs 2065), dependency=344.2x (6 vs 2065); `dispatch_std_512`: ddmin=3.2x (162 vs 518), hierarchical=5.8x (90 vs 518), dependency=64.8x (8 vs 518); `dispatch_std_2048`: ddmin=10.0x (206 vs 2054), hierarchical=18.7x (110 vs 2054), dependency=256.8x (8 vs 2054).
- **H2 (Dependency hints shine on isolated noise, lose edge on coupled histories)**: **Partially supported**. Isolated: `retry_std_512` dep=6 vs ddmin=136 / hier=73; `retry_std_2048` dep=6 vs ddmin=140 / hier=75; `dispatch_std_512` dep=8 vs ddmin=162 / hier=90; `dispatch_std_2048` dep=8 vs ddmin=206 / hier=110; `dispatch_competing_512` dep=9 vs ddmin=144 / hier=87. Coupled: `retry_same_actor_512` dep=57 evals / 21.52 ms vs ddmin=54 evals / 22.88 ms; `dispatch_interdep_512` dep=6116 evals / 363.64 ms vs ddmin=15010 evals / 883.65 ms.
- **H3 (`hierarchical` uses fewer evaluations than `ddmin`)**: **Supported**. `retry_std_512` hier=73 vs ddmin=136; `retry_std_2048` hier=75 vs ddmin=140; `retry_same_actor_512` hier=46 vs ddmin=54; `dispatch_std_512` hier=90 vs ddmin=162; `dispatch_std_2048` hier=110 vs ddmin=206; `dispatch_competing_512` hier=87 vs ddmin=144; `dispatch_interdep_512` hier=1473 vs ddmin=15010.
- **H4 (`ddmin --checkpoint-cache` hits prefix cache and accelerates N=2048)**: **Refuted or inconclusive at N=2048 (see wall-time spread vs process overhead)**. `retry_std_512` 31.14 vs 25.34 ms (0.81x, hits=43/misses=92); `dispatch_std_512` 34.23 vs 28.90 ms (0.84x, hits=40/misses=121); `retry_std_2048` 31.28 vs 28.92 ms (0.92x, hits=43/misses=96); `dispatch_std_2048` 66.12 vs 56.27 ms (0.85x, hits=54/misses=151).
- **H5 (Large-trace in-memory replay scaling, `profile=clean`, full parse + replay)**: Observed `retry` 10,000→100,000 (10x events): wall 39.58→226.09 ms (5.71x), peak RSS 8.57→38.70 MiB (4.52x); `dispatch` 10,000→100,000 (10x events): wall 47.06→300.75 ms (6.39x), peak RSS 8.80→45.80 MiB (5.20x) (includes fixed CLI spawn overhead, which flattens the wall-time ratio at 10k).
- **H6 (Clean control early exit after 1 evaluation)**: **Supported** across 2 clean-control workloads.
- **H7 (1,000,000-event `--stream` stays below 100k in-memory peak RSS)**: **See measured RSS ratios**. `retry` 1M `--stream`: 1822.54 ms, peak RSS 29.38 MiB vs 100k in-memory 38.70 MiB (0.76x RSS for 10x events); `dispatch` 1M `--stream`: 2876.62 ms, peak RSS 158.61 MiB vs 100k in-memory 45.80 MiB (3.46x RSS for 10x events).

## 5. Minimization Benchmarks

All variants run against identical pre-generated trace bytes (verified via SHA-256) with identical initial state, faulty policy, and failure target. Peak RSS is Windows `PeakWorkingSetSize` via `K32GetProcessMemoryInfo` (`PeakPagefileUsage` is also captured in `raw/results.json`).

### Case A (`retry`) standard isolated noise, 512 events (`retry_std_512`)

- Fixture: model=`retry`, profile=`standard`, events=512, input=56,404 B, sha256=`474230c3ba76...`, gen=23.51 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=512), naive actor-filter retained=4/512 events
- Note: Golden 4-event core on actor '0' with 7 independent noise actors.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 4 | yes | 529 | 11 | — | 47.79 | 44.88–49.23 | 2.01 | 0.53x | 4.95 |
| `ddmin` | 5/5 | ok | 4 | yes | 136 | 38 | — | 25.34 | 20.87–31.93 | 5.30 | 1.00x | 4.95 |
| `hierarchical` | 5/5 | ok | 4 | yes | 73 | 13 | — | 23.80 | 21.69–25.93 | 1.15 | 1.06x | 4.94 |
| `dependency` | 5/5 | ok | 4 | yes | 6 | 1 | — | 23.86 | 18.37–24.86 | 2.10 | 1.06x | 4.99 |
| `ddmin_cached` | 5/5 | ok | 4 | yes | 136 | 38 | 43/92 | 31.14 | 23.53–32.92 | 5.63 | 0.81x | 6.05 |

### Case A (`retry`) standard isolated noise, 2048 events (`retry_std_2048`)

- Fixture: model=`retry`, profile=`standard`, events=2,048, input=227,076 B, sha256=`2fae9b747f95...`, gen=20.07 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=2048), naive actor-filter retained=4/2,048 events
- Note: Larger isolated-noise Case A trace; tests scaling of O(N^2) vs O(k log N) vs advisory slice and prefix cache.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 3/3 | ok | 4 | yes | 2,065 | 11 | — | 288.79 | 287.77–313.78 | 13.00 | 0.10x | 5.59 |
| `ddmin` | 3/3 | ok | 4 | yes | 140 | 38 | — | 28.92 | 28.50–29.81 | 0.65 | 1.00x | 5.65 |
| `hierarchical` | 3/3 | ok | 4 | yes | 75 | 13 | — | 26.92 | 24.08–28.72 | 2.32 | 1.07x | 5.31 |
| `dependency` | 3/3 | ok | 4 | yes | 6 | 1 | — | 26.65 | 26.59–28.74 | 1.07 | 1.09x | 5.20 |
| `ddmin_cached` | 3/3 | ok | 4 | yes | 140 | 38 | 43/96 | 31.28 | 30.54–32.90 | 1.18 | 0.92x | 7.26 |

### Case A (`retry`) same-actor noise, 512 events (`retry_same_actor_512`)

- Fixture: model=`retry`, profile=`custom_same_actor`, events=512, input=55,019 B, sha256=`9a35046a6de9...`, gen=2.17 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=512), naive actor-filter retained=512/512 events
- Note: All 512/512 events belong to actor '0'; naive actor filtering achieves 0% reduction. Repeated SAVEs between 38..495 create valid alternate 1-minimal checkpoints and disable dependency actor slicing.
- Equivalence check: **PASS with 4 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 4 | no (diff 1-min) | 522 | 5 | — | 44.59 | 42.29–48.99 | 3.14 | 0.51x | 4.95 |
| `ddmin` | 5/5 | ok | 4 | yes | 54 | 10 | — | 22.88 | 21.11–31.62 | 5.44 | 1.00x | 4.93 |
| `hierarchical` | 5/5 | ok | 4 | no (diff 1-min) | 46 | 4 | — | 21.49 | 20.35–23.20 | 0.20 | 1.06x | 4.95 |
| `dependency` | 5/5 | ok | 4 | no (diff 1-min) | 57 | 8 | — | 21.52 | 21.13–26.10 | 2.21 | 1.06x | 4.93 |
| `ddmin_cached` | 5/5 | ok | 4 | yes | 54 | 10 | 16/37 | 20.76 | 18.62–28.11 | 1.57 | 1.10x | 5.04 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `['337', '339', '493', '496']`
- `ddmin`: `['337', '338', '493', '496']`
- `hierarchical`: `['260', '489', '490', '496']`
- `dependency`: `['251', '252', '490', '496']`
- `ddmin_cached`: `['337', '338', '493', '496']`

### Case B (`dispatch`, 100 rovers) standard warehouse, 512 events (`dispatch_std_512`)

- Fixture: model=`dispatch`, profile=`standard`, events=512, rovers=100, input=68,378 B, sha256=`d6f48e32b507...`, gen=23.67 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=426), fixed=`clean` (events_processed=512)
- Note: Golden 5-event stale-release conflict on bay 'X'; noise on 10 distinct bays.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 5 | yes | 518 | 4 | — | 87.35 | 84.66–92.79 | 3.60 | 0.33x | 5.04 |
| `ddmin` | 5/5 | ok | 5 | yes | 162 | 72 | — | 28.90 | 27.96–33.32 | 2.54 | 1.00x | 5.16 |
| `hierarchical` | 5/5 | ok | 5 | yes | 90 | 24 | — | 29.36 | 28.20–34.78 | 3.83 | 0.98x | 5.01 |
| `dependency` | 5/5 | ok | 5 | yes | 8 | 2 | — | 25.58 | 22.28–29.81 | 1.47 | 1.13x | 5.06 |
| `ddmin_cached` | 5/5 | ok | 5 | yes | 162 | 72 | 40/121 | 34.23 | 31.76–36.23 | 3.71 | 0.84x | 8.00 |

### Case B (`dispatch`, 100 rovers) standard warehouse, 2048 events (`dispatch_std_2048`)

- Fixture: model=`dispatch`, profile=`standard`, events=2,048, rovers=100, input=275,790 B, sha256=`c540a2aca4cb...`, gen=22.54 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=1706), fixed=`clean` (events_processed=2048)
- Note: Larger 100-rover warehouse trace; tests scaling and prefix-cache amortization.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 3/3 | ok | 5 | yes | 2,054 | 4 | — | 906.06 | 900.59–915.65 | 7.53 | 0.06x | 5.88 |
| `ddmin` | 3/3 | ok | 5 | yes | 206 | 92 | — | 56.27 | 55.75–61.31 | 2.78 | 1.00x | 7.77 |
| `hierarchical` | 3/3 | ok | 5 | yes | 110 | 28 | — | 46.01 | 44.28–47.12 | 1.42 | 1.22x | 6.35 |
| `dependency` | 3/3 | ok | 5 | yes | 8 | 2 | — | 31.90 | 27.13–33.53 | 3.20 | 1.76x | 5.57 |
| `ddmin_cached` | 3/3 | ok | 5 | yes | 206 | 92 | 54/151 | 66.12 | 65.89–68.24 | 1.17 | 0.85x | 15.99 |

### Case B (`dispatch`, 100 rovers) competing failure, 512 events (`dispatch_competing_512`)

- Fixture: model=`dispatch`, profile=`competing`, events=512, rovers=100, input=68,369 B, sha256=`6f0ff1bae97d...`, gen=26.13 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=448), fixed=`clean` (events_processed=512)
- Note: 7-event core where deleting REL A X 12 changes incumbent A/13 -> A/12 (different_failure).
- Equivalence check: **PASS with 2 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 7 | no (diff 1-min) | 520 | 6 | — | 91.50 | 90.02–97.02 | 0.56 | 0.32x | 5.00 |
| `ddmin` | 5/5 | ok | 5 | yes | 144 | 63 | — | 29.65 | 28.57–30.49 | 0.82 | 1.00x | 5.10 |
| `hierarchical` | 5/5 | ok | 5 | yes | 87 | 22 | — | 27.94 | 24.25–34.07 | 0.77 | 1.06x | 5.02 |
| `dependency` | 5/5 | ok | 5 | yes | 9 | 2 | — | 23.71 | 22.12–29.04 | 2.39 | 1.25x | 5.05 |
| `ddmin_cached` | 5/5 | ok | 5 | yes | 144 | 63 | 38/105 | 30.89 | 30.31–34.39 | 1.96 | 0.96x | 7.51 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `['64', '128', '192', '256', '320', '384', '448']`
- `ddmin`: `['64', '128', '320', '384', '448']`
- `hierarchical`: `['64', '128', '320', '384', '448']`
- `dependency`: `['64', '128', '320', '384', '448']`
- `ddmin_cached`: `['64', '128', '320', '384', '448']`

### Case B (`dispatch`, 20 rovers) interdependent same-bay contention, 512 events (`dispatch_interdep_512`)

- Fixture: model=`dispatch`, profile=`custom_interdependent_same_bay`, events=512, rovers=20, input=68,233 B, sha256=`601e8152e38e...`, gen=2.56 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=484), fixed=`clean` (events_processed=512)
- Note: 496/512 events touch target bay 'X' (all events 1..491 including coupled REQUEST/RELEASE pairs and REDELIVER->RELEASE chains). Dependency slicing can only drop the tiny trailing window before falling back to ddmin, and single_delete cannot break coupled (REQUEST, RELEASE) pairs on 'X'.
- Equivalence check: **PASS with 4 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 289 | no (diff 1-min) | 802 | 570 | — | 159.28 | 143.14–160.25 | 13.51 | 5.55x | 5.65 |
| `ddmin` | 5/5 | ok | 217 | yes | 15,010 | 14,793 | — | 883.65 | 879.80–907.02 | 6.14 | 1.00x | 5.43 |
| `hierarchical` | 5/5 | ok | 135 | no (diff 1-min) | 1,473 | 1,251 | — | 176.91 | 174.25–194.95 | 8.23 | 4.99x | 5.16 |
| `dependency` | 5/5 | ok | 113 | no (diff 1-min) | 6,116 | 5,629 | — | 363.64 | 352.37–366.99 | 1.20 | 2.43x | 5.23 |
| `ddmin_cached` | 5/5 | ok | 217 | yes | 15,010 | 14,793 | 3882/11127 | 880.76 | 871.49–916.50 | 22.54 | 1.00x | 10.71 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `[1, 2, 3, 4, 5, ..., 471, 481, 484] (289 ids)`
- `ddmin`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (217 ids)`
- `hierarchical`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (135 ids)`
- `dependency`: `[23, 27, 28, 30, 31, ..., 471, 481, 484] (113 ids)`
- `ddmin_cached`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (217 ids)`

### Clean control (`retry`), 512 events (`retry_clean_512`)

- Fixture: model=`retry`, profile=`clean`, events=512, input=56,522 B, sha256=`329034439d37...`, gen=25.47 ms (excluded)
- Validity checks: faulty=`clean` (events_processed=512), fixed=`clean` (events_processed=512)
- Note: No invariant violation; reduce must exit after 1 baseline evaluation.
- Equivalence check: **PASS** (all variants exited cleanly with `baseline_not_reproduced` after 1 evaluation).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 512 | — | 1 | 0 | — | 21.97 | 19.31–24.05 | 1.02 | 0.93x | 4.90 |
| `ddmin` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.32 | 19.01–22.59 | 2.41 | 1.00x | 4.90 |
| `hierarchical` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.07 | 18.98–26.83 | 5.92 | 1.01x | 4.89 |
| `dependency` | 5/5 | ok | 512 | — | 1 | 0 | — | 21.83 | 20.51–25.77 | 2.64 | 0.93x | 4.90 |
| `ddmin_cached` | 5/5 | ok | 512 | — | 1 | 0 | 0/0 | 20.56 | 20.26–21.92 | 1.04 | 0.99x | 4.93 |

### Clean control (`dispatch`, 100 rovers), 512 events (`dispatch_clean_512`)

- Fixture: model=`dispatch`, profile=`clean`, events=512, rovers=100, input=67,769 B, sha256=`49c4b72037de...`, gen=26.67 ms (excluded)
- Validity checks: faulty=`clean` (events_processed=512), fixed=`clean` (events_processed=512)
- Note: No invariant violation; reduce must exit after 1 baseline evaluation.
- Equivalence check: **PASS** (all variants exited cleanly with `baseline_not_reproduced` after 1 evaluation).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 512 | — | 1 | 0 | — | 22.01 | 19.43–23.27 | 2.49 | 0.95x | 5.01 |
| `ddmin` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.83 | 20.04–30.87 | 1.56 | 1.00x | 5.01 |
| `hierarchical` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.02 | 19.59–21.56 | 0.38 | 1.04x | 5.02 |
| `dependency` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.24 | 20.02–20.78 | 0.37 | 1.03x | 5.01 |
| `ddmin_cached` | 5/5 | ok | 512 | — | 1 | 0 | 0/0 | 22.82 | 17.35–24.88 | 3.78 | 0.91x | 5.05 |

## 6. Large-Trace Replay & 1M Streaming Feasibility (No Minimization)

### In-Memory Replay (10,000–100,000 events)

Measured with `profile=clean` so `events_processed == event_count` (no early stop on a synthetic fault). Default in-memory limit in `docs/TRACE.md` is **100,000 events / 64 MiB**.

| Workload | Events | File MiB | Processed | Reps (ok/tot) | Median ms | Min–Max ms | IQR ms | Events/s (med) | MiB/s (med) | Peak RSS MiB (med) | Peak RSS Min–Max MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `retry_clean_10000` | 10,000 | 1.06 | 10,000 | 3/3 | 39.58 | 39.46–42.81 | 1.67 | 252,684 | 26.91 | 8.57 | 8.57–8.58 |
| `dispatch_clean_10000` | 10,000 | 1.29 | 10,000 | 3/3 | 47.06 | 43.69–52.84 | 4.58 | 212,504 | 27.43 | 8.80 | 8.79–8.80 |
| `retry_clean_50000` | 50,000 | 5.42 | 50,000 | 3/3 | 119.92 | 118.03–124.78 | 3.38 | 416,944 | 45.20 | 25.11 | 25.10–25.20 |
| `dispatch_clean_50000` | 50,000 | 6.58 | 50,000 | 3/3 | 157.35 | 156.54–158.03 | 0.75 | 317,768 | 41.83 | 26.40 | 26.39–26.43 |
| `retry_clean_100000` | 100,000 | 10.87 | 100,000 | 3/3 | 226.09 | 225.60–228.49 | 1.45 | 442,310 | 48.07 | 38.70 | 38.70–38.71 |
| `dispatch_clean_100000` | 100,000 | 13.19 | 100,000 | 3/3 | 300.75 | 296.36–301.85 | 2.74 | 332,504 | 43.87 | 45.80 | 45.75–45.81 |

### Streaming Generation & Replay (`--stream`, 1,000,000 events)

Measured using `generate --stream` and `replay --stream` (opt-in limit: **1,000,000 events / 512 MiB**). Each temporary 111–135 MiB trace is generated once, validated with `replay --policy fixed --stream` on `standard` profiles, timed across 1 warmup + 3 repetitions, and deleted immediately after the workload finishes.

| Workload | File MiB (bytes) | Gen ms | Gen Peak RSS MiB | Verdict (exit) | Processed | Reps (ok/tot) | Replay med ms | Min–Max ms | IQR ms | Records/s (med) | MiB/s (med) | Peak RSS MiB (med) | Peak RSS Min–Max MiB |
| --- | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `retry_clean_1000000_stream` | 111.22 (116,619,927) | 183.20 | 4.82 | `clean` (0) | 1,000,000 | 3/3 | 1822.54 | 1817.93–1839.20 | 10.64 | 548,684 | 61.02 | 29.38 | 29.19–29.38 |
| `retry_std_1000000_stream` | 111.23 (116,629,309) | 176.78 | 4.80 | `target_reproduced` (10) | 496 | 3/3 | 1788.90 | 1771.26–1790.99 | 9.86 | 559,004 | 62.18 | 29.21 | 29.20–29.39 |
| `dispatch_clean_1000000_stream` | 134.80 (141,347,598) | 205.77 | 4.79 | `clean` (0) | 1,000,000 | 3/3 | 2876.62 | 2876.59–2877.32 | 0.37 | 347,630 | 46.86 | 158.61 | 158.60–158.61 |
| `dispatch_std_1000000_stream` | 134.80 (141,351,682) | 210.38 | 4.82 | `target_reproduced` (10) | 833,333 | 3/3 | 2717.19 | 2694.33–2734.33 | 20.00 | 368,028 | 49.61 | 135.63 | 135.62–135.64 |

Note: On `standard` profiles, simulation halts at the first failure (`Processed`), while `replay --stream` continues parsing and validating all remaining tail lines up to `1,000,000` records (`Records/s = 1,000,000 / replay_s`). `reduce` remains in-memory (up to 100,000 events / 64 MiB).

## 7. Honest Engineering Recommendation

- **`ddmin` (default baseline)**: **Keep as a simple model-independent fallback, though consider `hierarchical` for coupled workloads.** At N=2048, `ddmin` achieves 140 evals, 28.92 ms, 1.00x vs `ddmin` on `retry` and 206 evals, 56.27 ms, 1.00x vs `ddmin` on `dispatch`, avoiding `single_delete`'s quadratic cost. However, on heavy same-bay coupling (`dispatch_interdep_512`), `ddmin` blows up to 15,010 evals / 883.65 ms (kept 217), whereas `ddmin_cached` runs in 880.76 ms (1.00x vs `ddmin`) at 10.71 MiB RSS.
- **`hierarchical`**: **Strongest general-purpose improvement; justifies its complexity.** Zero model-specific coupling, delivers 75 evals, 26.92 ms, 1.07x vs `ddmin` on `retry_std_2048` and 110 evals, 46.01 ms, 1.22x vs `ddmin` on `dispatch_std_2048`, and adds adjacent-pair cleanup for coupled setup/teardown pairs that single-element deletion cannot break. On `dispatch_interdep_512`, `hierarchical` is the clear winner on speed/output balance: 1,473 evals, 176.91 ms (4.99x vs `ddmin`), keeping 135 events vs `ddmin`'s 217 and `single_delete`'s 289.
- **`dependency`**: **Justified when advisory hints are cheap and isolated; do not rely on it alone.** On `retry_std_2048` (6 evals, 26.65 ms, 1.09x vs `ddmin`) and `dispatch_std_2048` (8 evals, 31.90 ms, 1.76x vs `ddmin`), advisory slicing cuts evaluations dramatically. On coupled workloads (`retry_same_actor_512`: 57 evals, 21.52 ms, 1.06x vs `ddmin`; `dispatch_interdep_512`: 6116 evals, 363.64 ms, 2.43x vs `ddmin`, kept 113), the slice advantage shrinks and it relies on right-to-left `ddmin` fallback—showing why replay-verified fallback and exhaustive 1-minimal verification remain mandatory.
- **`ddmin_cached` (`PrefixCheckpointCache` v2)**: **Keep opt-in / do NOT enable by default at N<=2048; even with O(1) hash-bucketed exact-verified lookup (`max_total_events=131072`), snapshot copy/verification overhead and extra RSS offset replay savings at these sizes.** `retry_std_2048`: 0.92x wall, peak RSS 5.65→7.26 MiB; `dispatch_std_2048`: 0.85x wall, peak RSS 7.77→15.99 MiB. `dispatch_interdep_512`: 1.00x wall, peak RSS 5.43→10.71 MiB.

## 8. Limitations & Confounding Factors

- **Primary limitation**: Subprocess-level wall-clock timing includes Windows process launch, CRT startup, JSONL parsing/serialization, and atomic disk write (~20.27 ms empty spawn floor on this host), which compresses measured speedups on fast 512-event runs and mixes I/O with reducer CPU cost.
- **Sample size & host noise**: `n=5` (512/custom/clean) and `n=3` (2048 and 10k–100k replay) on a shared Windows 11 desktop without CPU pinning, frequency locking, or Windows Defender exclusion; OS scheduling, background services, and filesystem page caching introduce spread (hence no `p95`/`p99` claims).
- **Single seed & synthetic workloads**: All measurements use `seed=17` on synthetic Case A (`retry`) and Case B (`dispatch`) traces. Real distributed-system logs with different failure multiplicities, coupling graphs, or larger minimal cores (`k >> 5`) will shift relative rankings.
- **1-minimality only**: All successful reducers guarantee 1-minimality (verified by exhaustive single-deletion pass + cold replay), never global shortest length. Distinct valid 1-minimal sets on coupled workloads are expected and explicitly disclosed.
- **Excluded compilers/OSes**: Only Windows `MSVC 19.44.35229.0` `Release` was timed. Linux GCC/Clang Release builds (WSL/Docker unavailable locally) and sanitizer builds (excluded by protocol) were not timed.

## 9. Raw Data

- Machine-readable raw observations (every warmup, repetition, execution order, exit code, `retained_event_ids`, `peak_working_set_bytes`, `peak_pagefile_bytes`, and invalid/timeout records): [docs/benchmarks/raw/results.json](raw/results.json)
- Runner: [benchmarks/run_benchmarks.py](../../benchmarks/run_benchmarks.py)
- Analyzer: [benchmarks/analyze_benchmarks.py](../../benchmarks/analyze_benchmarks.py)
