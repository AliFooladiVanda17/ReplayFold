# ReplayFold Release-Mode Benchmark Results

All numbers below are generated deterministically from [raw/results.json](raw/results.json) via `benchmarks/analyze_benchmarks.py`. No numbers are hand-edited, extrapolated, or captured from sanitizer/debug builds. All results are **simulation evidence** on synthetic discrete-event traces.

## 1. Environment & Provenance

| Field | Value |
| --- | --- |
| Timestamp (UTC) | `2026-12-21T18:08:41Z` |
| Git revision | `4fa297b` (working tree dirty: `True`) |
| OS | `Windows-11-10.0.26300-SP0 (AMD64)` |
| CPU | `13th Gen Intel(R) Core(TM) i7-13650HX` (20 logical CPUs; nominal MHz: `2803`) |
| RAM (total / available at start) | 24283.87 MiB / 13010.78 MiB |
| Compiler & build | `MSVC 19.44.35229.0`, `Release`, C++`20`, flags `/O2 /Ob2 /DNDEBUG` |
| Measured binary | `D:\ReplayFold\build\win-msvc-release\replayfold.exe` (577,536 bytes, SHA-256 `0457d1f8439614be...`) |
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
- **Included in `reduce` wall time**: Full Windows subprocess execution of `replayfold reduce` — process launch/CRT startup, input JSONL file read & strict parse, baseline replay, optional `BuildDependencyHint`, reducer loop (in-memory candidate replays, per-event serialized JSONL byte-weight calculation for `wprobdd`, plus cache lookup/store for `ddmin_cached`), atomic reduced-trace write, cold re-parse & cold replay verification from disk, and JSON verification serialization to stdout. The CLI does not emit internal phase timestamps, so spawn + file I/O + replay + reduction are **not** split inside a single `reduce` call.
- **Included in `replay` / `replay --stream` wall time**: Full subprocess execution of `replayfold replay` — process launch, JSONL file read & strict parse, simulation, tail validation through EOF (including after an early simulation halt on `standard` profiles), and JSON stdout output. For 1M `--stream`, `generate --stream` time and peak RSS are measured separately before replay timing; `Records/s` reports `event_count / (replay_ms / 1000)` (full record-validation throughput, matching `events_processed / s` on `clean` profiles).
- **Cache telemetry**: The CLI emits `hits` and `misses` on stderr when `--checkpoint-cache` is enabled; `evictions`, `stores`, `events_reused`, and `events_replayed` are not emitted by the CLI and are recorded as `null` in raw JSON (never inferred).
- **Statistics**: Median, min, max, and IQR (`Q3 - Q1`, linear type-7 interpolation). Tail percentiles (`p95`/`p99`) are intentionally omitted because sample sizes (`n=3` or `n=5`) are too small for reliable tail estimation.
- **Subprocess spawn baseline (`replayfold --version`, n=5)**: median **18.24 ms** (min 17.03, max 20.10, IQR 1.88 ms), peak RSS median **4.58 MiB**. Any 512-event reduction near ~18.24 ms is therefore heavily dominated by fixed process-spawn overhead rather than reducer CPU work.

## 4. Falsifiable Hypotheses & Results

