# ReplayFold Release-Mode Benchmark Results

All numbers below are generated deterministically from [raw/results.json](file:///D:/ReplayFold/docs/benchmarks/raw/results.json) via `benchmarks/analyze_benchmarks.py`. No numbers are hand-edited, extrapolated, or captured from sanitizer/debug builds. All results are **simulation evidence** on synthetic discrete-event traces.

## 1. Environment & Provenance

| Field | Value |
| --- | --- |
| Timestamp (UTC) | `2026-12-20T15:48:01Z` |
| Git revision | `f8ef670` (working tree dirty: `True`) |
| OS | `Windows-11-10.0.26300-SP0 (AMD64)` |
| CPU | `13th Gen Intel(R) Core(TM) i7-13650HX` (20 logical CPUs; nominal MHz: `2803`) |
| RAM (total / available at start) | 24283.87 MiB / 11628.86 MiB |
| Compiler & build | `MSVC 19.44.35229.0`, `Release`, C++`20`, flags `/O2 /Ob2 /DNDEBUG` |
| Measured binary | `D:\ReplayFold\build\win-msvc-release\replayfold.exe` (518,144 bytes, SHA-256 `a0d064386fb10e9c...`) |
| Python runner | `Python 3.13.3` (stdlib only) |
| Wall clock | `time.perf_counter_ns` (reported resolution: `100.0` ns) |
| Peak memory API | `Windows K32GetProcessMemoryInfo (PeakWorkingSetSize / PeakPagefileUsage)` |
| Seed | `17` |
| Protocol | `1` warmup + `5` interleaved reps (standard/custom/clean) or `3` interleaved reps (2048 & 10k-100k replay); rotated round-robin per repetition; `single_delete` N=2048 cap: budget=`3000`, timeout=`60.0s` |

## 2. Reproduction Command

```powershell
C:\Users\Lenovo\AppData\Local\Programs\Python\Python313\python.exe D:\ReplayFold\benchmarks\run_benchmarks.py
C:\Users\Lenovo\AppData\Local\Programs\Python\Python313\python.exe D:\ReplayFold\benchmarks\analyze_benchmarks.py --verify D:\ReplayFold\docs\benchmarks\RESULTS.md
```

Quick smoke test (~10 s, does not overwrite published `results.json` unless `--out` is passed):
```powershell
C:\Users\Lenovo\AppData\Local\Programs\Python\Python313\python.exe D:\ReplayFold\benchmarks\run_benchmarks.py --smoke
```

## 3. Measurement Boundaries & Spawn Baseline

- **Excluded from timing**: Trace fixture generation (`replayfold generate` or Python custom-fixture writer) and fixture validity checks (`replay --policy faulty` / `fixed`) run once per workload before timing begins; generation times are recorded separately in `results.json`.
- **Included in `reduce` wall time**: Full Windows subprocess execution of `replayfold reduce` — process launch/CRT startup, input JSONL file read & strict parse, baseline replay, optional `BuildDependencyHint`, reducer loop (in-memory candidate replays, plus cache lookup/store for `ddmin_cached`), atomic reduced-trace write, cold re-parse & cold replay verification from disk, and JSON verification serialization to stdout. The CLI does not emit internal phase timestamps, so spawn + file I/O + replay + reduction are **not** split inside a single `reduce` call.
- **Included in `replay` wall time**: Full subprocess execution of `replayfold replay` — process launch, JSONL file read & strict parse, full simulation, and JSON stdout output.
- **Cache telemetry**: The CLI emits `hits` and `misses` on stderr when `--checkpoint-cache` is enabled; `evictions`, `stores`, `events_reused`, and `events_replayed` are not emitted by the CLI and are recorded as `null` in raw JSON (never inferred).
- **Statistics**: Median, min, max, and IQR (`Q3 - Q1`, linear type-7 interpolation). Tail percentiles (`p95`/`p99`) are intentionally omitted because sample sizes (`n=3` or `n=5`) are too small for reliable tail estimation.
- **Subprocess spawn baseline (`replayfold --version`, n=5)**: median **18.21 ms** (min 16.23, max 21.37, IQR 2.62 ms), peak RSS median **4.57 MiB**. Any 512-event reduction near ~18.21 ms is therefore heavily dominated by fixed process-spawn overhead rather than reducer CPU work.

## 4. Falsifiable Hypotheses & Results

- **H1 (Isolated-noise eval reduction >10x vs `single_delete`)**: **Partially supported / refuted on at least one case**. `retry_std_512`: ddmin=3.9x (136 vs 529), hierarchical=7.2x (73 vs 529), dependency=88.2x (6 vs 529); `retry_std_2048`: ddmin=14.8x (140 vs 2065), hierarchical=27.5x (75 vs 2065), dependency=344.2x (6 vs 2065); `dispatch_std_512`: ddmin=3.2x (162 vs 518), hierarchical=5.8x (90 vs 518), dependency=64.8x (8 vs 518); `dispatch_std_2048`: ddmin=10.0x (206 vs 2054), hierarchical=18.7x (110 vs 2054), dependency=256.8x (8 vs 2054).
- **H2 (Dependency hints shine on isolated noise, lose edge on coupled histories)**: **Partially supported**. Isolated: `retry_std_512` dep=6 vs ddmin=136 / hier=73; `retry_std_2048` dep=6 vs ddmin=140 / hier=75; `dispatch_std_512` dep=8 vs ddmin=162 / hier=90; `dispatch_std_2048` dep=8 vs ddmin=206 / hier=110; `dispatch_competing_512` dep=9 vs ddmin=144 / hier=87. Coupled: `retry_same_actor_512` dep=57 evals / 29.23 ms vs ddmin=54 evals / 36.15 ms; `dispatch_interdep_512` dep=6116 evals / 503.40 ms vs ddmin=15010 evals / 1197.46 ms.
- **H3 (`hierarchical` uses fewer evaluations than `ddmin`)**: **Supported**. `retry_std_512` hier=73 vs ddmin=136; `retry_std_2048` hier=75 vs ddmin=140; `retry_same_actor_512` hier=46 vs ddmin=54; `dispatch_std_512` hier=90 vs ddmin=162; `dispatch_std_2048` hier=110 vs ddmin=206; `dispatch_competing_512` hier=87 vs ddmin=144; `dispatch_interdep_512` hier=1473 vs ddmin=15010.
- **H4 (`ddmin --checkpoint-cache` hits prefix cache and accelerates N=2048)**: **Refuted or inconclusive at N=2048 (see wall-time spread vs process overhead)**. `retry_std_512` 29.28 vs 23.45 ms (0.80x, hits=43/misses=92); `dispatch_std_512` 57.43 vs 47.90 ms (0.83x, hits=40/misses=121); `retry_std_2048` 35.43 vs 36.69 ms (1.04x, hits=43/misses=96); `dispatch_std_2048` 147.01 vs 76.11 ms (0.52x, hits=54/misses=151).
- **H5 (Large-trace in-memory replay scaling, `profile=clean`, full parse + replay)**: Observed `retry` 10,000→100,000 (10x events): wall 43.60→258.06 ms (5.92x), peak RSS 8.57→38.70 MiB (4.52x); `dispatch` 10,000→100,000 (10x events): wall 56.54→351.84 ms (6.22x), peak RSS 8.79→45.71 MiB (5.20x) (includes fixed CLI spawn overhead, which flattens the wall-time ratio at 10k).
- **H6 (Clean control early exit after 1 evaluation)**: **Supported** across 2 clean-control workloads.

## 5. Minimization Benchmarks

All variants run against identical pre-generated trace bytes (verified via SHA-256) with identical initial state, faulty policy, and failure target. Peak RSS is Windows `PeakWorkingSetSize` via `K32GetProcessMemoryInfo` (`PeakPagefileUsage` is also captured in `raw/results.json`).

### Case A (`retry`) standard isolated noise, 512 events (`retry_std_512`)

- Fixture: model=`retry`, profile=`standard`, events=512, input=56,404 B, sha256=`474230c3ba76...`, gen=22.94 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=512), naive actor-filter retained=4/512 events
- Note: Golden 4-event core on actor '0' with 7 independent noise actors.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 4 | yes | 529 | 11 | — | 51.66 | 51.02–60.09 | 3.68 | 0.45x | 4.96 |
| `ddmin` | 5/5 | ok | 4 | yes | 136 | 38 | — | 23.45 | 21.62–28.29 | 3.17 | 1.00x | 4.96 |
| `hierarchical` | 5/5 | ok | 4 | yes | 73 | 13 | — | 23.25 | 22.47–34.80 | 1.40 | 1.01x | 5.04 |
| `dependency` | 5/5 | ok | 4 | yes | 6 | 1 | — | 20.89 | 19.97–29.15 | 2.25 | 1.12x | 5.02 |
| `ddmin_cached` | 5/5 | ok | 4 | yes | 136 | 38 | 43/92 | 29.28 | 27.59–30.22 | 2.07 | 0.80x | 7.38 |

