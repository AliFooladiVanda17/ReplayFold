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
| Git SHA / Dirty | `0e9cb55` (`dirty=false`) | `0e9cb55` (`dirty=false`) |
| OS | `Windows-11-10.0.26300-SP0` | `Windows-11-10.0.26300-SP0` |
| CPU | 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs) | 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs) |
| Python | `3.13.3` | `3.13.3` |
| Timestamp (UTC) | `2026-12-25T19:00:57Z` | `2026-12-25T19:03:10Z` |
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
| MSVC | Native baseline | 0.514 | 0.576 | 0.580 | 0.015 | 0.511 | 0.581 | 15 |
| MSVC | `REPLAYFOLD_DISABLE=1` (separate TU) | 1.025 | 1.101 | 1.106 | 0.013 | 1.023 | 1.107 | 15 |
| MSVC | Runtime-disabled hot-toggle | 1.028 | 1.089 | 1.101 | 0.035 | 1.023 | 1.103 | 15 |
| MSVC | Active C99 `rf_recorder_record_op` (file) | 551.025 | 583.328 | 594.134 | 22.707 | 532.025 | 596.835 | 15 |
| MSVC | Active C++ `Recorder::RecordOp` (`NullSink`) | 551.460 | 577.543 | 579.341 | 22.987 | 535.225 | 579.790 | 15 |
| Clang | Native baseline | 0.164 | 0.167 | 0.168 | 0.000 | 0.164 | 0.168 | 15 |
| Clang | `REPLAYFOLD_DISABLE=1` (separate TU) | 0.204 | 0.220 | 0.236 | 0.003 | 0.204 | 0.239 | 15 |
| Clang | Runtime-disabled hot-toggle | 0.164 | 0.165 | 0.167 | 0.000 | 0.164 | 0.167 | 15 |
| Clang | Active C99 `rf_recorder_record_op` (file) | 394.030 | 419.982 | 425.828 | 21.360 | 368.605 | 427.290 | 15 |
| Clang | Active C++ `Recorder::RecordOp` (`NullSink`) | 390.210 | 410.178 | 410.240 | 17.030 | 374.775 | 410.255 | 15 |

> **Measurement notes:**
> - Post-loop flush confirmed **0 drops**: C99 SDK `300,000` delivered / `0` dropped (MSVC), `300,000` delivered / `0` dropped (Clang); C++ `Recorder` `300,000` / `0` (MSVC), `300,000` / `0` (Clang).
> - `compile_out_disabled_ns` puts the entire affine LCG loop inside a separate TU (`benchmarks/m8_bench_disabled.cpp`), so cross-TU optimization and unrolling differences influence sub-nanosecond deltas against `native_baseline_ns`.

## 4. Multi-Threaded Recording Scaling (`NullSink`, `50,000` events/thread)

`1` warmup trial discarded + `5` measured trials per thread count (`ring_capacity=65536`, `kDropWithMarker`). Sampled per-event latency records `1` in `16` events (`ns/op`). Timed window stops after producer `join()` (before `Stop()`).

| Compiler | Threads | eps p50 | eps p95 | eps p99 | eps IQR | eps min | eps max | trials | worst-p99 ns (p50) | delivered | dropped | gaps |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 1 | 4171637.868 | 4244643.678 | 4258959.341 | 48061.242 | 3737814.724 | 4262538.256 | 5 | 100.000 | 250,000 | 0 | 0 |
| MSVC | 2 | 4623614.649 | 4653551.316 | 4657030.662 | 36423.212 | 4364334.657 | 4657900.498 | 5 | 200.000 | 500,000 | 0 | 0 |
| MSVC | 4 | 5231520.960 | 5536431.988 | 5559410.757 | 356772.453 | 4874018.799 | 5565155.449 | 5 | 100.000 | 1,000,000 | 0 | 0 |
| MSVC | 8 | 5700791.127 | 5744389.475 | 5748264.164 | 249606.777 | 5361980.608 | 5749232.837 | 5 | 100.000 | 2,000,000 | 0 | 0 |
| MSVC | 16 | 5541862.537 | 5673226.038 | 5675294.662 | 192580.505 | 5434996.759 | 5675811.818 | 5 | 200.000 | 4,000,000 | 0 | 0 |
| Clang | 1 | 5981218.972 | 6064276.650 | 6075367.790 | 52469.096 | 5927893.108 | 6078140.575 | 5 | 100.000 | 250,000 | 0 | 0 |
| Clang | 2 | 6782695.986 | 6881608.934 | 6892155.677 | 64622.936 | 6736274.840 | 6894792.363 | 5 | 100.000 | 500,000 | 0 | 0 |
| Clang | 4 | 7239399.709 | 7282800.495 | 7291333.892 | 91608.606 | 7092676.457 | 7293467.241 | 5 | 100.000 | 1,000,000 | 0 | 0 |
| Clang | 8 | 7512611.797 | 7606824.556 | 7606970.362 | 146971.524 | 7404582.696 | 7607006.814 | 5 | 200.000 | 2,000,000 | 0 | 0 |
| Clang | 16 | 7511652.451 | 7623183.433 | 7635652.844 | 127322.195 | 7400459.198 | 7638770.196 | 5 | 200.000 | 4,000,000 | 0 | 0 |