- **H1 (Isolated-noise eval reduction >10x vs `single_delete`)**: **Partially supported / refuted on at least one case**. `retry_std_512`: ddmin=3.9x (136 vs 529), hierarchical=7.2x (73 vs 529), dependency=88.2x (6 vs 529); `retry_std_2048`: ddmin=14.8x (140 vs 2065), hierarchical=27.5x (75 vs 2065), dependency=344.2x (6 vs 2065); `dispatch_std_512`: ddmin=3.2x (162 vs 518), hierarchical=5.8x (90 vs 518), dependency=64.8x (8 vs 518); `dispatch_std_2048`: ddmin=10.0x (206 vs 2054), hierarchical=18.7x (110 vs 2054), dependency=256.8x (8 vs 2054).
- **H2 (Dependency hints shine on isolated noise, lose edge on coupled histories)**: **Partially supported**. Isolated: `retry_std_512` dep=6 vs ddmin=136 / hier=73; `retry_std_2048` dep=6 vs ddmin=140 / hier=75; `dispatch_std_512` dep=8 vs ddmin=162 / hier=90; `dispatch_std_2048` dep=8 vs ddmin=206 / hier=110; `dispatch_competing_512` dep=9 vs ddmin=144 / hier=87. Coupled: `retry_same_actor_512` dep=57 evals / 21.14 ms vs ddmin=54 evals / 21.65 ms; `dispatch_interdep_512` dep=6116 evals / 373.10 ms vs ddmin=15010 evals / 901.03 ms.
- **H3 (`hierarchical` uses fewer evaluations than `ddmin`)**: **Supported**. `retry_std_512` hier=73 vs ddmin=136; `retry_std_2048` hier=75 vs ddmin=140; `retry_same_actor_512` hier=46 vs ddmin=54; `dispatch_std_512` hier=90 vs ddmin=162; `dispatch_std_2048` hier=110 vs ddmin=206; `dispatch_competing_512` hier=87 vs ddmin=144; `dispatch_interdep_512` hier=1473 vs ddmin=15010.
- **H4 (`ddmin --checkpoint-cache` hits prefix cache and accelerates N=2048)**: **Refuted or inconclusive at N=2048 (see wall-time spread vs process overhead)**. `retry_std_512` 26.23 vs 23.24 ms (0.89x, hits=43/misses=92); `dispatch_std_512` 32.76 vs 30.20 ms (0.92x, hits=40/misses=121); `retry_std_2048` 30.87 vs 26.63 ms (0.86x, hits=43/misses=96); `dispatch_std_2048` 62.46 vs 68.84 ms (1.10x, hits=54/misses=151).
- **H5 (Large-trace in-memory replay scaling, `profile=clean`, full parse + replay)**: Observed `retry` 10,000→100,000 (10x events): wall 38.86→223.49 ms (5.75x), peak RSS 8.60→38.72 MiB (4.50x); `dispatch` 10,000→100,000 (10x events): wall 48.01→310.58 ms (6.47x), peak RSS 8.82→45.83 MiB (5.19x) (includes fixed CLI spawn overhead, which flattens the wall-time ratio at 10k).
- **H6 (Clean control early exit after 1 evaluation)**: **Supported** across 2 clean-control workloads.
- **H7 (1,000,000-event `--stream` stays below 100k in-memory peak RSS)**: **See measured RSS ratios**. `retry` 1M `--stream`: 1852.68 ms, peak RSS 29.21 MiB vs 100k in-memory 38.72 MiB (0.75x RSS for 10x events); `dispatch` 1M `--stream`: 2886.64 ms, peak RSS 158.62 MiB vs 100k in-memory 45.83 MiB (3.46x RSS for 10x events).
- **H8 (`probdd` / `wprobdd` with fixed `p_init=0.1` outperform `ddmin`/`hierarchical` on dense coupled `dispatch_interdep_512` while trailing on sparse `N=2048`)**: **Supported**. Dense coupled `dispatch_interdep_512`: probdd=868 evals / 138.22 ms (kept 191), wprobdd=712 evals / 117.56 ms (kept 149) vs ddmin=15010 / 901.03 ms (kept 217), hier=1473 / 186.78 ms (kept 135), dep=6116 / 373.10 ms (kept 113); Sparse same-actor `retry_same_actor_512`: probdd=78 evals / 23.76 ms, wprobdd=90 evals / 23.60 ms vs ddmin=54 / 21.65 ms, hier=46 / 22.31 ms, dep=57 / 21.14 ms; Sparse `retry_std_2048`: probdd=259 evals / 67.24 ms (0.40x), wprobdd=267 evals / 72.74 ms (0.37x) vs ddmin=140 / 26.63 ms, hier=75 / 26.20 ms, dep=6 / 25.36 ms; Sparse `dispatch_std_2048`: probdd=265 evals / 167.49 ms (0.41x), wprobdd=257 evals / 169.49 ms (0.41x) vs ddmin=206 / 68.84 ms, hier=110 / 45.35 ms, dep=8 / 29.19 ms.

## 5. Minimization Benchmarks

All variants run against identical pre-generated trace bytes (verified via SHA-256) with identical initial state, faulty policy, and failure target. Peak RSS is Windows `PeakWorkingSetSize` via `K32GetProcessMemoryInfo` (`PeakPagefileUsage` is also captured in `raw/results.json`).

### Headline Strategy Comparison (`evals / median ms (kept)`)

