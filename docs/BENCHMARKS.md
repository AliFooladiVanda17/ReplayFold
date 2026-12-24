# ReplayFold Milestone 8 Controlled Benchmarks

All measurements in this document are generated verbatim from the checked-in raw JSON artifacts:
- [`docs/benchmarks/m8_raw_msvc.json`](benchmarks/m8_raw_msvc.json)
- [`docs/benchmarks/m8_raw_clang.json`](benchmarks/m8_raw_clang.json)

Zero numbers are interpolated, fabricated, or filtered to hide outliers. Prior strategy benchmarks (`ddmin` / `probdd` / `wprobdd` / 1M JSONL streaming) remain in [`docs/benchmarks/RESULTS.md`](benchmarks/RESULTS.md).

## 1. Environment & Build Metadata

| Field | MSVC Release (`m8-msvc-rel`) | Clang Release (`m8-clang-rel`) |
| --- | --- | --- |
| Compiler | `msvc-1944` | `clang-21.1.8` |
| Build Flags | `/DWIN32 /D_WINDOWS /EHsc /O2 /Ob2 /DNDEBUG -std:c++20 -MD -Z7 /W4 /permissive- /utf-8 /EHsc` | `-O3 -DNDEBUG -std=c++20 -D_DLL -D_MT -Xclang --dependent-lib=msvcrt -fvisibility-inlines-hidden -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wsign-conversion` |
| Git SHA / Dirty | `7b39323` (`dirty=true`) | `7b39323` (`dirty=true`) |
| OS | `Windows-11-10.0.26300-SP0` | `Windows-11-10.0.26300-SP0` |
| CPU | 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs) | 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs) |
| Python | `3.13.3` | `3.13.3` |
| Timestamp (UTC) | `2026-12-24T16:59:14Z` | `2026-12-24T17:01:48Z` |
| Anti-DCE Blackhole | `47` (`volatile` + `_ReadWriteBarrier`) | `47` (`asm volatile` + `volatile`) |

## 2. Reproduction Commands

```powershell
# Build dedicated Release benchmark binaries (REPLAYFOLD_BUILD_BENCHMARKS defaults to OFF)
cmake -S . -B build/m8-msvc-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl -DREPLAYFOLD_BUILD_BENCHMARKS=ON -DREPLAYFOLD_BUILD_TESTS=OFF -DREPLAYFOLD_BUILD_EXAMPLES=OFF
cmake --build build/m8-msvc-rel --target replayfold replayfold_m8_bench
cmake -S . -B build/m8-clang-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DREPLAYFOLD_BUILD_BENCHMARKS=ON -DREPLAYFOLD_BUILD_TESTS=OFF -DREPLAYFOLD_BUILD_EXAMPLES=OFF
cmake --build build/m8-clang-rel --target replayfold replayfold_m8_bench

# Run sequentially to avoid cross-process CPU contention
python benchmarks/run_m8_benchmarks.py m8-msvc-rel docs/benchmarks/m8_raw_msvc.json <path/to/large_131072.rftf>
python benchmarks/run_m8_benchmarks.py m8-clang-rel docs/benchmarks/m8_raw_clang.json <path/to/large_131072.rftf>
```

## 3. Instrumentation Hot-Path Overhead (`ns/op`)

Fast paths: `3` warmups, `15` trials × `1,000,000` iterations. Active paths: `0` warmups, `15` trials × `20,000` iterations (flushed/stopped before reading stats).

| Compiler | Mode | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | Native baseline | 0.529 | 0.578 | 0.583 | 0.019 | 0.511 | 0.584 | 15 |
| MSVC | `REPLAYFOLD_DISABLE=1` (separate TU) | 1.030 | 1.142 | 1.167 | 0.036 | 1.023 | 1.173 | 15 |
| MSVC | Runtime-disabled hot-toggle | 1.032 | 1.051 | 1.059 | 0.007 | 1.023 | 1.061 | 15 |
| MSVC | Active C99 `rf_recorder_record_op` (file) | 571.040 | 618.202 | 629.348 | 43.240 | 524.615 | 632.135 | 15 |
| MSVC | Active C++ `Recorder::RecordOp` (`NullSink`) | 538.255 | 623.000 | 626.632 | 51.395 | 521.905 | 627.540 | 15 |
| Clang | Native baseline | 0.164 | 0.186 | 0.216 | 0.005 | 0.164 | 0.223 | 15 |
| Clang | `REPLAYFOLD_DISABLE=1` (separate TU) | 0.205 | 0.241 | 0.251 | 0.005 | 0.204 | 0.253 | 15 |
| Clang | Runtime-disabled hot-toggle | 0.164 | 0.169 | 0.173 | 0.000 | 0.164 | 0.174 | 15 |
| Clang | Active C99 `rf_recorder_record_op` (file) | 408.145 | 424.790 | 429.878 | 7.735 | 365.045 | 431.150 | 15 |
| Clang | Active C++ `Recorder::RecordOp` (`NullSink`) | 396.170 | 418.104 | 421.929 | 21.660 | 375.965 | 422.885 | 15 |

