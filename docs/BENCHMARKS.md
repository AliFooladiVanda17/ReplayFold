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
| Git SHA / Dirty | `ff17d55` (`dirty=false`) | `ff17d55` (`dirty=false`) |
| OS | `Windows-11-10.0.26300-SP0` | `Windows-11-10.0.26300-SP0` |
| CPU | 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs) | 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs) |
| Python | `3.13.3` | `3.13.3` |
| Timestamp (UTC) | `2026-12-25T19:15:50Z` | `2026-12-25T19:17:58Z` |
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
| MSVC | Native baseline | 0.557 | 0.560 | 0.560 | 0.008 | 0.541 | 0.560 | 15 |
| MSVC | `REPLAYFOLD_DISABLE=1` (separate TU) | 1.085 | 1.108 | 1.114 | 0.022 | 1.066 | 1.115 | 15 |
| MSVC | Runtime-disabled hot-toggle | 1.088 | 1.117 | 1.123 | 0.032 | 1.031 | 1.125 | 15 |
| MSVC | Active C99 `rf_recorder_record_op` (file) | 515.075 | 549.553 | 551.735 | 24.150 | 458.980 | 552.280 | 15 |
| MSVC | Active C++ `Recorder::RecordOp` (`NullSink`) | 503.560 | 534.545 | 548.677 | 24.768 | 478.405 | 552.210 | 15 |
| Clang | Native baseline | 0.164 | 0.175 | 0.177 | 0.000 | 0.164 | 0.178 | 15 |
| Clang | `REPLAYFOLD_DISABLE=1` (separate TU) | 0.204 | 0.206 | 0.207 | 0.000 | 0.204 | 0.207 | 15 |
| Clang | Runtime-disabled hot-toggle | 0.164 | 0.170 | 0.175 | 0.001 | 0.164 | 0.176 | 15 |
| Clang | Active C99 `rf_recorder_record_op` (file) | 393.750 | 416.299 | 417.072 | 18.538 | 345.965 | 417.265 | 15 |
| Clang | Active C++ `Recorder::RecordOp` (`NullSink`) | 406.850 | 431.506 | 441.225 | 20.287 | 379.645 | 443.655 | 15 |

> **Measurement notes:**
> - Post-loop flush confirmed **0 drops**: C99 SDK `300,000` delivered / `0` dropped (MSVC), `300,000` delivered / `0` dropped (Clang); C++ `Recorder` `300,000` / `0` (MSVC), `300,000` / `0` (Clang).
> - `compile_out_disabled_ns` puts the entire affine LCG loop inside a separate TU (`benchmarks/m8_bench_disabled.cpp`), so cross-TU optimization and unrolling differences influence sub-nanosecond deltas against `native_baseline_ns`.

## 4. Multi-Threaded Recording Scaling (`NullSink`, `50,000` events/thread)

`1` warmup trial discarded + `5` measured trials per thread count (`ring_capacity=65536`, `kDropWithMarker`). Sampled per-event latency records `1` in `16` events (`ns/op`). Timed window stops after producer `join()` (before `Stop()`).

| Compiler | Threads | eps p50 | eps p95 | eps p99 | eps IQR | eps min | eps max | trials | worst-p99 ns (p50) | delivered | dropped | gaps |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 1 | 4494341.624 | 4867123.856 | 4879979.971 | 408513.726 | 4330466.564 | 4883194.000 | 5 | 100.000 | 250,000 | 0 | 0 |
| MSVC | 2 | 5091416.381 | 5304420.340 | 5333589.492 | 298567.098 | 4828561.909 | 5340881.780 | 5 | 100.000 | 500,000 | 0 | 0 |
| MSVC | 4 | 5266705.991 | 5508700.818 | 5517007.053 | 220607.456 | 4924228.435 | 5519083.611 | 5 | 100.000 | 1,000,000 | 0 | 0 |
| MSVC | 8 | 5384283.009 | 5579799.164 | 5601301.875 | 182602.739 | 5210735.157 | 5606677.553 | 5 | 200.000 | 2,000,000 | 0 | 0 |
| MSVC | 16 | 5374595.898 | 5537403.975 | 5569208.236 | 150652.958 | 5047503.316 | 5577159.302 | 5 | 200.000 | 4,000,000 | 0 | 0 |
| Clang | 1 | 5611420.363 | 5700644.882 | 5701860.610 | 137405.287 | 4479885.315 | 5702164.542 | 5 | 100.000 | 250,000 | 0 | 0 |
| Clang | 2 | 5944172.333 | 6153881.439 | 6174663.172 | 127065.338 | 5482636.490 | 6179858.605 | 5 | 200.000 | 500,000 | 0 | 0 |
| Clang | 4 | 6577519.354 | 6923863.913 | 6967407.996 | 200639.842 | 6469958.366 | 6978294.016 | 5 | 200.000 | 1,000,000 | 0 | 0 |
| Clang | 8 | 7087435.925 | 7123451.142 | 7128291.875 | 24897.834 | 7013594.099 | 7129502.058 | 5 | 200.000 | 2,000,000 | 0 | 0 |
| Clang | 16 | 7386724.579 | 7718668.574 | 7756837.345 | 224729.853 | 7194154.030 | 7766379.537 | 5 | 200.000 | 4,000,000 | 0 | 0 |

