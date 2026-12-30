# ReplayFold v1.0.0 Controlled Benchmarks

All engine, CLI, and SHM measurements in this document are generated verbatim from the checked-in raw JSON artifacts:
- [`docs/benchmarks/m8_raw_msvc.json`](benchmarks/m8_raw_msvc.json)
- [`docs/benchmarks/m8_raw_clang.json`](benchmarks/m8_raw_clang.json)
- [`docs/benchmarks/shm_raw_msvc.json`](benchmarks/shm_raw_msvc.json)
- [`docs/benchmarks/shm_raw_clang.json`](benchmarks/shm_raw_clang.json)

The single browser Canvas frame measurement in §10 comes from our headless Chrome 2× HiDPI CDP capture run (no separate raw JSON artifact checked in).

Zero numbers are interpolated, fabricated, or filtered to hide outliers. Prior strategy benchmarks (`ddmin` / `probdd` / `wprobdd` / 1M JSONL streaming) remain in [`docs/benchmarks/RESULTS.md`](benchmarks/RESULTS.md).

## 1. Environment & Build Metadata

| Field | MSVC Release (`m8-msvc-rel`) | Clang Release (`m8-clang-rel`) |
| --- | --- | --- |
| Compiler | `msvc-1944` | `clang-21.1.8` |
| Build Flags | `/DWIN32 /D_WINDOWS /EHsc /O2 /Ob2 /DNDEBUG -std:c++20 -MD -Z7 /W4 /permissive- /utf-8 /EHsc` | `-O3 -DNDEBUG -std=c++20 -D_DLL -D_MT -Xclang --dependent-lib=msvcrt -fvisibility-inlines-hidden -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wsign-conversion` |
| Git SHA / Dirty | `82edb00` (`dirty=false`) | `82edb00` (`dirty=false`) |
| OS | `Windows-11-10.0.26300-SP0` | `Windows-11-10.0.26300-SP0` |
| CPU | 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs) | 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs) |
| Python | `3.13.3` | `3.13.3` |
| Timestamp (UTC) | `2026-12-29T20:30:41Z` | `2026-12-29T20:33:06Z` |
| Anti-DCE Blackhole | `47` (`volatile` + `_ReadWriteBarrier`) | `47` (`asm volatile` + `volatile`) |

## 2. Reproduction Commands

```powershell
# Build dedicated Release benchmark binaries (REPLAYFOLD_BUILD_BENCHMARKS defaults to OFF)
cmake -S . -B build/m8-msvc-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl -DREPLAYFOLD_BUILD_BENCHMARKS=ON -DREPLAYFOLD_BUILD_TESTS=OFF -DREPLAYFOLD_BUILD_EXAMPLES=OFF
cmake --build build/m8-msvc-rel --target replayfold replayfold_m8_bench replayfold_shm_bench
cmake -S . -B build/m8-clang-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DREPLAYFOLD_BUILD_BENCHMARKS=ON -DREPLAYFOLD_BUILD_TESTS=OFF -DREPLAYFOLD_BUILD_EXAMPLES=OFF
cmake --build build/m8-clang-rel --target replayfold replayfold_m8_bench replayfold_shm_bench

# Run sequentially on a clean working tree to avoid cross-process CPU contention
python tools/generate_studio_samples.py --cli build/m8-msvc-rel/replayfold.exe --out-dir $env:TEMP/rf_v1_bench/samples --large-events 131072
python benchmarks/run_m8_benchmarks.py m8-msvc-rel $env:TEMP/rf_v1_bench/m8_raw_msvc.json $env:TEMP/rf_v1_bench/samples/large_131072.rftf
python benchmarks/run_m8_benchmarks.py m8-clang-rel $env:TEMP/rf_v1_bench/m8_raw_clang.json $env:TEMP/rf_v1_bench/samples/large_131072.rftf
build/m8-msvc-rel/replayfold_shm_bench.exe
build/m8-clang-rel/replayfold_shm_bench.exe
```

## 3. Instrumentation Hot-Path Overhead (`ns/op`)

Fast paths: `3` warmups, `15` trials × `1,000,000` iterations. Active paths: `0` warmups, `15` trials × `20,000` iterations (flushed/stopped before reading stats).