> **Measurement notes:**
> - Post-loop flush confirmed **0 drops**: C99 SDK `300,000` delivered / `0` dropped (MSVC), `300,000` delivered / `0` dropped (Clang); C++ `Recorder` `300,000` / `0` (MSVC), `300,000` / `0` (Clang).
> - `compile_out_disabled_ns` puts the entire affine LCG loop inside a separate TU (`benchmarks/m8_bench_disabled.cpp`), so cross-TU optimization and unrolling differences influence sub-nanosecond deltas against `native_baseline_ns`.

## 4. Multi-Threaded Recording Scaling (`NullSink`, `50,000` events/thread)

`1` warmup trial discarded + `5` measured trials per thread count (`ring_capacity=65536`, `kDropWithMarker`). Sampled per-event latency records `1` in `16` events (`ns/op`). Timed window stops after producer `join()` (before `Stop()`).

| Compiler | Threads | eps p50 | eps p95 | eps p99 | eps IQR | eps min | eps max | trials | worst-p99 ns (p50) | delivered | dropped | gaps |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 1 | 4275514.131 | 4383758.724 | 4393606.270 | 295487.775 | 3829510.206 | 4396068.157 | 5 | 100.000 | 250,000 | 0 | 0 |
| MSVC | 2 | 4717381.664 | 4899845.744 | 4913589.309 | 372753.536 | 4438014.255 | 4917025.200 | 5 | 100.000 | 500,000 | 0 | 0 |
| MSVC | 4 | 4953020.600 | 5118570.766 | 5147574.292 | 173614.570 | 4696820.253 | 5154825.174 | 5 | 200.000 | 1,000,000 | 0 | 0 |
| MSVC | 8 | 5171379.517 | 5240324.447 | 5253721.498 | 31389.240 | 5130546.762 | 5257070.760 | 5 | 200.000 | 2,000,000 | 0 | 0 |
| MSVC | 16 | 5184144.036 | 5325101.517 | 5347409.047 | 132827.797 | 4918031.779 | 5352985.929 | 5 | 200.000 | 4,000,000 | 0 | 0 |
| Clang | 1 | 6002400.960 | 6060654.688 | 6064968.635 | 214362.506 | 5752945.508 | 6066047.121 | 5 | 100.000 | 250,000 | 0 | 0 |
| Clang | 2 | 6509187.718 | 6624757.078 | 6626545.870 | 193453.028 | 6241457.006 | 6626993.068 | 5 | 100.000 | 500,000 | 0 | 0 |
| Clang | 4 | 7170206.359 | 7325749.868 | 7326170.524 | 230944.980 | 7089006.015 | 7326275.688 | 5 | 100.000 | 1,000,000 | 0 | 0 |
| Clang | 8 | 7383438.578 | 7550524.952 | 7575236.926 | 214065.533 | 7121657.495 | 7581414.919 | 5 | 200.000 | 2,000,000 | 0 | 0 |
| Clang | 16 | 7210773.617 | 7303999.927 | 7309389.150 | 87503.105 | 7181418.797 | 7310736.456 | 5 | 200.000 | 4,000,000 | 0 | 0 |

> Across all `4,000,000` events per compiler (`16` threads × `50,000` × `5` measured trials), `0` events were dropped. Aggregate throughput plateaus where the single background consumer drains all SPSC rings sequentially.

## 5. Trace Folding & Merkle Performance (`100k` and `1M` Events)