> Across all `4,000,000` events per compiler (`16` threads × `50,000` × `5` measured trials), `0` events were dropped. Aggregate throughput plateaus where the single background consumer drains all SPSC rings sequentially.

## 5. Trace Folding & Merkle Performance (`100k` and `1M` Events)

`0` warmups; `5` trials for `100k` (`320` `EventAt` / `80` `Range128` queries), `3` trials for `1M` (`192` `EventAt` / `48` `Range128` queries), and `10` trials for `Diff`. `est_raw_rftb_bytes` estimates `RFTB` v1 wire size (`64 B` header + `64 B` trailer + `20 B/chunk` + record bodies); `folded_rftf_bytes` is the exact encoded `RFTF` v1 byte length.

| Compiler | Workload | Events | Raw Est (B) | Folded (B) | Ratio | Fold ms p50 (IQR) | Unfold ms p50 (IQR) | EventAt us p50 / p95 / p99 | Range128 us p50 / p95 / p99 | Diff ms p50 (comps / pruned) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | `tight_loop` | 100,000 | 7,007,948 | 7,250 | 966.614x | 273.470 (2.174) | 57.478 (1.763) | 0.500 / 0.800 / 1.081 | 66.600 / 73.215 / 76.483 | 10.901 (38 / 18) |
| MSVC | `tight_loop` | 1,000,000 | 70,078,268 | 67,530 | 1037.735x | 2848.507 (6.475) | 576.266 (6.280) | 0.800 / 1.200 / 1.818 | 67.300 / 77.070 / 83.412 | 10.706 (47 / 24) |
| MSVC | `rpc_messaging` | 100,000 | 7,976,698 | 137,698 | 57.929x | 236.246 (6.391) | 39.444 (0.707) | 0.600 / 1.200 / 1.500 | 46.150 / 54.765 / 63.363 | 9.625 (38 / 18) |
| MSVC | `rpc_messaging` | 1,000,000 | 79,765,768 | 1,414,718 | 56.383x | 2511.575 (7.304) | 394.202 (3.769) | 1.100 / 1.600 / 1.809 | 46.150 / 53.110 / 59.337 | 9.458 (47 / 24) |
| MSVC | `concurrent_sm` | 100,000 | 8,894,068 | 1,154,643 | 7.703x | 754.316 (3.237) | 37.181 (1.232) | 1.100 / 1.900 / 2.181 | 45.050 / 53.830 / 59.616 | 9.137 (38 / 18) |
| MSVC | `concurrent_sm` | 1,000,000 | 89,936,964 | 51,560,874 | 1.744x | 4705.944 (25.787) | 244.262 (1.671) | 1.500 / 2.645 / 4.345 | 16.850 / 59.185 / 73.012 | 9.236 (47 / 24) |
| Clang | `tight_loop` | 100,000 | 7,007,948 | 7,250 | 966.614x | 265.170 (2.006) | 54.442 (1.648) | 0.500 / 0.800 / 1.000 | 64.550 / 73.850 / 104.169 | 10.318 (38 / 18) |
| Clang | `tight_loop` | 1,000,000 | 70,078,268 | 67,530 | 1037.735x | 2714.222 (12.138) | 531.184 (1.633) | 0.700 / 1.000 / 1.618 | 62.850 / 69.565 / 76.889 | 10.143 (47 / 24) |
| Clang | `rpc_messaging` | 100,000 | 7,976,698 | 137,698 | 57.929x | 234.932 (2.552) | 36.031 (0.116) | 0.600 / 1.405 / 1.700 | 41.100 / 49.815 / 54.399 | 8.811 (38 / 18) |
| Clang | `rpc_messaging` | 1,000,000 | 79,765,768 | 1,414,718 | 56.383x | 2478.209 (10.904) | 361.174 (0.445) | 1.200 / 1.600 / 2.000 | 41.400 / 47.050 / 57.324 | 8.801 (47 / 24) |
| Clang | `concurrent_sm` | 100,000 | 8,894,068 | 1,154,643 | 7.703x | 758.541 (4.181) | 33.277 (0.075) | 1.000 / 1.805 / 2.100 | 40.600 / 49.005 / 52.478 | 8.511 (38 / 18) |
| Clang | `concurrent_sm` | 1,000,000 | 89,936,964 | 51,560,874 | 1.744x | 4725.274 (8.468) | 224.091 (7.551) | 1.600 / 2.700 / 4.372 | 10.950 / 53.840 / 61.437 | 8.522 (47 / 24) |