| Compiler | Mode | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | Native baseline | 0.533 | 0.611 | 0.613 | 0.040 | 0.511 | 0.613 | 15 |
| MSVC | `REPLAYFOLD_DISABLE=1` (separate TU) | 1.028 | 1.074 | 1.099 | 0.017 | 1.023 | 1.105 | 15 |
| MSVC | Runtime-disabled hot-toggle | 1.025 | 1.033 | 1.034 | 0.007 | 1.023 | 1.034 | 15 |
| MSVC | Active C99 `rf_recorder_record_op` (file) | 547.965 | 614.500 | 618.160 | 57.350 | 479.870 | 619.075 | 15 |
| MSVC | Active C++ `Recorder::RecordOp` (`NullSink`) | 517.450 | 537.707 | 545.801 | 16.320 | 497.050 | 547.825 | 15 |
| Clang | Native baseline | 0.164 | 0.181 | 0.197 | 0.006 | 0.164 | 0.201 | 15 |
| Clang | `REPLAYFOLD_DISABLE=1` (separate TU) | 0.204 | 0.215 | 0.226 | 0.000 | 0.204 | 0.228 | 15 |
| Clang | Runtime-disabled hot-toggle | 0.164 | 0.164 | 0.166 | 0.000 | 0.164 | 0.166 | 15 |
| Clang | Active C99 `rf_recorder_record_op` (file) | 411.855 | 440.808 | 452.469 | 20.892 | 386.520 | 455.385 | 15 |
| Clang | Active C++ `Recorder::RecordOp` (`NullSink`) | 411.120 | 435.337 | 448.091 | 20.342 | 387.910 | 451.280 | 15 |

> Post-loop flush confirmed **0 drops**: C99 SDK `300,000` delivered / `0` dropped (MSVC), `300,000` / `0` (Clang); C++ `Recorder` `300,000` / `0` (MSVC), `300,000` / `0` (Clang).

## 4. Shared-Memory Sidecar Ring Hot Path (`replayfold_shm_bench.exe`, `ns/op`)

`15` trials × `200,000` timed publish attempts (preceded by a `50,000`-op warmup) under a saturated local SHM ring (wait-free non-blocking producer + separate drain thread; zero silent drops — `published_ok == consumed`, all overflow counted in `dropped_full`). Totals include the `50,000`-op warmup (`published_ok + dropped_full = 3,050,000`). Raw outputs: [`shm_raw_msvc.json`](benchmarks/shm_raw_msvc.json), [`shm_raw_clang.json`](benchmarks/shm_raw_clang.json).

| Compiler | p50 ns/op | p95 ns/op | p99 ns/op | IQR ns/op | min ns/op | max ns/op | `published_ok` | `consumed` | `dropped_full` | `dropped_oversize` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 52.984 | 75.3216 | 76.2923 | 10.7088 | 14.992 | 76.535 | 1,487,062 | 1,487,062 | 1,562,938 | 0 |
| Clang | 65.731 | 89.3926 | 91.1325 | 24.2775 | 36.618 | 91.5675 | 1,559,934 | 1,559,934 | 1,490,066 | 0 |

## 5. Multi-Threaded Recording Scaling (`NullSink`, `50,000` events/thread)

`1` warmup trial discarded + `5` measured trials per thread count (`ring_capacity=65536`, `kDropWithMarker`). Sampled per-event latency records `1` in `16` events (`ns/op`). Timed window stops after producer `join()` (before `Stop()`).

| Compiler | Threads | eps p50 | eps p95 | eps p99 | eps IQR | eps min | eps max | trials | worst-p99 ns (p50) | delivered | dropped | gaps |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 1 | 4473272.199 | 4738532.265 | 4750566.204 | 327964.077 | 4330241.541 | 4753574.688 | 5 | 100.000 | 250,000 | 0 | 0 |
| MSVC | 2 | 4865540.781 | 5080092.783 | 5080274.442 | 305914.796 | 4670496.474 | 5080319.857 | 5 | 100.000 | 500,000 | 0 | 0 |
| MSVC | 4 | 5433070.011 | 5545324.133 | 5558366.425 | 61585.644 | 5366404.697 | 5561626.998 | 5 | 100.000 | 1,000,000 | 0 | 0 |
| MSVC | 8 | 5479301.937 | 5527520.760 | 5536955.826 | 138729.026 | 5309525.421 | 5539314.593 | 5 | 200.000 | 2,000,000 | 0 | 0 |
| MSVC | 16 | 5301931.759 | 5490630.674 | 5516801.112 | 272308.981 | 4734478.604 | 5523343.722 | 5 | 200.000 | 4,000,000 | 0 | 0 |
| Clang | 1 | 5723115.664 | 6062823.081 | 6073363.489 | 297075.877 | 5447097.786 | 6075998.590 | 5 | 100.000 | 250,000 | 0 | 0 |
| Clang | 2 | 6336613.587 | 6466607.309 | 6471717.195 | 179591.569 | 6259584.990 | 6472994.666 | 5 | 100.000 | 500,000 | 0 | 0 |
| Clang | 4 | 6909345.927 | 6987073.846 | 7001362.751 | 267997.043 | 6383067.000 | 7004934.977 | 5 | 200.000 | 1,000,000 | 0 | 0 |
| Clang | 8 | 7125222.218 | 7309172.854 | 7338170.749 | 98331.408 | 6951770.355 | 7345420.222 | 5 | 200.000 | 2,000,000 | 0 | 0 |
| Clang | 16 | 7202496.385 | 7366281.135 | 7389912.724 | 139514.308 | 7007456.810 | 7395820.622 | 5 | 200.000 | 4,000,000 | 0 | 0 |