| Workload | `single_delete` | `ddmin` | `hierarchical` | `dependency` | `probdd` | `wprobdd` | `ddmin_cached` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `retry_std_512` | 529 / 47.35 ms (4) | 136 / 23.24 ms (4) | 73 / 23.68 ms (4) | 6 / 20.41 ms (4) | 85 / 25.97 ms (4) | 98 / 25.24 ms (4) | 136 / 26.23 ms (4) |
| `retry_std_2048` | 2,065 / 295.17 ms (4) | 140 / 26.63 ms (4) | 75 / 26.20 ms (4) | 6 / 25.36 ms (4) | 259 / 67.24 ms (4) | 267 / 72.74 ms (4) | 140 / 30.87 ms (4) |
| `retry_same_actor_512` | 522 / 42.81 ms (4) | 54 / 21.65 ms (4) | 46 / 22.31 ms (4) | 57 / 21.14 ms (4) | 78 / 23.76 ms (4) | 90 / 23.60 ms (4) | 54 / 21.99 ms (4) |
| `dispatch_std_512` | 518 / 88.70 ms (5) | 162 / 30.20 ms (5) | 90 / 27.41 ms (5) | 8 / 22.32 ms (5) | 96 / 32.84 ms (5) | 84 / 31.57 ms (5) | 162 / 32.76 ms (5) |
| `dispatch_std_2048` | 2,054 / 905.32 ms (5) | 206 / 68.84 ms (5) | 110 / 45.35 ms (5) | 8 / 29.19 ms (5) | 265 / 167.49 ms (5) | 257 / 169.49 ms (5) | 206 / 62.46 ms (5) |
| `dispatch_competing_512` | 520 / 90.11 ms (7) | 144 / 29.07 ms (5) | 87 / 26.25 ms (5) | 9 / 22.35 ms (5) | 114 / 32.83 ms (7) | 89 / 31.01 ms (7) | 144 / 30.27 ms (5) |
| `dispatch_interdep_512` | 802 / 155.72 ms (289) | 15,010 / 901.03 ms (217) | 1,473 / 186.78 ms (135) | 6,116 / 373.10 ms (113) | 868 / 138.22 ms (191) | 712 / 117.56 ms (149) | 15,010 / 908.57 ms (217) |

### Case A (`retry`) standard isolated noise, 512 events (`retry_std_512`)

- Fixture: model=`retry`, profile=`standard`, events=512, input=56,404 B, sha256=`474230c3ba76...`, gen=21.16 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=512), naive actor-filter retained=4/512 events
- Note: Golden 4-event core on actor '0' with 7 independent noise actors.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 4 | yes | 529 | 11 | — | 47.35 | 45.46–49.10 | 1.90 | 0.49x | 4.96 |
| `ddmin` | 5/5 | ok | 4 | yes | 136 | 38 | — | 23.24 | 23.19–25.07 | 1.18 | 1.00x | 4.96 |
| `hierarchical` | 5/5 | ok | 4 | yes | 73 | 13 | — | 23.68 | 22.12–29.86 | 0.59 | 0.98x | 4.95 |
| `dependency` | 5/5 | ok | 4 | yes | 6 | 1 | — | 20.41 | 19.47–22.78 | 1.61 | 1.14x | 5.02 |
| `probdd` | 5/5 | ok | 4 | yes | 85 | 6 | — | 25.97 | 24.19–35.98 | 2.14 | 0.90x | 4.95 |
| `wprobdd` | 5/5 | ok | 4 | yes | 98 | 10 | — | 25.24 | 23.81–26.03 | 1.59 | 0.92x | 4.95 |
| `ddmin_cached` | 5/5 | ok | 4 | yes | 136 | 38 | 43/92 | 26.23 | 24.39–27.19 | 1.21 | 0.89x | 6.07 |

### Case A (`retry`) standard isolated noise, 2048 events (`retry_std_2048`)

- Fixture: model=`retry`, profile=`standard`, events=2,048, input=227,076 B, sha256=`2fae9b747f95...`, gen=23.52 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=2048), naive actor-filter retained=4/2,048 events
- Note: Larger isolated-noise Case A trace; tests scaling of O(N^2) vs O(k log N) vs advisory slice and prefix cache.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 3/3 | ok | 4 | yes | 2,065 | 11 | — | 295.17 | 250.67–300.29 | 24.81 | 0.09x | 5.62 |
| `ddmin` | 3/3 | ok | 4 | yes | 140 | 38 | — | 26.63 | 24.33–29.83 | 2.75 | 1.00x | 5.67 |
| `hierarchical` | 3/3 | ok | 4 | yes | 75 | 13 | — | 26.20 | 25.62–26.28 | 0.33 | 1.02x | 5.33 |
| `dependency` | 3/3 | ok | 4 | yes | 6 | 1 | — | 25.36 | 24.66–25.86 | 0.60 | 1.05x | 5.21 |
| `probdd` | 3/3 | ok | 4 | yes | 259 | 6 | — | 67.24 | 62.30–72.72 | 5.21 | 0.40x | 5.65 |
| `wprobdd` | 3/3 | ok | 4 | yes | 267 | 11 | — | 72.74 | 72.36–74.08 | 0.86 | 0.37x | 5.67 |
| `ddmin_cached` | 3/3 | ok | 4 | yes | 140 | 38 | 43/96 | 30.87 | 30.51–32.99 | 1.24 | 0.86x | 7.28 |

### Case A (`retry`) same-actor noise, 512 events (`retry_same_actor_512`)