### Case A (`retry`) standard isolated noise, 2048 events (`retry_std_2048`)

- Fixture: model=`retry`, profile=`standard`, events=2,048, input=227,076 B, sha256=`2fae9b747f95...`, gen=22.84 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=2048), naive actor-filter retained=4/2,048 events
- Note: Larger isolated-noise Case A trace; tests scaling of O(N^2) vs O(k log N) vs advisory slice and prefix cache.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 3/3 | ok | 4 | yes | 2,065 | 11 | — | 339.76 | 328.25–348.57 | 10.16 | 0.11x | 5.60 |
| `ddmin` | 3/3 | ok | 4 | yes | 140 | 38 | — | 36.69 | 33.96–39.35 | 2.70 | 1.00x | 5.63 |
| `hierarchical` | 3/3 | ok | 4 | yes | 75 | 13 | — | 32.78 | 29.52–50.77 | 10.63 | 1.12x | 5.30 |
| `dependency` | 3/3 | ok | 4 | yes | 6 | 1 | — | 36.54 | 34.29–43.29 | 4.50 | 1.00x | 5.21 |
| `ddmin_cached` | 3/3 | ok | 4 | yes | 140 | 38 | 43/96 | 35.43 | 33.78–40.91 | 3.57 | 1.04x | 8.82 |