> Across all `4,000,000` events per compiler (`16` threads × `50,000` × `5` measured trials), `0` events were dropped. Aggregate throughput plateaus where the single background consumer drains all SPSC rings sequentially.

## 5. Trace Folding & Merkle Performance (`100k` and `1M` Events)

`0` warmups; `5` trials for `100k` (`320` `EventAt` / `80` `Range128` queries), `3` trials for `1M` (`192` `EventAt` / `48` `Range128` queries), and `10` trials for `Diff`. `est_raw_rftb_bytes` estimates `RFTB` v1 wire size (`64 B` header + `64 B` trailer + `20 B/chunk` + record bodies); `folded_rftf_bytes` is the exact encoded `RFTF` v1 byte length.

| Compiler | Workload | Events | Raw Est (B) | Folded (B) | Ratio | Fold ms p50 (IQR) | Unfold ms p50 (IQR) | EventAt us p50 / p95 / p99 | Range128 us p50 / p95 / p99 | Diff ms p50 (comps / pruned) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | `tight_loop` | 100,000 | 7,007,948 | 7,250 | 966.614x | 275.748 (3.190) | 56.668 (0.261) | 0.500 / 0.705 / 1.181 | 66.600 / 72.970 / 74.742 | 10.825 (38 / 18) |
| MSVC | `tight_loop` | 1,000,000 | 70,078,268 | 67,530 | 1037.735x | 2832.022 (8.652) | 566.494 (3.058) | 0.700 / 1.200 / 2.207 | 67.900 / 76.680 / 79.606 | 10.637 (47 / 24) |
| MSVC | `rpc_messaging` | 100,000 | 7,976,698 | 137,698 | 57.929x | 236.299 (0.631) | 39.469 (0.615) | 0.600 / 1.300 / 1.781 | 45.750 / 54.070 / 58.873 | 9.430 (38 / 18) |
| MSVC | `rpc_messaging` | 1,000,000 | 79,765,768 | 1,414,718 | 56.383x | 2505.760 (5.279) | 392.755 (1.867) | 1.100 / 1.645 / 1.800 | 45.900 / 52.815 / 65.720 | 9.565 (47 / 24) |
| MSVC | `concurrent_sm` | 100,000 | 8,894,068 | 1,154,643 | 7.703x | 755.630 (10.956) | 36.510 (0.678) | 1.000 / 2.000 / 2.500 | 45.900 / 58.905 / 108.403 | 9.070 (38 / 18) |
| MSVC | `concurrent_sm` | 1,000,000 | 89,936,964 | 51,560,874 | 1.744x | 4739.480 (12.817) | 243.644 (3.785) | 1.500 / 2.600 / 4.217 | 13.350 / 60.275 / 64.844 | 9.203 (47 / 24) |
| Clang | `tight_loop` | 100,000 | 7,007,948 | 7,250 | 966.614x | 263.892 (0.597) | 53.921 (0.733) | 0.500 / 0.700 / 1.000 | 62.600 / 70.710 / 77.774 | 10.301 (38 / 18) |
| Clang | `tight_loop` | 1,000,000 | 70,078,268 | 67,530 | 1037.735x | 2714.311 (6.670) | 536.226 (2.297) | 0.700 / 1.045 / 1.609 | 63.150 / 69.835 / 79.464 | 10.136 (47 / 24) |
| Clang | `rpc_messaging` | 100,000 | 7,976,698 | 137,698 | 57.929x | 235.109 (0.293) | 36.334 (0.221) | 0.600 / 1.205 / 1.600 | 41.900 / 51.700 / 59.655 | 8.991 (38 / 18) |
| Clang | `rpc_messaging` | 1,000,000 | 79,765,768 | 1,414,718 | 56.383x | 2478.178 (5.762) | 357.687 (1.885) | 1.200 / 1.600 / 1.900 | 41.200 / 48.690 / 52.431 | 8.990 (47 / 24) |
| Clang | `concurrent_sm` | 100,000 | 8,894,068 | 1,154,643 | 7.703x | 771.173 (7.547) | 33.795 (0.445) | 1.000 / 1.800 / 2.081 | 40.450 / 43.100 / 51.484 | 8.604 (38 / 18) |
| Clang | `concurrent_sm` | 1,000,000 | 89,936,964 | 51,560,874 | 1.744x | 4750.513 (13.630) | 220.219 (5.143) | 1.600 / 2.700 / 4.890 | 12.300 / 54.835 / 60.220 | 9.198 (47 / 24) |