- Fixture: model=`retry`, profile=`custom_same_actor`, events=512, input=55,019 B, sha256=`9a35046a6de9...`, gen=1.91 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=512), naive actor-filter retained=512/512 events
- Note: All 512/512 events belong to actor '0'; naive actor filtering achieves 0% reduction. Repeated SAVEs between 38..495 create valid alternate 1-minimal checkpoints and disable dependency actor slicing.
- Equivalence check: **PASS with 6 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 4 | no (diff 1-min) | 522 | 5 | — | 42.81 | 41.42–45.65 | 2.65 | 0.51x | 4.96 |
| `ddmin` | 5/5 | ok | 4 | yes | 54 | 10 | — | 21.65 | 21.09–22.68 | 0.49 | 1.00x | 4.93 |
| `hierarchical` | 5/5 | ok | 4 | no (diff 1-min) | 46 | 4 | — | 22.31 | 20.00–23.31 | 1.86 | 0.97x | 4.94 |
| `dependency` | 5/5 | ok | 4 | no (diff 1-min) | 57 | 8 | — | 21.14 | 21.02–25.37 | 1.58 | 1.02x | 4.94 |
| `probdd` | 5/5 | ok | 4 | no (diff 1-min) | 78 | 4 | — | 23.76 | 22.60–24.68 | 0.58 | 0.91x | 4.96 |
| `wprobdd` | 5/5 | ok | 4 | no (diff 1-min) | 90 | 9 | — | 23.60 | 23.43–26.21 | 0.78 | 0.92x | 4.96 |
| `ddmin_cached` | 5/5 | ok | 4 | yes | 54 | 10 | 16/37 | 21.99 | 20.54–22.50 | 1.60 | 0.98x | 5.03 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `['337', '339', '493', '496']`
- `ddmin`: `['337', '338', '493', '496']`
- `hierarchical`: `['260', '489', '490', '496']`
- `dependency`: `['251', '252', '490', '496']`
- `probdd`: `['337', '338', '341', '496']`
- `wprobdd`: `['37', '41', '342', '496']`
- `ddmin_cached`: `['337', '338', '493', '496']`

### Case B (`dispatch`, 100 rovers) standard warehouse, 512 events (`dispatch_std_512`)

- Fixture: model=`dispatch`, profile=`standard`, events=512, rovers=100, input=68,378 B, sha256=`d6f48e32b507...`, gen=20.98 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=426), fixed=`clean` (events_processed=512)
- Note: Golden 5-event stale-release conflict on bay 'X'; noise on 10 distinct bays.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 5 | yes | 518 | 4 | — | 88.70 | 85.67–91.60 | 2.96 | 0.34x | 5.03 |
| `ddmin` | 5/5 | ok | 5 | yes | 162 | 72 | — | 30.20 | 29.09–31.68 | 1.48 | 1.00x | 5.16 |
| `hierarchical` | 5/5 | ok | 5 | yes | 90 | 24 | — | 27.41 | 27.13–28.70 | 0.25 | 1.10x | 5.02 |
| `dependency` | 5/5 | ok | 5 | yes | 8 | 2 | — | 22.32 | 20.94–23.79 | 1.73 | 1.35x | 5.06 |
| `probdd` | 5/5 | ok | 5 | yes | 96 | 12 | — | 32.84 | 31.51–33.32 | 1.06 | 0.92x | 4.98 |
| `wprobdd` | 5/5 | ok | 5 | yes | 84 | 11 | — | 31.57 | 30.87–33.61 | 2.22 | 0.96x | 5.00 |
| `ddmin_cached` | 5/5 | ok | 5 | yes | 162 | 72 | 40/121 | 32.76 | 31.99–33.59 | 0.80 | 0.92x | 8.02 |

### Case B (`dispatch`, 100 rovers) standard warehouse, 2048 events (`dispatch_std_2048`)

- Fixture: model=`dispatch`, profile=`standard`, events=2,048, rovers=100, input=275,790 B, sha256=`c540a2aca4cb...`, gen=25.51 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=1706), fixed=`clean` (events_processed=2048)
- Note: Larger 100-rover warehouse trace; tests scaling and prefix-cache amortization.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 3/3 | ok | 5 | yes | 2,054 | 4 | — | 905.32 | 887.95–934.73 | 23.39 | 0.08x | 5.89 |
| `ddmin` | 3/3 | ok | 5 | yes | 206 | 92 | — | 68.84 | 59.12–72.09 | 6.49 | 1.00x | 7.80 |
| `hierarchical` | 3/3 | ok | 5 | yes | 110 | 28 | — | 45.35 | 44.23–57.63 | 6.70 | 1.52x | 6.31 |
| `dependency` | 3/3 | ok | 5 | yes | 8 | 2 | — | 29.19 | 27.22–29.63 | 1.20 | 2.36x | 5.58 |
| `probdd` | 3/3 | ok | 5 | yes | 265 | 12 | — | 167.49 | 165.27–170.69 | 2.71 | 0.41x | 5.91 |
| `wprobdd` | 3/3 | ok | 5 | yes | 257 | 10 | — | 169.49 | 164.95–177.17 | 6.11 | 0.41x | 6.02 |
| `ddmin_cached` | 3/3 | ok | 5 | yes | 206 | 92 | 54/151 | 62.46 | 61.52–68.26 | 3.37 | 1.10x | 16.00 |