`0` warmups; `5` trials for `100k` (`320` `EventAt` / `80` `Range128` queries), `3` trials for `1M` (`192` `EventAt` / `48` `Range128` queries), and `10` trials for `Diff`. `est_raw_rftb_bytes` estimates `RFTB` v1 wire size (`64 B` header + `64 B` trailer + `20 B/chunk` + record bodies); `folded_rftf_bytes` is the exact encoded `RFTF` v1 byte length.

| Compiler | Workload | Events | Raw Est (B) | Folded (B) | Ratio | Fold ms p50 (IQR) | Unfold ms p50 (IQR) | EventAt us p50 / p95 / p99 | Range128 us p50 / p95 / p99 | Diff ms p50 (comps / pruned) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | `tight_loop` | 100,000 | 7,007,948 | 7,250 | 966.614x | 364.626 (29.931) | 78.479 (3.002) | 0.900 / 1.400 / 1.700 | 127.450 / 137.785 / 147.828 | 13.117 (38 / 18) |
| MSVC | `tight_loop` | 1,000,000 | 70,078,268 | 67,530 | 1037.735x | 3878.838 (58.910) | 762.977 (13.834) | 0.800 / 1.145 / 1.609 | 77.200 / 99.815 / 133.360 | 14.232 (47 / 24) |
| MSVC | `rpc_messaging` | 100,000 | 7,976,698 | 137,698 | 57.929x | 324.017 (11.038) | 50.126 (1.521) | 0.600 / 1.300 / 1.600 | 48.400 / 110.565 / 130.021 | 11.541 (38 / 18) |
| MSVC | `rpc_messaging` | 1,000,000 | 79,765,768 | 1,414,718 | 56.383x | 3335.105 (74.498) | 531.222 (38.328) | 1.400 / 2.600 / 2.909 | 59.200 / 130.700 / 193.474 | 15.621 (47 / 24) |
| MSVC | `concurrent_sm` | 100,000 | 8,894,068 | 1,154,643 | 7.703x | 1040.404 (38.808) | 48.412 (2.351) | 1.250 / 2.005 / 2.481 | 56.050 / 68.230 / 72.047 | 11.378 (38 / 18) |
| MSVC | `concurrent_sm` | 1,000,000 | 89,936,964 | 51,560,874 | 1.744x | 6554.859 (5.131) | 326.513 (8.188) | 1.600 / 3.345 / 5.127 | 24.700 / 87.430 / 96.997 | 12.255 (47 / 24) |
| Clang | `tight_loop` | 100,000 | 7,007,948 | 7,250 | 966.614x | 347.317 (13.156) | 74.126 (11.725) | 0.600 / 0.805 / 1.200 | 78.150 / 101.295 / 142.932 | 13.330 (38 / 18) |
| Clang | `tight_loop` | 1,000,000 | 70,078,268 | 67,530 | 1037.735x | 3671.584 (75.063) | 698.212 (10.975) | 0.700 / 1.100 / 1.400 | 78.100 / 82.135 / 86.883 | 13.225 (47 / 24) |
| Clang | `rpc_messaging` | 100,000 | 7,976,698 | 137,698 | 57.929x | 322.320 (10.516) | 50.560 (10.959) | 0.800 / 1.500 / 2.000 | 52.100 / 90.005 / 101.251 | 10.987 (38 / 18) |
| Clang | `rpc_messaging` | 1,000,000 | 79,765,768 | 1,414,718 | 56.383x | 3235.494 (46.675) | 476.110 (6.523) | 1.400 / 2.200 / 2.509 | 84.500 / 97.335 / 100.607 | 10.510 (47 / 24) |
| Clang | `concurrent_sm` | 100,000 | 8,894,068 | 1,154,643 | 7.703x | 983.163 (11.211) | 52.285 (13.556) | 1.200 / 2.300 / 2.800 | 51.000 / 64.080 / 71.153 | 9.963 (38 / 18) |
| Clang | `concurrent_sm` | 1,000,000 | 89,936,964 | 51,560,874 | 1.744x | 6949.025 (295.085) | 318.365 (15.616) | 2.100 / 5.090 / 7.872 | 31.400 / 151.175 / 160.243 | 13.723 (47 / 24) |

> `concurrent_sm` (`1M`) compresses lower because `epoch = i / 256` varies across blocks, reducing chunk deduplication. Sublinear Merkle `Diff` stays nearly constant from `100k` (`38` comparisons, `18` pruned) to `1M` (`47` comparisons, `24` pruned).