### Case A (`retry`) same-actor noise, 512 events (`retry_same_actor_512`)

- Fixture: model=`retry`, profile=`custom_same_actor`, events=512, input=55,019 B, sha256=`9a35046a6de9...`, gen=5.59 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=496), fixed=`clean` (events_processed=512), naive actor-filter retained=512/512 events
- Note: All 512/512 events belong to actor '0'; naive actor filtering achieves 0% reduction. Repeated SAVEs between 38..495 create valid alternate 1-minimal checkpoints and disable dependency actor slicing.
- Equivalence check: **PASS with 4 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 4 | no (diff 1-min) | 522 | 5 | — | 64.92 | 55.42–72.30 | 12.98 | 0.56x | 4.95 |
| `ddmin` | 5/5 | ok | 4 | yes | 54 | 10 | — | 36.15 | 24.10–39.08 | 3.54 | 1.00x | 4.93 |
| `hierarchical` | 5/5 | ok | 4 | no (diff 1-min) | 46 | 4 | — | 33.00 | 25.52–47.38 | 18.64 | 1.10x | 4.94 |
| `dependency` | 5/5 | ok | 4 | no (diff 1-min) | 57 | 8 | — | 29.23 | 27.10–41.62 | 5.57 | 1.24x | 4.94 |
| `ddmin_cached` | 5/5 | ok | 4 | yes | 54 | 10 | 16/37 | 32.69 | 28.24–44.86 | 7.94 | 1.11x | 5.07 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `['337', '339', '493', '496']`
- `ddmin`: `['337', '338', '493', '496']`
- `hierarchical`: `['260', '489', '490', '496']`
- `dependency`: `['251', '252', '490', '496']`
- `ddmin_cached`: `['337', '338', '493', '496']`