### Case B (`dispatch`, 100 rovers) competing failure, 512 events (`dispatch_competing_512`)

- Fixture: model=`dispatch`, profile=`competing`, events=512, rovers=100, input=68,369 B, sha256=`6f0ff1bae97d...`, gen=26.43 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=448), fixed=`clean` (events_processed=512)
- Note: 7-event core where deleting REL A X 12 changes incumbent A/13 -> A/12 (different_failure).
- Equivalence check: **PASS with 2 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 7 | no (diff 1-min) | 520 | 6 | — | 90.11 | 89.26–93.34 | 2.60 | 0.32x | 5.08 |
| `ddmin` | 5/5 | ok | 5 | yes | 144 | 63 | — | 29.07 | 28.13–32.90 | 4.15 | 1.00x | 5.11 |
| `hierarchical` | 5/5 | ok | 5 | yes | 87 | 22 | — | 26.25 | 25.58–32.15 | 0.59 | 1.11x | 5.03 |
| `dependency` | 5/5 | ok | 5 | yes | 9 | 2 | — | 22.35 | 20.56–28.38 | 4.12 | 1.30x | 5.06 |
| `probdd` | 5/5 | ok | 7 | no (diff 1-min) | 114 | 18 | — | 32.83 | 31.07–33.37 | 1.27 | 0.89x | 5.02 |
| `wprobdd` | 5/5 | ok | 7 | no (diff 1-min) | 89 | 13 | — | 31.01 | 30.45–31.30 | 0.44 | 0.94x | 5.11 |
| `ddmin_cached` | 5/5 | ok | 5 | yes | 144 | 63 | 38/105 | 30.27 | 29.42–31.15 | 0.69 | 0.96x | 7.51 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `['64', '128', '192', '256', '320', '384', '448']`
- `ddmin`: `['64', '128', '320', '384', '448']`
- `hierarchical`: `['64', '128', '320', '384', '448']`
- `dependency`: `['64', '128', '320', '384', '448']`
- `probdd`: `['64', '128', '192', '256', '320', '384', '448']`
- `wprobdd`: `['64', '128', '192', '256', '320', '384', '448']`
- `ddmin_cached`: `['64', '128', '320', '384', '448']`

### Case B (`dispatch`, 20 rovers) interdependent same-bay contention, 512 events (`dispatch_interdep_512`)

- Fixture: model=`dispatch`, profile=`custom_interdependent_same_bay`, events=512, rovers=20, input=68,233 B, sha256=`601e8152e38e...`, gen=2.40 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=484), fixed=`clean` (events_processed=512)
- Note: 496/512 events touch target bay 'X' (all events 1..491 including coupled REQUEST/RELEASE pairs and REDELIVER->RELEASE chains). Dependency slicing can only drop the tiny trailing window before falling back to ddmin, and single_delete cannot break coupled (REQUEST, RELEASE) pairs on 'X'.
- Equivalence check: **PASS with 6 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 289 | no (diff 1-min) | 802 | 570 | — | 155.72 | 152.07–160.97 | 2.75 | 5.79x | 5.65 |
| `ddmin` | 5/5 | ok | 217 | yes | 15,010 | 14,793 | — | 901.03 | 875.03–921.84 | 7.12 | 1.00x | 5.48 |
| `hierarchical` | 5/5 | ok | 135 | no (diff 1-min) | 1,473 | 1,251 | — | 186.78 | 174.82–190.05 | 9.40 | 4.82x | 5.15 |
| `dependency` | 5/5 | ok | 113 | no (diff 1-min) | 6,116 | 5,629 | — | 373.10 | 369.78–379.01 | 5.27 | 2.41x | 5.23 |
| `probdd` | 5/5 | ok | 191 | no (diff 1-min) | 868 | 705 | — | 138.22 | 135.88–143.56 | 4.84 | 6.52x | 5.14 |
| `wprobdd` | 5/5 | ok | 149 | no (diff 1-min) | 712 | 561 | — | 117.56 | 112.02–121.38 | 3.75 | 7.66x | 5.07 |
| `ddmin_cached` | 5/5 | ok | 217 | yes | 15,010 | 14,793 | 3882/11127 | 908.57 | 899.03–917.59 | 4.05 | 0.99x | 10.77 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `[1, 2, 3, 4, 5, ..., 471, 481, 484] (289 ids)`
- `ddmin`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (217 ids)`
- `hierarchical`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (135 ids)`
- `dependency`: `[23, 27, 28, 30, 31, ..., 471, 481, 484] (113 ids)`
- `probdd`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (191 ids)`
- `wprobdd`: `[1, 2, 8, 9, 10, ..., 471, 481, 484] (149 ids)`
- `ddmin_cached`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (217 ids)`