## 6. Causal Reduction (`ReduceCausalTraceIndices`)

`1` warmup trial discarded + `5` measured trials.

| Compiler | Original | Retained | Ratio | Evals | `causal_one_minimal` | p50 ms | p95 ms | p99 ms | IQR ms | min ms | max ms | trials |
| --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 1024 | 6 | 170.667x | 7 | `true` | 0.237 | 0.287 | 0.292 | 0.033 | 0.221 | 0.293 | 5 |
| Clang | 1024 | 6 | 170.667x | 7 | `true` | 0.265 | 0.317 | 0.327 | 0.002 | 0.260 | 0.329 | 5 |

## 7. Formal Verification & `.rfbundle` v1 Overhead

`1` warmup trial discarded + `5` measured trials for `100k` monitor throughput / `10` measured trials for `.rfbundle` create & verify.

| Compiler | Metric | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | Monitor `100k` events (`ev/s`) | 431066.999 | 435122.062 | 435835.968 | 16512.649 | 412364.332 | 436014.444 | 5 |
| MSVC | `.rfbundle` create (`1k` ev, `1,415,384 B`, `ms`) | 23.485 | 26.351 | 26.738 | 1.539 | 20.904 | 26.835 | 10 |
| MSVC | `.rfbundle` verify (`recheck=true`, `ms`) | 9.262 | 9.967 | 10.189 | 0.525 | 8.037 | 10.244 | 10 |
| Clang | Monitor `100k` events (`ev/s`) | 435260.828 | 443895.967 | 444564.349 | 25564.296 | 404718.041 | 444731.444 | 5 |
| Clang | `.rfbundle` create (`1k` ev, `1,415,384 B`, `ms`) | 25.713 | 31.297 | 32.049 | 5.891 | 21.258 | 32.237 | 10 |
| Clang | `.rfbundle` verify (`recheck=true`, `ms`) | 9.266 | 16.506 | 17.414 | 1.717 | 8.541 | 17.641 | 10 |

## 8. Studio LOD Query CLI Latency (`ms`, cold subprocess)

Each measurement spawns `replayfold.exe` (`2` warmups, `10` trials), reads and verifies the `.rftf` file, and emits bounded JSON.

| Compiler | Trace | Query | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-summary` | 164.573 | 167.797 | 168.862 | 2.117 | 162.120 | 169.129 | 10 |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-blocks` | 163.587 | 167.615 | 168.289 | 1.809 | 162.182 | 168.458 | 10 |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-range` (128 ev) | 167.280 | 169.318 | 169.600 | 3.127 | 161.888 | 169.670 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-summary` | 1877.082 | 1887.675 | 1889.530 | 10.910 | 1867.395 | 1889.994 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-blocks` | 1900.171 | 1915.874 | 1916.204 | 12.560 | 1887.439 | 1916.287 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-range` (128 ev) | 1877.153 | 1895.650 | 1900.440 | 12.919 | 1859.662 | 1901.637 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-summary` | 160.443 | 164.001 | 164.397 | 2.114 | 158.610 | 164.496 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-blocks` | 160.721 | 162.063 | 162.313 | 1.613 | 156.634 | 162.375 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-range` (128 ev) | 162.221 | 163.042 | 163.152 | 2.026 | 159.466 | 163.180 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-summary` | 1867.078 | 1881.526 | 1887.656 | 11.242 | 1849.738 | 1889.188 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-blocks` | 1858.326 | 1868.510 | 1870.706 | 10.477 | 1839.342 | 1871.255 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-range` (128 ev) | 1870.350 | 1894.305 | 1901.391 | 20.667 | 1844.091 | 1903.162 | 10 |

## 9. Limitations & Unverified Platforms

- Measurements ran on Windows 11 (`x64`) without Linux/macOS/ARM64 hardware, `TSan`, or OS-pinned CPU affinity (`SetThreadAffinityMask`).
- Windows `std::chrono::steady_clock` quantized individual sampled `mt_scaling` latencies and `event_at_us` queries to `100 ns` (`0.1 us`) ticks.
- `tight_loop` and `rpc_messaging` are structured synthetic workloads; real-world compression varies with payload entropy (`concurrent_sm` illustrates lower `1.744x` compression when snapshots change across epochs).