### Case B (`dispatch`, 100 rovers) standard warehouse, 512 events (`dispatch_std_512`)

- Fixture: model=`dispatch`, profile=`standard`, events=512, rovers=100, input=68,378 B, sha256=`d6f48e32b507...`, gen=28.38 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=426), fixed=`clean` (events_processed=512)
- Note: Golden 5-event stale-release conflict on bay 'X'; noise on 10 distinct bays.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 5 | yes | 518 | 4 | — | 105.43 | 98.62–114.82 | 8.49 | 0.45x | 5.05 |
| `ddmin` | 5/5 | ok | 5 | yes | 162 | 72 | — | 47.90 | 36.91–55.60 | 10.76 | 1.00x | 5.16 |
| `hierarchical` | 5/5 | ok | 5 | yes | 90 | 24 | — | 36.21 | 31.52–49.05 | 9.88 | 1.32x | 5.02 |
| `dependency` | 5/5 | ok | 5 | yes | 8 | 2 | — | 26.97 | 24.88–42.39 | 15.85 | 1.78x | 5.06 |
| `ddmin_cached` | 5/5 | ok | 5 | yes | 162 | 72 | 40/121 | 57.43 | 53.16–60.80 | 3.79 | 0.83x | 10.94 |

### Case B (`dispatch`, 100 rovers) standard warehouse, 2048 events (`dispatch_std_2048`)