### Clean control (`retry`), 512 events (`retry_clean_512`)

- Fixture: model=`retry`, profile=`clean`, events=512, input=56,522 B, sha256=`329034439d37...`, gen=23.99 ms (excluded)
- Validity checks: faulty=`clean` (events_processed=512), fixed=`clean` (events_processed=512)
- Note: No invariant violation; reduce must exit after 1 baseline evaluation.
- Equivalence check: **PASS** (all variants exited cleanly with `baseline_not_reproduced` after 1 evaluation).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 512 | — | 1 | 0 | — | 21.27 | 19.01–24.70 | 3.38 | 0.97x | 4.90 |
| `ddmin` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.57 | 19.59–20.69 | 0.22 | 1.00x | 4.90 |
| `hierarchical` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.31 | 18.26–21.37 | 0.54 | 1.01x | 4.90 |
| `dependency` | 5/5 | ok | 512 | — | 1 | 0 | — | 19.79 | 18.79–24.02 | 1.70 | 1.04x | 4.90 |
| `probdd` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.90 | 20.21–21.77 | 0.67 | 0.98x | 4.90 |
| `wprobdd` | 5/5 | ok | 512 | — | 1 | 0 | — | 24.24 | 18.83–32.99 | 5.71 | 0.85x | 4.91 |
| `ddmin_cached` | 5/5 | ok | 512 | — | 1 | 0 | 0/0 | 22.90 | 19.41–25.29 | 3.17 | 0.90x | 4.93 |

### Clean control (`dispatch`, 100 rovers), 512 events (`dispatch_clean_512`)

- Fixture: model=`dispatch`, profile=`clean`, events=512, rovers=100, input=67,769 B, sha256=`49c4b72037de...`, gen=22.43 ms (excluded)
- Validity checks: faulty=`clean` (events_processed=512), fixed=`clean` (events_processed=512)
- Note: No invariant violation; reduce must exit after 1 baseline evaluation.
- Equivalence check: **PASS** (all variants exited cleanly with `baseline_not_reproduced` after 1 evaluation).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 512 | — | 1 | 0 | — | 22.02 | 19.14–24.78 | 3.23 | 0.93x | 5.02 |
| `ddmin` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.45 | 18.55–23.41 | 0.87 | 1.00x | 5.03 |
| `hierarchical` | 5/5 | ok | 512 | — | 1 | 0 | — | 22.83 | 19.51–25.01 | 2.52 | 0.90x | 5.02 |
| `dependency` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.27 | 19.71–30.35 | 3.02 | 1.01x | 5.02 |
| `probdd` | 5/5 | ok | 512 | — | 1 | 0 | — | 24.29 | 18.86–26.37 | 5.53 | 0.84x | 5.02 |
| `wprobdd` | 5/5 | ok | 512 | — | 1 | 0 | — | 20.84 | 19.69–32.07 | 2.17 | 0.98x | 5.02 |
| `ddmin_cached` | 5/5 | ok | 512 | — | 1 | 0 | 0/0 | 20.77 | 19.98–21.98 | 0.70 | 0.98x | 5.05 |

## 6. Large-Trace Replay & 1M Streaming Feasibility (No Minimization)

### In-Memory Replay (10,000–100,000 events)

Measured with `profile=clean` so `events_processed == event_count` (no early stop on a synthetic fault). Default in-memory limit in `docs/TRACE.md` is **100,000 events / 64 MiB**.

| Workload | Events | File MiB | Processed | Reps (ok/tot) | Median ms | Min–Max ms | IQR ms | Events/s (med) | MiB/s (med) | Peak RSS MiB (med) | Peak RSS Min–Max MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `retry_clean_10000` | 10,000 | 1.06 | 10,000 | 3/3 | 38.86 | 35.85–39.68 | 1.92 | 257,312 | 27.40 | 8.60 | 8.59–8.63 |
| `dispatch_clean_10000` | 10,000 | 1.29 | 10,000 | 3/3 | 48.01 | 43.58–50.76 | 3.59 | 208,290 | 26.89 | 8.82 | 8.82–8.83 |
| `retry_clean_50000` | 50,000 | 5.42 | 50,000 | 3/3 | 124.52 | 120.13–124.71 | 2.29 | 401,554 | 43.53 | 25.13 | 25.12–25.14 |
| `dispatch_clean_50000` | 50,000 | 6.58 | 50,000 | 3/3 | 159.98 | 159.86–160.60 | 0.37 | 312,539 | 41.14 | 26.43 | 26.41–26.46 |
| `retry_clean_100000` | 100,000 | 10.87 | 100,000 | 3/3 | 223.49 | 222.45–223.97 | 0.76 | 447,451 | 48.63 | 38.72 | 38.72–38.76 |
| `dispatch_clean_100000` | 100,000 | 13.19 | 100,000 | 3/3 | 310.58 | 306.85–312.27 | 2.71 | 321,978 | 42.48 | 45.83 | 45.83–45.84 |