> `concurrent_sm` (`1M`) compresses lower because `epoch = i / 256` varies across blocks, reducing chunk deduplication. Sublinear Merkle `Diff` stays nearly constant from `100k` (`38` comparisons, `18` pruned) to `1M` (`47` comparisons, `24` pruned).

## 6. Causal Reduction (`ReduceCausalTraceIndices`)

`1` warmup trial discarded + `5` measured trials.

| Compiler | Original | Retained | Ratio | Evals | `causal_one_minimal` | p50 ms | p95 ms | p99 ms | IQR ms | min ms | max ms | trials |
| --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 1024 | 6 | 170.667x | 7 | `true` | 0.216 | 0.226 | 0.227 | 0.006 | 0.215 | 0.227 | 5 |
| Clang | 1024 | 6 | 170.667x | 7 | `true` | 0.214 | 0.231 | 0.235 | 0.002 | 0.210 | 0.235 | 5 |

## 7. Formal Verification & `.rfbundle` v1 Overhead

`1` warmup trial discarded + `5` measured trials for `100k` monitor throughput / `10` measured trials for `.rfbundle` create & verify.

| Compiler | Metric | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | Monitor `100k` events (`ev/s`) | 524717.059 | 532177.117 | 532670.853 | 12309.068 | 515770.721 | 532794.288 | 5 |
| MSVC | `.rfbundle` create (`1k` ev, `1,415,384 B`, `ms`) | 20.119 | 21.178 | 21.229 | 0.906 | 19.361 | 21.242 | 10 |
| MSVC | `.rfbundle` verify (`recheck=true`, `ms`) | 7.931 | 8.520 | 8.784 | 0.216 | 7.619 | 8.850 | 10 |
| Clang | Monitor `100k` events (`ev/s`) | 586405.364 | 588472.708 | 588512.647 | 8274.045 | 579221.920 | 588522.632 | 5 |
| Clang | `.rfbundle` create (`1k` ev, `1,415,384 B`, `ms`) | 16.610 | 17.084 | 17.196 | 0.396 | 16.414 | 17.224 | 10 |
| Clang | `.rfbundle` verify (`recheck=true`, `ms`) | 7.439 | 7.638 | 7.703 | 0.070 | 7.388 | 7.720 | 10 |

## 8. Studio LOD Query CLI Latency (`ms`, cold subprocess)

Each measurement spawns `replayfold.exe` (`2` warmups, `10` trials), reads and verifies the `.rftf` file, and emits bounded JSON.

| Compiler | Trace | Query | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-summary` | 161.207 | 163.656 | 163.707 | 2.105 | 159.396 | 163.720 | 10 |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-blocks` | 164.083 | 167.021 | 167.236 | 2.496 | 161.768 | 167.290 | 10 |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-range` (128 ev) | 162.838 | 165.223 | 165.366 | 2.502 | 160.734 | 165.402 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-summary` | 1821.464 | 1846.935 | 1848.914 | 19.396 | 1808.435 | 1849.409 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-blocks` | 1825.512 | 1834.600 | 1834.968 | 20.556 | 1797.513 | 1835.060 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-range` (128 ev) | 1832.745 | 1857.728 | 1858.529 | 15.684 | 1822.817 | 1858.729 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-summary` | 158.017 | 161.388 | 161.560 | 2.937 | 155.638 | 161.602 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-blocks` | 161.264 | 164.777 | 165.668 | 1.662 | 157.452 | 165.891 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-range` (128 ev) | 160.210 | 168.634 | 173.464 | 3.054 | 156.872 | 174.671 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-summary` | 1793.291 | 1803.260 | 1804.020 | 21.300 | 1762.738 | 1804.210 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-blocks` | 1792.420 | 1810.874 | 1812.377 | 20.840 | 1770.671 | 1812.752 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-range` (128 ev) | 1800.547 | 1810.934 | 1812.223 | 21.129 | 1774.511 | 1812.545 | 10 |

## 9. Limitations & Unverified Platforms

- Measurements ran on Windows 11 (`x64`) without Linux/macOS/ARM64 hardware, `TSan`, or OS-pinned CPU affinity (`SetThreadAffinityMask`).
- Windows `std::chrono::steady_clock` quantized individual sampled `mt_scaling` latencies and `event_at_us` queries to `100 ns` (`0.1 us`) ticks.
- `tight_loop` and `rpc_messaging` are structured synthetic workloads; real-world compression varies with payload entropy (`concurrent_sm` illustrates lower `1.744x` compression when snapshots change across epochs).