- Fixture: model=`dispatch`, profile=`standard`, events=2,048, rovers=100, input=275,790 B, sha256=`c540a2aca4cb...`, gen=27.73 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=1706), fixed=`clean` (events_processed=2048)
- Note: Larger 100-rover warehouse trace; tests scaling and prefix-cache amortization.
- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, `one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 3/3 | ok | 5 | yes | 2,054 | 4 | — | 1059.20 | 1025.57–1082.76 | 28.59 | 0.07x | 5.89 |
| `ddmin` | 3/3 | ok | 5 | yes | 206 | 92 | — | 76.11 | 70.79–77.24 | 3.23 | 1.00x | 7.77 |
| `hierarchical` | 3/3 | ok | 5 | yes | 110 | 28 | — | 68.27 | 50.66–69.09 | 9.22 | 1.11x | 6.30 |
| `dependency` | 3/3 | ok | 5 | yes | 8 | 2 | — | 51.19 | 34.14–51.91 | 8.89 | 1.49x | 5.61 |
| `ddmin_cached` | 3/3 | ok | 5 | yes | 206 | 92 | 54/151 | 147.01 | 124.69–148.41 | 11.86 | 0.52x | 25.60 |

### Case B (`dispatch`, 100 rovers) competing failure, 512 events (`dispatch_competing_512`)

- Fixture: model=`dispatch`, profile=`competing`, events=512, rovers=100, input=68,369 B, sha256=`6f0ff1bae97d...`, gen=42.99 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=448), fixed=`clean` (events_processed=512)
- Note: 7-event core where deleting REL A X 12 changes incumbent A/13 -> A/12 (different_failure).
- Equivalence check: **PASS with 2 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 7 | no (diff 1-min) | 520 | 6 | — | 144.12 | 113.22–161.27 | 29.90 | 0.27x | 5.01 |
| `ddmin` | 5/5 | ok | 5 | yes | 144 | 63 | — | 38.77 | 28.64–65.42 | 24.72 | 1.00x | 5.09 |
| `hierarchical` | 5/5 | ok | 5 | yes | 87 | 22 | — | 36.14 | 28.02–53.32 | 4.65 | 1.07x | 5.03 |
| `dependency` | 5/5 | ok | 5 | yes | 9 | 2 | — | 29.84 | 23.35–36.79 | 4.90 | 1.30x | 5.06 |
| `ddmin_cached` | 5/5 | ok | 5 | yes | 144 | 63 | 38/105 | 53.79 | 46.93–57.89 | 6.10 | 0.72x | 9.95 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `['64', '128', '192', '256', '320', '384', '448']`
- `ddmin`: `['64', '128', '320', '384', '448']`
- `hierarchical`: `['64', '128', '320', '384', '448']`
- `dependency`: `['64', '128', '320', '384', '448']`
- `ddmin_cached`: `['64', '128', '320', '384', '448']`

### Case B (`dispatch`, 20 rovers) interdependent same-bay contention, 512 events (`dispatch_interdep_512`)

- Fixture: model=`dispatch`, profile=`custom_interdependent_same_bay`, events=512, rovers=20, input=68,233 B, sha256=`601e8152e38e...`, gen=7.84 ms (excluded)
- Validity checks: faulty=`target_reproduced` (events_processed=484), fixed=`clean` (events_processed=512)
- Note: 496/512 events touch target bay 'X' (all events 1..491 including coupled REQUEST/RELEASE pairs and REDELIVER->RELEASE chains). Dependency slicing can only drop the tiny trailing window before falling back to ddmin, and single_delete cannot break coupled (REQUEST, RELEASE) pairs on 'X'.
- Equivalence check: **PASS with 4 distinct valid 1-minimal sets** (same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; see `retained_event_ids` difference column and `raw/results.json`).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 289 | no (diff 1-min) | 802 | 570 | — | 226.35 | 215.74–234.87 | 9.03 | 5.29x | 5.59 |
| `ddmin` | 5/5 | ok | 217 | yes | 15,010 | 14,793 | — | 1197.46 | 1150.99–1234.28 | 40.00 | 1.00x | 5.40 |
| `hierarchical` | 5/5 | ok | 135 | no (diff 1-min) | 1,473 | 1,251 | — | 239.23 | 220.19–269.89 | 24.06 | 5.01x | 5.10 |
| `dependency` | 5/5 | ok | 113 | no (diff 1-min) | 6,116 | 5,629 | — | 503.40 | 482.26–517.32 | 11.48 | 2.38x | 5.18 |
| `ddmin_cached` | 5/5 | ok | 217 | yes | 15,010 | 14,793 | 3882/11127 | 1505.25 | 1480.84–1537.90 | 11.88 | 0.80x | 16.24 |

Distinct retained 1-minimal event sets observed:
- `single_delete`: `[1, 2, 3, 4, 5, ..., 471, 481, 484] (289 ids)`
- `ddmin`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (217 ids)`
- `hierarchical`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (135 ids)`
- `dependency`: `[23, 27, 28, 30, 31, ..., 471, 481, 484] (113 ids)`
- `ddmin_cached`: `[1, 2, 5, 7, 8, ..., 471, 481, 484] (217 ids)`

### Clean control (`retry`), 512 events (`retry_clean_512`)

- Fixture: model=`retry`, profile=`clean`, events=512, input=56,522 B, sha256=`329034439d37...`, gen=36.30 ms (excluded)
- Validity checks: faulty=`clean` (events_processed=512), fixed=`clean` (events_processed=512)
- Note: No invariant violation; reduce must exit after 1 baseline evaluation.
- Equivalence check: **PASS** (all variants exited cleanly with `baseline_not_reproduced` after 1 evaluation).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 512 | — | 1 | 0 | — | 24.84 | 24.05–25.72 | 0.26 | 1.21x | 4.90 |
| `ddmin` | 5/5 | ok | 512 | — | 1 | 0 | — | 30.14 | 26.41–35.09 | 4.61 | 1.00x | 4.90 |
| `hierarchical` | 5/5 | ok | 512 | — | 1 | 0 | — | 28.50 | 26.04–42.17 | 2.48 | 1.06x | 4.89 |
| `dependency` | 5/5 | ok | 512 | — | 1 | 0 | — | 27.43 | 25.50–41.10 | 1.03 | 1.10x | 4.90 |
| `ddmin_cached` | 5/5 | ok | 512 | — | 1 | 0 | 0/0 | 25.72 | 24.25–36.74 | 2.00 | 1.17x | 4.93 |

### Clean control (`dispatch`, 100 rovers), 512 events (`dispatch_clean_512`)

- Fixture: model=`dispatch`, profile=`clean`, events=512, rovers=100, input=67,769 B, sha256=`49c4b72037de...`, gen=37.27 ms (excluded)
- Validity checks: faulty=`clean` (events_processed=512), fixed=`clean` (events_processed=512)
- Note: No invariant violation; reduce must exit after 1 baseline evaluation.
- Equivalence check: **PASS** (all variants exited cleanly with `baseline_not_reproduced` after 1 evaluation).

| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |
| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| `single_delete` | 5/5 | ok | 512 | — | 1 | 0 | — | 29.14 | 26.51–34.45 | 0.39 | 0.93x | 5.02 |
| `ddmin` | 5/5 | ok | 512 | — | 1 | 0 | — | 27.20 | 25.80–42.67 | 5.29 | 1.00x | 5.02 |
| `hierarchical` | 5/5 | ok | 512 | — | 1 | 0 | — | 30.36 | 24.86–32.94 | 2.23 | 0.90x | 5.02 |
| `dependency` | 5/5 | ok | 512 | — | 1 | 0 | — | 30.55 | 24.74–47.72 | 15.49 | 0.89x | 5.02 |
| `ddmin_cached` | 5/5 | ok | 512 | — | 1 | 0 | 0/0 | 26.22 | 25.18–39.02 | 3.87 | 1.04x | 5.06 |

## 6. Large-Trace Replay Feasibility (No Minimization)

Measured with `profile=clean` so `events_processed == event_count` (no early stop on a synthetic fault at event 496). Default in-memory limit in `docs/TRACE.md` is **100,000 events / 64 MiB**.

| Workload | Events | File MiB | Processed | Reps (ok/tot) | Median ms | Min–Max ms | IQR ms | Events/s (med) | MiB/s (med) | Peak RSS MiB (med) | Peak RSS Min–Max MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `retry_clean_10000` | 10,000 | 1.06 | 10,000 | 3/3 | 43.60 | 43.26–45.47 | 1.10 | 229,338 | 24.42 | 8.57 | 8.56–8.69 |
| `dispatch_clean_10000` | 10,000 | 1.29 | 10,000 | 3/3 | 56.54 | 54.53–58.09 | 1.78 | 176,872 | 22.83 | 8.79 | 8.79–8.80 |
| `retry_clean_50000` | 50,000 | 5.42 | 50,000 | 3/3 | 148.24 | 143.87–151.27 | 3.70 | 337,285 | 36.57 | 25.11 | 25.10–25.23 |
| `dispatch_clean_50000` | 50,000 | 6.58 | 50,000 | 3/3 | 183.46 | 181.79–183.82 | 1.02 | 272,537 | 35.87 | 26.43 | 26.40–26.44 |
| `retry_clean_100000` | 100,000 | 10.87 | 100,000 | 3/3 | 258.06 | 255.00–259.28 | 2.14 | 387,510 | 42.12 | 38.70 | 38.70–38.70 |
| `dispatch_clean_100000` | 100,000 | 13.19 | 100,000 | 3/3 | 351.84 | 349.17–354.84 | 2.84 | 284,222 | 37.50 | 45.71 | 45.71–45.72 |

**Excluded workload — 1,000,000-event streaming mode**: **Not measured and not extrapolated.** `docs/TRACE.md` specifies an opt-in streaming limit of 1,000,000 events / 512 MiB with O(1) pending-window buffering, but a separate streaming CLI path is not yet implemented; the current `replay` command loads the entire trace into memory (`ParseTraceFile`).

## 7. Honest Engineering Recommendation

- **`ddmin` (default baseline)**: **Keep as a simple model-independent fallback, though consider `hierarchical` for coupled workloads.** At N=2048, `ddmin` achieves 140 evals, 36.69 ms, 1.00x vs `ddmin` on `retry` and 206 evals, 76.11 ms, 1.00x vs `ddmin` on `dispatch`, avoiding `single_delete`'s quadratic cost. However, on heavy same-bay coupling (`dispatch_interdep_512`), `ddmin` blows up to 15,010 evals / 1197.46 ms (kept 217), whereas `ddmin_cached` runs in 1505.25 ms (0.80x vs `ddmin`) at 16.24 MiB RSS.
- **`hierarchical`**: **Strongest general-purpose improvement; justifies its complexity.** Zero model-specific coupling, delivers 75 evals, 32.78 ms, 1.12x vs `ddmin` on `retry_std_2048` and 110 evals, 68.27 ms, 1.11x vs `ddmin` on `dispatch_std_2048`, and adds adjacent-pair cleanup for coupled setup/teardown pairs that single-element deletion cannot break. On `dispatch_interdep_512`, `hierarchical` is the clear winner on speed/output balance: 1,473 evals, 239.23 ms (5.01x vs `ddmin`), keeping 135 events vs `ddmin`'s 217 and `single_delete`'s 289.
- **`dependency`**: **Justified when advisory hints are cheap and isolated; do not rely on it alone.** On `retry_std_2048` (6 evals, 36.54 ms, 1.00x vs `ddmin`) and `dispatch_std_2048` (8 evals, 51.19 ms, 1.49x vs `ddmin`), advisory slicing cuts evaluations dramatically. On coupled workloads (`retry_same_actor_512`: 57 evals, 29.23 ms, 1.24x vs `ddmin`; `dispatch_interdep_512`: 6116 evals, 503.40 ms, 2.38x vs `ddmin`, kept 113), the slice advantage shrinks and it relies on right-to-left `ddmin` fallback—showing why replay-verified fallback and exhaustive 1-minimal verification remain mandatory.
- **`ddmin_cached` (`PrefixCheckpointCache`)**: **Keep opt-in / do NOT enable by default at N<=2048; current linear prefix scan and snapshot copy overhead eat into or negate replay savings at these sizes.** `retry_std_2048`: 1.04x wall, peak RSS 5.63→8.82 MiB; `dispatch_std_2048`: 0.52x wall, peak RSS 7.77→25.60 MiB.

## 8. Limitations & Confounding Factors

- **Primary limitation**: Subprocess-level wall-clock timing includes Windows process launch, CRT startup, JSONL parsing/serialization, and atomic disk write (~18.21 ms empty spawn floor on this host), which compresses measured speedups on fast 512-event runs and mixes I/O with reducer CPU cost.
- **Sample size & host noise**: `n=5` (512/custom/clean) and `n=3` (2048 and 10k–100k replay) on a shared Windows 11 desktop without CPU pinning, frequency locking, or Windows Defender exclusion; OS scheduling, background services, and filesystem page caching introduce spread (hence no `p95`/`p99` claims).
- **Single seed & synthetic workloads**: All measurements use `seed=17` on synthetic Case A (`retry`) and Case B (`dispatch`) traces. Real distributed-system logs with different failure multiplicities, coupling graphs, or larger minimal cores (`k >> 5`) will shift relative rankings.
- **1-minimality only**: All successful reducers guarantee 1-minimality (verified by exhaustive single-deletion pass + cold replay), never global shortest length. Distinct valid 1-minimal sets on coupled workloads are expected and explicitly disclosed.
- **Excluded compilers/OSes**: Only Windows `MSVC 19.44.35229.0` `Release` was timed. Linux GCC/Clang Release builds (WSL/Docker unavailable locally) and sanitizer builds (excluded by protocol) were not timed.

## 9. Raw Data

- Machine-readable raw observations (every warmup, repetition, execution order, exit code, `retained_event_ids`, `peak_working_set_bytes`, `peak_pagefile_bytes`, and invalid/timeout records): [docs/benchmarks/raw/results.json](file:///D:/ReplayFold/docs/benchmarks/raw/results.json)
- Runner: [benchmarks/run_benchmarks.py](file:///D:/ReplayFold/benchmarks/run_benchmarks.py)
- Analyzer: [benchmarks/analyze_benchmarks.py](file:///D:/ReplayFold/benchmarks/analyze_benchmarks.py)