### Streaming Generation & Replay (`--stream`, 1,000,000 events)

Measured using `generate --stream` and `replay --stream` (opt-in limit: **1,000,000 events / 512 MiB**). Each temporary 111–135 MiB trace is generated once, validated with `replay --policy fixed --stream` on `standard` profiles, timed across 1 warmup + 3 repetitions, and deleted immediately after the workload finishes.

| Workload | File MiB (bytes) | Gen ms | Gen Peak RSS MiB | Verdict (exit) | Processed | Reps (ok/tot) | Replay med ms | Min–Max ms | IQR ms | Records/s (med) | MiB/s (med) | Peak RSS MiB (med) | Peak RSS Min–Max MiB |
| --- | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `retry_clean_1000000_stream` | 111.22 (116,619,927) | 182.35 | 4.79 | `clean` (0) | 1,000,000 | 3/3 | 1852.68 | 1829.96–1861.09 | 15.56 | 539,758 | 60.03 | 29.21 | 29.20–29.40 |
| `retry_std_1000000_stream` | 111.23 (116,629,309) | 176.74 | 4.82 | `target_reproduced` (10) | 496 | 3/3 | 1789.60 | 1788.36–1804.84 | 8.24 | 558,783 | 62.15 | 29.40 | 29.20–29.41 |
| `dispatch_clean_1000000_stream` | 134.80 (141,347,598) | 200.81 | 4.81 | `clean` (0) | 1,000,000 | 3/3 | 2886.64 | 2863.41–2891.64 | 14.11 | 346,424 | 46.70 | 158.62 | 158.61–158.63 |
| `dispatch_std_1000000_stream` | 134.80 (141,351,682) | 204.37 | 4.82 | `target_reproduced` (10) | 833,333 | 3/3 | 2767.36 | 2756.09–2767.44 | 5.67 | 361,355 | 48.71 | 135.65 | 135.61–135.76 |

Note: On `standard` profiles, simulation halts at the first failure (`Processed`), while `replay --stream` continues parsing and validating all remaining tail lines up to `1,000,000` records (`Records/s = 1,000,000 / replay_s`). `reduce` remains in-memory (up to 100,000 events / 64 MiB).

## 7. Honest Engineering Recommendation