> Across all `4,000,000` events per compiler (`16` threads × `50,000` × `5` measured trials), `0` events were dropped.

## 6. Trace Folding & Merkle Performance (`100k` and `1M` Events)

`0` warmups; `5` trials for `100k` (`320` `EventAt` / `80` `Range128` queries), `3` trials for `1M` (`192` `EventAt` / `48` `Range128` queries), and `10` trials for `Diff`.

| Compiler | Workload | Events | Raw Est (B) | Folded (B) | Ratio | Fold ms p50 (IQR) | Unfold ms p50 (IQR) | EventAt us p50 / p95 / p99 | Range128 us p50 / p95 / p99 | Diff ms p50 (comps / pruned) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | `tight_loop` | 100,000 | 7,007,948 | 7,250 | 966.614x | 345.017 (9.526) | 73.402 (10.793) | 0.600 / 0.900 / 1.481 | 72.400 / 97.905 / 166.642 | 12.514 (38 / 18) |
| MSVC | `tight_loop` | 1,000,000 | 70,078,268 | 67,530 | 1037.735x | 3551.849 (49.211) | 723.112 (5.512) | 0.800 / 1.100 / 1.709 | 72.450 / 88.430 / 98.680 | 12.901 (47 / 24) |
| MSVC | `rpc_messaging` | 100,000 | 7,976,698 | 137,698 | 57.929x | 297.724 (9.725) | 50.496 (0.279) | 0.900 / 1.700 / 2.381 | 52.000 / 101.170 / 125.311 | 12.159 (38 / 18) |
| MSVC | `rpc_messaging` | 1,000,000 | 79,765,768 | 1,414,718 | 56.383x | 3188.119 (45.177) | 534.175 (5.979) | 1.400 / 2.500 / 2.909 | 58.000 / 74.035 / 147.309 | 10.858 (47 / 24) |
| MSVC | `concurrent_sm` | 100,000 | 8,894,068 | 1,154,643 | 7.703x | 949.021 (14.524) | 43.154 (2.416) | 1.100 / 1.900 / 2.724 | 48.500 / 61.940 / 64.200 | 11.806 (38 / 18) |
| MSVC | `concurrent_sm` | 1,000,000 | 89,936,964 | 51,560,874 | 1.744x | 5990.421 (109.909) | 307.544 (17.858) | 1.600 / 3.545 / 5.172 | 22.650 / 88.620 / 96.185 | 14.828 (47 / 24) |
| Clang | `tight_loop` | 100,000 | 7,007,948 | 7,250 | 966.614x | 332.645 (17.246) | 64.122 (0.930) | 0.600 / 0.900 / 1.181 | 78.800 / 87.935 / 112.566 | 12.548 (38 / 18) |
| Clang | `tight_loop` | 1,000,000 | 70,078,268 | 67,530 | 1037.735x | 3436.515 (128.183) | 693.310 (5.055) | 0.900 / 1.600 / 6.020 | 81.400 / 145.140 / 169.162 | 12.594 (47 / 24) |
| Clang | `rpc_messaging` | 100,000 | 7,976,698 | 137,698 | 57.929x | 290.434 (20.197) | 40.421 (2.276) | 0.700 / 1.300 / 1.581 | 42.900 / 81.625 / 88.119 | 12.255 (38 / 18) |
| Clang | `rpc_messaging` | 1,000,000 | 79,765,768 | 1,414,718 | 56.383x | 3181.515 (64.053) | 480.185 (8.395) | 1.200 / 1.800 / 2.318 | 51.900 / 69.145 / 79.943 | 12.326 (47 / 24) |
| Clang | `concurrent_sm` | 100,000 | 8,894,068 | 1,154,643 | 7.703x | 991.696 (35.571) | 44.396 (5.133) | 1.300 / 2.605 / 3.481 | 51.100 / 99.635 / 117.137 | 9.729 (38 / 18) |
| Clang | `concurrent_sm` | 1,000,000 | 89,936,964 | 51,560,874 | 1.744x | 6049.524 (86.776) | 283.335 (8.153) | 1.750 / 3.745 / 4.762 | 13.050 / 61.220 / 93.539 | 11.085 (47 / 24) |