> `concurrent_sm` (`1M`) compresses lower because `epoch = i / 256` varies across blocks, reducing chunk deduplication. Sublinear Merkle `Diff` stays nearly constant from `100k` (`38` comparisons, `18` pruned) to `1M` (`47` comparisons, `24` pruned).

## 6. Causal Reduction (`ReduceCausalTraceIndices`)

`1` warmup trial discarded + `5` measured trials.

| Compiler | Original | Retained | Ratio | Evals | `causal_one_minimal` | p50 ms | p95 ms | p99 ms | IQR ms | min ms | max ms | trials |
| --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | 1024 | 6 | 170.667x | 7 | `true` | 0.236 | 0.269 | 0.273 | 0.023 | 0.213 | 0.274 | 5 |
| Clang | 1024 | 6 | 170.667x | 7 | `true` | 0.225 | 0.243 | 0.244 | 0.019 | 0.216 | 0.244 | 5 |

## 7. Formal Verification & `.rfbundle` v1 Overhead

`1` warmup trial discarded + `5` measured trials for `100k` monitor throughput / `10` measured trials for `.rfbundle` create & verify.

| Compiler | Metric | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | Monitor `100k` events (`ev/s`) | 526502.837 | 528902.627 | 528972.952 | 5169.183 | 521570.867 | 528990.533 | 5 |
| MSVC | `.rfbundle` create (`1k` ev, `1,415,384 B`, `ms`) | 19.599 | 19.919 | 19.964 | 0.178 | 19.282 | 19.976 | 10 |
| MSVC | `.rfbundle` verify (`recheck=true`, `ms`) | 7.785 | 7.927 | 7.929 | 0.115 | 7.656 | 7.930 | 10 |
| Clang | Monitor `100k` events (`ev/s`) | 550168.792 | 568536.078 | 570561.863 | 11265.124 | 545289.868 | 571068.309 | 5 |
| Clang | `.rfbundle` create (`1k` ev, `1,415,384 B`, `ms`) | 17.949 | 18.569 | 18.647 | 0.783 | 16.702 | 18.667 | 10 |
| Clang | `.rfbundle` verify (`recheck=true`, `ms`) | 7.639 | 7.953 | 7.987 | 0.169 | 7.442 | 7.995 | 10 |

## 8. Studio LOD Query CLI Latency (`ms`, cold subprocess)

Each measurement spawns `replayfold.exe` (`2` warmups, `10` trials), reads and verifies the `.rftf` file, and emits bounded JSON.

| Compiler | Trace | Query | p50 | p95 | p99 | IQR | min | max | trials |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-summary` | 161.583 | 165.704 | 166.720 | 1.718 | 160.300 | 166.974 | 10 |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-blocks` | 165.369 | 167.852 | 168.944 | 1.871 | 160.593 | 169.217 | 10 |
| MSVC | `131,072` ev (`large_131072.rftf`) | `studio-range` (128 ev) | 165.536 | 171.004 | 171.382 | 4.268 | 161.827 | 171.477 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-summary` | 1838.963 | 1868.500 | 1872.547 | 22.236 | 1816.845 | 1873.559 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-blocks` | 1830.072 | 1864.161 | 1868.627 | 26.829 | 1802.256 | 1869.744 | 10 |
| MSVC | `1,000,000` ev (`51,560,874 B`) | `studio-range` (128 ev) | 1830.691 | 1862.655 | 1867.033 | 25.880 | 1816.884 | 1868.127 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-summary` | 159.301 | 166.338 | 167.917 | 4.316 | 155.265 | 168.312 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-blocks` | 158.633 | 163.795 | 164.409 | 1.118 | 155.236 | 164.562 | 10 |
| Clang | `131,072` ev (`large_131072.rftf`) | `studio-range` (128 ev) | 163.861 | 170.330 | 172.092 | 3.989 | 157.297 | 172.533 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-summary` | 1842.738 | 1876.942 | 1880.185 | 45.683 | 1805.912 | 1880.995 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-blocks` | 1816.271 | 1859.376 | 1874.504 | 18.482 | 1799.965 | 1878.286 | 10 |
| Clang | `1,000,000` ev (`51,560,874 B`) | `studio-range` (128 ev) | 1887.680 | 1931.003 | 1947.223 | 43.055 | 1828.776 | 1951.277 | 10 |

## 9. Limitations & Unverified Platforms

- Measurements ran on Windows 11 (`x64`) without Linux/macOS/ARM64 hardware, `TSan`, or OS-pinned CPU affinity (`SetThreadAffinityMask`).
- Windows `std::chrono::steady_clock` quantized individual sampled `mt_scaling` latencies and `event_at_us` queries to `100 ns` (`0.1 us`) ticks.
- `tight_loop` and `rpc_messaging` are structured synthetic workloads; real-world compression varies with payload entropy (`concurrent_sm` illustrates lower `1.744x` compression when snapshots change across epochs).