- **`ddmin` (default baseline)**: **Keep as a simple model-independent fallback, though consider `hierarchical` for coupled workloads.** At N=2048, `ddmin` achieves 140 evals, 26.63 ms, 1.00x vs `ddmin` on `retry` and 206 evals, 68.84 ms, 1.00x vs `ddmin` on `dispatch`, avoiding `single_delete`'s quadratic cost. However, on heavy same-bay coupling (`dispatch_interdep_512`), `ddmin` blows up to 15,010 evals / 901.03 ms (kept 217), whereas `ddmin_cached` runs in 908.57 ms (0.99x vs `ddmin`) at 10.77 MiB RSS.
- **`hierarchical`**: **Strongest general-purpose improvement; justifies its complexity.** Zero model-specific coupling, delivers 75 evals, 26.20 ms, 1.02x vs `ddmin` on `retry_std_2048` and 110 evals, 45.35 ms, 1.52x vs `ddmin` on `dispatch_std_2048`, and adds adjacent-pair cleanup for coupled setup/teardown pairs that single-element deletion cannot break. On `dispatch_interdep_512`, `hierarchical` remains strong on output size (135 events kept vs `ddmin`'s 217, `single_delete`'s 289, `probdd`'s 191, and `wprobdd`'s 149) at 1,473 evals / 186.78 ms (4.82x vs `ddmin`), though `probdd`/`wprobdd` run faster with fewer evaluations.
- **`dependency`**: **Justified when advisory hints are cheap and isolated; do not rely on it alone.** On `retry_std_2048` (6 evals, 25.36 ms, 1.05x vs `ddmin`) and `dispatch_std_2048` (8 evals, 29.19 ms, 2.36x vs `ddmin`), advisory slicing cuts evaluations dramatically. On coupled workloads (`retry_same_actor_512`: 57 evals, 21.14 ms, 1.02x vs `ddmin`; `dispatch_interdep_512`: 6116 evals, 373.10 ms, 2.41x vs `ddmin`, kept 113), the slice advantage shrinks and it relies on right-to-left `ddmin` fallback—showing why replay-verified fallback and exhaustive 1-minimal verification remain mandatory.
- **`probdd` (Wang et al., ESEC/FSE 2021, `p_init=0.1`)**: **Keep selectable for dense coupled traces; do NOT replace `ddmin`/`hierarchical` as default for sparse traces with fixed `p_init=0.1`.** On dense coupled `dispatch_interdep_512`, it achieves 868 evals (705 invalid), 138.22 ms (6.52x vs `ddmin`, 1.35x vs `hierarchical`), keeping 191 events. On sparse same-actor `retry_same_actor_512` (4-event core), it trails `ddmin`/`hierarchical`/`dependency` (78 evals, 23.76 ms, 0.91x vs `ddmin`). On sparse `N=2048`, fixed `p_init=0.1` limits batch drops to ~9–10 events/step, trailing `ddmin`/`hierarchical`/`dependency`: `retry_std_2048` (259 evals, 67.24 ms, 0.40x vs `ddmin`), `dispatch_std_2048` (265 evals, 167.49 ms, 0.41x vs `ddmin`). Still substantially faster than `single_delete` at N=2048.
- **`wprobdd` (Zhou et al., ICSE 2025, `p_init=0.1`, JSONL byte weights)**: **Keep selectable for dense coupled traces; do NOT replace `ddmin`/`hierarchical` as default for sparse traces with fixed `p_init=0.1`.** On dense coupled `dispatch_interdep_512`, it achieves 712 evals (561 invalid), 117.56 ms (7.66x vs `ddmin`, 1.59x vs `hierarchical`), keeping 149 events. On sparse same-actor `retry_same_actor_512` (4-event core), it trails `ddmin`/`hierarchical`/`dependency` (90 evals, 23.60 ms, 0.92x vs `ddmin`). On sparse `N=2048`, fixed `p_init=0.1` limits batch drops to ~9–10 events/step, trailing `ddmin`/`hierarchical`/`dependency`: `retry_std_2048` (267 evals, 72.74 ms, 0.37x vs `ddmin`), `dispatch_std_2048` (257 evals, 169.49 ms, 0.41x vs `ddmin`). Weighting by serialized JSONL line length changes deletion ordering and 1-minimal trajectories; still substantially faster than `single_delete` at N=2048.
- **`ddmin_cached` (`PrefixCheckpointCache` v2)**: **Keep opt-in (`--checkpoint-cache`); modest gain on at least one N=2048 case with higher peak RSS.** `retry_std_2048`: 0.86x wall, peak RSS 5.67→7.28 MiB; `dispatch_std_2048`: 1.10x wall, peak RSS 7.80→16.00 MiB. `dispatch_interdep_512`: 0.99x wall, peak RSS 5.48→10.77 MiB. Note: `dispatch_std_2048` min–max ranges overlap (`ddmin` 59.12–72.09 vs `ddmin_cached` 61.52–68.26 ms, n=3), so this modest gain lies within host jitter.

## 8. Limitations & Confounding Factors

- **Primary limitation**: Subprocess-level wall-clock timing includes Windows process launch, CRT startup, JSONL parsing/serialization, and atomic disk write (~18.24 ms empty spawn floor on this host), which compresses measured speedups on fast 512-event runs and mixes I/O with reducer CPU cost.
- **Sample size & host noise**: `n=5` (512/custom/clean) and `n=3` (2048 and 10k–100k replay) on a shared Windows 11 desktop without CPU pinning, frequency locking, or Windows Defender exclusion; OS scheduling, background services, and filesystem page caching introduce spread (hence no `p95`/`p99` claims).
- **Single seed & synthetic workloads**: All measurements use `seed=17` on synthetic Case A (`retry`) and Case B (`dispatch`) traces. Real distributed-system logs with different failure multiplicities, coupling graphs, or larger minimal cores (`k >> 5`) will shift relative rankings.
- **1-minimality only**: All successful reducers guarantee 1-minimality (verified by exhaustive single-deletion pass + cold replay), never global shortest length. Distinct valid 1-minimal sets on coupled workloads are expected and explicitly disclosed.
- **Excluded compilers/OSes**: Only Windows `MSVC 19.44.35229.0` `Release` was timed. Linux GCC/Clang Release builds (WSL/Docker unavailable locally) and sanitizer builds (excluded by protocol) were not timed.

## 9. Raw Data

- Machine-readable raw observations (every warmup, repetition, execution order, exit code, `retained_event_ids`, `peak_working_set_bytes`, `peak_pagefile_bytes`, and invalid/timeout records): [docs/benchmarks/raw/results.json](raw/results.json)
- Runner: [benchmarks/run_benchmarks.py](../../benchmarks/run_benchmarks.py)
- Analyzer: [benchmarks/analyze_benchmarks.py](../../benchmarks/analyze_benchmarks.py)