## 7. Causal Reduction (`ReduceCausalTraceIndices`)

`1` warmup trial discarded + `5` measured trials.

| Compiler | Original | Retained | Ratio | Evals | `causal_one_minimal` | p50 ms | p95 ms | p99 ms | IQR ms | min ms | max ms | trials |
| --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 1024 | 6 | 170.667x | 7 | `true` | 0.215 | 0.229 | 0.230 | 0.011 | 0.209 | 0.231 | 5 |
| Clang | 1024 | 6 | 170.667x | 7 | `true` | 0.269 | 0.317 | 0.325 | 0.011 | 0.263 | 0.327 | 5 |

## 8. Formal Verification & `.rfbundle` v1 Overhead

`1` warmup trial discarded + `5` measured trials for `100k` monitor throughput / `10` measured trials for `.rfbundle` create & verify.

| Compiler | Metric | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | Monitor `100,000` events (`ev/s`) | 428876.237 | 449432.003 | 450869.050 | 15914.805 | 415301.363 | 451228.311 | 5 |
| MSVC | `.rfbundle` create (`1,000` ev, `1,415,384 B`, `ms`) | 21.426 | 24.635 | 24.993 | 3.009 | 20.029 | 25.083 | 10 |
| MSVC | `.rfbundle` verify (`recheck=true`, `ms`) | 8.880 | 9.643 | 9.720 | 0.739 | 8.104 | 9.739 | 10 |
| Clang | Monitor `100,000` events (`ev/s`) | 457333.317 | 470774.679 | 472789.532 | 5597.249 | 450430.769 | 473293.245 | 5 |
| Clang | `.rfbundle` create (`1,000` ev, `1,415,384 B`, `ms`) | 21.632 | 26.387 | 26.441 | 2.880 | 20.593 | 26.454 | 10 |
| Clang | `.rfbundle` verify (`recheck=true`, `ms`) | 8.919 | 10.752 | 10.949 | 1.536 | 7.878 | 10.999 | 10 |

## 9. Studio LOD Query CLI Latency (`ms`, cold subprocess)

Each measurement spawns `replayfold.exe` (`2` warmups, `10` trials), reads and verifies the `.rftf` file, and emits bounded JSON.

| Compiler | Trace | Query | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-summary` | 169.285 | 173.714 | 173.997 | 3.669 | 166.398 | 174.067 | 10 |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-blocks` | 169.611 | 173.080 | 173.612 | 3.452 | 166.051 | 173.744 | 10 |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-range` (128 ev) | 168.456 | 170.921 | 170.971 | 1.957 | 166.345 | 170.983 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-summary` | 1918.572 | 1932.057 | 1933.160 | 8.462 | 1901.268 | 1933.436 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-blocks` | 1889.289 | 1923.307 | 1926.792 | 28.673 | 1877.520 | 1927.663 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-range` (128 ev) | 1912.494 | 1933.888 | 1935.139 | 25.988 | 1888.596 | 1935.452 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-summary` | 161.161 | 172.870 | 179.564 | 1.913 | 159.606 | 181.237 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-blocks` | 160.782 | 169.576 | 172.936 | 3.480 | 156.770 | 173.776 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-range` (128 ev) | 164.241 | 174.467 | 174.578 | 6.869 | 159.982 | 174.606 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-summary` | 1821.370 | 1839.869 | 1840.412 | 17.732 | 1805.494 | 1840.548 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-blocks` | 1851.034 | 1884.912 | 1885.269 | 38.606 | 1820.766 | 1885.358 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-range` (128 ev) | 1834.399 | 1885.504 | 1902.615 | 26.333 | 1823.667 | 1906.892 | 10 |

## 10. Limitations & Unverified Platforms

- Measurements ran on Windows 11 (`x64`) without Linux/macOS/ARM64 hardware, `TSan`, or OS-pinned CPU affinity (`SetThreadAffinityMask`).
- Windows `std::chrono::steady_clock` quantized individual sampled `mt_scaling` latencies and `event_at_us` queries to `100 ns` (`0.1 us`) ticks.
- `tight_loop` and `rpc_messaging` are structured synthetic workloads; real-world compression varies with payload entropy (`concurrent_sm` illustrates lower `1.744x` compression when snapshots change across epochs).
- Workbench Canvas render time on the `131,072`-event folded trace (measured via headless Chrome 2× HiDPI CDP on identical `workbench/` bytes at `ddc96bb` / `82edb00`): **`1.0 ms`** Canvas frame (`353.1 ms` bridge query, `768` DOM nodes, `70` primitives).
