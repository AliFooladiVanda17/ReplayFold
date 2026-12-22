# ReplayFold Project Status

Last updated: 2026-12-22 (Milestone: Portable Causal Trace Format `RFTB` v1 & Lock-Free Recording Core)

## Current State

- Branch: `main` (pushed to `origin` at `4fa297b`; Phase 2 and Causal Core commits local pending user push)
- Causal Core additions (`f4d3030`..`1663c14`):
  - Specifications & public APIs: `docs/CAUSAL_TRACE.md`, `docs/ADR/0003-binary-causal-trace-and-clocks.md`, `include/replayfold/causal_clock.hpp`, `include/replayfold/cpg_format.hpp`, `include/replayfold/recorder.hpp`
  - Clocks & cuts (`src/causal_clock.cpp`): sparse sorted `VectorClock`, flat-arena iterative `IntervalTreeClock` (Almeida-Shoker-Baquero 2008: `Seed`, `Peek`, `Fork`, `Join` with `kOverlappingIds`, Fig. 4 `Fill`, lexicographic `GrowCost`, canonical `Norm`, overflow-free `LessOrEqual`, iterative canonical ULEB128 codec), tri-state `IsConsistentCut` (no `join(C)` shortcut, explicit `kConsistentWithGap`)
  - Wire format & CRC32C (`src/crc32c.hpp/.cpp`, `src/cpg_format.cpp`): pure ISO C++20 `constexpr` slice-by-8 Castagnoli CRC32C (`"" -> 0x00000000`, `"123456789" -> 0xE3069283`), zero-UB little-endian `RFTB` v1 codec/streaming reader-writer (64-byte header, mandatory vs. optional feature flags, unknown `kOptional` chunk CRC-verified stream skip, `kChunkIndex`, mandatory 64-byte `kEofTrailer` distinguishing `kEofComplete` vs. `kEofTruncatedCleanBoundary` vs. `kEofTruncatedMidRecord`, incremental chunk reads, iterative Kahn `ValidateCpgDag` checking causal + intra-actor clock monotonicity, `CheckConsistentCut`)
  - Recording core & CLI (`src/recorder.cpp`, `src/main.cpp`, `CMakeLists.txt`): per-thread cache-line-padded (`alignas(64)`) lock-free/wait-free SPSC ring buffers (512-byte inline slots, zero hot-path heap allocs or global mutex), `BackpressurePolicy::{kBlock, kDropWithMarker, kFlushAsync}`, `OversizePolicy::{kDropWithMarker, kTruncateWithFlag}`, Boehm C++20 UB-free atomic seqlock gap mailbox with `snap_head` gate and `emitted_up_to_seq` trimming/reset, `std::shared_ptr` ring/wake lifetime keyed by monotonic `recorder_id_`, `Threads::Threads` `PUBLIC` link, and read-only `verify-cpg` / `inspect-cpg` CLI commands (JSONL v1 100% preserved)
  - Verification & CI (`tests/test_causal_clock.cpp`, `tests/test_cpg_format.cpp`, `tests/test_recorder.cpp`, `tests/test_cpg_oracle.py`, `CMakePresets.json`, `.github/workflows/ci.yml`): 3 new C++20 suites (27k fuzz + every-byte crash truncation + multi-threaded conservation/idle-flush/final-drop/`kBlock`+`Stop()`/failing-sink/ABA/audit regressions), independent pure-Python `RFTB` v1 `struct.pack('<...')` + CRC32C oracle, and `linux-clang-tsan` CI job
- Phase 2 additions (`f208da0`..`4ca7fb3`):
  - Deterministic `probdd` (Wang et al., ESEC/FSE 2021) and `wprobdd` (Zhou et al., ICSE 2025) in `src/reduce.hpp`, `src/main.cpp` (serialized JSONL byte weights), `schemas/verification.v1.schema.json`, `tests/test_reduce.cpp`, and `tests/test_cli.py`
  - Literature survey: `docs/RESEARCH.md` (30/30 relative links verified; verified citations only)
  - Real animated demo GIF: `tools/record_demo.py` + `docs/assets/replayfold-demo.gif` (`680,310` bytes, `960x768`, `13` frames, `20s` infinite loop, decoded & verified animating in live Chrome), embedded in `README.md`
  - Head-to-head 7-variant Release benchmarks (`docs/benchmarks/RESULTS.md` verified byte-for-byte against `raw/results.json`, `34,100` chars): `wprobdd` `7.66x` / `probdd` `6.52x` faster than `ddmin` on dense coupled `dispatch_interdep_512`; fixed `p_init=0.1` trails `ddmin`/`hierarchical`/`dependency` on sparse `N=2048`
- Latest implementation commit: `1663c14` (`ci(tsan): add Linux Clang TSan preset and CI job`)
- Build status (verified after all audit fixes): **Green (`0` compile warnings across `include/`, `src/`, and `tests/`)** on:
  - Windows MSVC `19.44.35229` Debug (`win-msvc-debug`) and Release (`win-msvc-release`)
  - Windows Clang `21.1.8` Debug (`win-clang-debug`) and Release (`win-clang-release`)
  - Windows Clang `21.1.8` ASan (`win-clang-asan-rel`) and UBSan (`win-clang-ubsan-mt`; 5 benign `LNK4217` linker warnings inside `clang_rt.ubsan_standalone-x86_64.lib` only)
- Test & static-check status (exact observed runs on Causal Core milestone):
  - `win-msvc-debug` CTest: **`10/10`** (`29.26s`, `0` warnings)
  - `win-msvc-release` CTest: **`10/10`** (`17.36s`, `0` warnings)
  - `win-clang-debug` CTest: **`10/10`** (`25.08s`, `0` warnings)
  - `win-clang-release` CTest: **`10/10`** (`18.17s`, `0` warnings)
  - `win-clang-asan-rel` CTest (`ASAN_OPTIONS=halt_on_error=1`): **`10/10`** (`19.47s`, `0` memory errors)
  - `win-clang-ubsan-mt` CTest (`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`): **`10/10`** (`58.62s`, `0` UB errors)
  - Python suite (`REPLAYFOLD_BIN=D:\ReplayFold\build\win-msvc-release\replayfold.exe`, `python -m unittest discover -s tests -p "test_*.py" -v`): **`54/54`** passed (`21.498s`: `30` blind JSONL oracle + `11` E2E CLI + `3` independent `RFTB` v1 binary oracle + `6` `test_report.py` + `4` `test_ai_adapter.py`)
  - `clang-format --dry-run --Werror` across all `.hpp`/`.cpp` under `include/replayfold/`, `src/`, `tests/`: exit **`0`**
  - Focused `clang-tidy` (`--checks=-*,clang-analyzer-*,bugprone-*,cert-*` on `src/crc32c.cpp`, `src/causal_clock.cpp`, `src/cpg_format.cpp`, `src/recorder.cpp`): exit **`0`**, `0` real `clang-analyzer-*` memory/null/UB/security defects (intentional `alignas(64)` padding, style-rule parameter warnings disabled in `.clang-tidy`, checked-optional accesses, and 2 harmless dead stores noted)
  - Independent audits completed & remediated: `code-reviewer` (`0` critical, `2` high, `5` medium) and `verification-engineer` invariants audit (`2` high, `3` moderate). Fixed: `WaitForProducerIdle()` missing `seq_cst` Dekker fence, POSIX `::close(fd)` `EINTR` retry, `AllocateIdBlock` overflow-safe CAS + `id_block_size` cap, sticky `local_gap_reason` reset after `Flush()`, `OpenFile` validation before file creation/truncation, Windows `FILE_FLAG_OPEN_REPARSE_POINT` symlink rejection without TOCTOU, gap-record minimum config limits (`80/84/104` bytes) + `flush_interval_ms <= 60000`, `HasPendingWork()` odd `gap_ver`, incremental chunk payload reads in `ReadNextRawChunk`, overflow-safe `kChunkIndex` entry check, `Finalize` cleanup on failed index write, `ValidateCpgDag` intra-actor clock monotonicity, `CheckConsistentCut` `event_id`/`actor_id`/`seq_in_actor >= 1`/gap checks, `IsConsistentCut` `max_seq == 0` guard, `verify-cpg --check-dag` payload clearing, `noexcept` removal on allocating ITC methods, `CpgGapMetadata::operator==`, symmetric `EncodeCpgEventRecord` body-only contract, and `45` Clang `-Wmissing-designated-field-initializers` test warnings.
  - Prior release-gate checks retained unchanged: viewer offline audit (`30/30` live headless Chrome CDP, WCAG 2.2 AA contrast min **`4.99:1`**, `3` PNGs + `replayfold-demo.gif`), `tools/report.py --check-drift` (`348,539` bytes, LF-only), `benchmarks/analyze_benchmarks.py --verify` (`34,100` chars), and local RC archive (`dist/replayfold-0.1.0-rc-windows-x64.zip`, built at `a98ff3b`, pre-Phase-2/Causal).

## Verified Commit Log (Local)

- `1d6afec` — `chore(repo): establish build conventions and project tracking`
- `e3735fd` — `docs(design): define replay invariants, trace format, and schemas`
- `1758deb` — `test(spec): add independent oracle and subsequence tests`
- `50b8cc7` — `chore(build): add CMake targets, presets, and public C++20 headers`
- `8633532` — `feat(trace): validate versioned JSONL events and strict RFC 8259 JSON`
- `2491a45` — `feat(replay): reproduce Case A retries across checkpoint restarts`
- `c408eda` — `feat(reduce): preserve first failure with ddmin and 1-minimal checks`
- `e7289df` — `feat(cli): add replay, reduce, compare, export-test, and HTML report`
- `9be92d2` — `docs(status): record verified Milestone 1 vertical slice`
- `fe286de` — `feat(dispatch): reproduce stale releases across two reservations`
- `29e5ddd` — `feat(faults): schedule deterministic outages, delays, and queue limits`
- `a12b792` — `feat(replay): add time travel and verified prefix checkpoint cache`
- `2a51b63` — `feat(reduce): add hierarchical and dependency-guided strategies`
- `f95a951` — `feat(cli): wire dispatch, profiles, dependency hints, and cache flag`
- `f8ef670` — `docs(status): record verified Milestones 2 and 3`
- `3d3185e` — `feat(viewer): build offline accessible comparison and reducer viewer`
- `a801ef6` — `feat(examples): add golden and 512-event synthetic trace fixtures`
- `61f12a9` — `perf(benchmarks): publish release-mode reduction and replay results`
- `fe7b605` — `feat(ai): add disabled-by-default explanation adapter with local mock`
- `0064885` — `ci(build): add pinned multi-OS workflow and Linux Containerfile`
- `a2a4a8d` — `docs(guide): add README, technical guides, and governance files`
- `d24519a` — `docs(status): finalize 0.1.0-rc release candidate status`
- `4ed6f01` — `style(cpp): apply clang-format and fix clang-tidy enum config`
- `a085a04` — `feat(stream): add bounded-memory 1M-event streaming mode`
- `7f89c71` — `perf(cache): hash-index checkpoint cache and vectorize release lookup`
- `c41fe11` — `test(quality): add fuzz smoke, libFuzzer harness, and report.py tests`
- `333b582` — `fix(viewer): align redeliver outcome labels and overflow notices`
- `a70c3c7` — `perf(benchmarks): record 1M streaming and optimized cache results`
- `0883540` — `ci(checks): run clang-format, all Python suites, and Linux drift check`
- `a98ff3b` — `docs(release): add screenshots, 1M stream metrics, and sanitizer status`
- `7b8d32c` — `docs(status): finalize publish-ready 0.1.0-rc state`
- `4fa297b` — `chore(license): adopt MIT license and ignore prompt markdown`
- `f208da0` — `feat(reduce): add deterministic ProbDD and WProbDD strategies`
- `ef67208` — `perf(benchmarks): measure ProbDD and WProbDD against all strategies`
- `049ed6c` — `feat(demo): add live-Chrome GIF89a recorder and animated demo`
- `4ca7fb3` — `docs(research): add verified survey and embed demo GIF in README`
- `f4d3030` — `docs(causal): define RFTB v1 wire format, clocks, and recorder API`
- `f60d9c2` — `feat(clocks): implement vector clocks, ITC, and consistent cut checks`
- `e4b4382` — `feat(cpg): add CRC32C and RFTB v1 binary causal trace codec`
- `2a09fb0` — `feat(recorder): add SPSC recording core and CPG CLI commands`
- `557ddaa` — `test(causal): add clock, RFTB wire, recorder, and Python oracle suites`
- `1663c14` — `ci(tsan): add Linux Clang TSan preset and CI job`

## Milestone Checklist

- [x] **M0. Repo, contracts & build**
- [x] **M1. Case A vertical slice** (`code-reviewer` gate closed: 11/11)
- [x] **M2. Case B, cross-component checks & fault scheduling** (`code-reviewer` gate closed)
- [x] **M3. Advanced reducers & checkpoint reuse** (`PrefixCheckpointCache` v2 + sorted-vector `future_release_ids_`)
- [x] **M4. Accessible offline trace viewer** (`30/30` live Chrome CDP, WCAG 2.2 AA contrast min `4.99:1`, `3` real PNGs in `docs/assets/`)
- [x] **M5. Benchmarks, 1M streaming, fuzz/sanitizers, AI adapter, CI, docs & packaging** (final `code-reviewer` gate closed: 0 critical, 0 high, 2 medium + 5 low addressed)
- [x] **Phase 2. ProbDD/WProbDD, `docs/RESEARCH.md`, and live-Chrome demo GIF**
- [x] **Causal Core. Portable `RFTB` v1 binary format, Vector/ITC clocks & lock-free SPSC recorder** (`code-reviewer` + `verification-engineer` audits closed; `10/10` CTest across MSVC/Clang/ASan/UBSan + `54/54` Python)

## Agent Invocations (All 8 Registered Roles Exercised)

| Agent | Contributions |
| --- | --- |
| `cpp-architect` | Initial contract, state-machine, trace format, reducer & counterexample review |
| `verification-engineer` | Independent blind oracle, M1–M3 C++20 suites, `test_fuzz_smoke.cpp`, `fuzz_trace.cpp`, `test_report.py`, expanded `test_ai_adapter.py` |
| `algorithm-engineer` | Generic header-only `src/reduce.hpp` (`single_delete`, `ddmin`, `hierarchical`, `dependency`) |
| `cpp-engineer` | C++20 core, strict JSONL parser, Case A/B models, fault scheduler, time travel, `PrefixCheckpointCache` v2, 1M `--stream` mode, CLI, review fixes |
| `frontend-engineer` | Offline viewer (`web/`, `tools/view.html`, `tools/report.py`, `docs/index.html`), live Chrome CDP audits, WCAG 2.2 AA contrast check, `docs/assets/*.png` |
| `performance-engineer` | Release benchmarks including 1M `--stream` & cache v2 comparisons (`benchmarks/`, `docs/benchmarks/`) |
| `technical-writer` | `README.md`, `ARCHITECTURE.md`, `ALGORITHMS.md`, `TESTING.md`, `LIMITATIONS.md`, `DEMO_SCRIPT.md`, `AI_USAGE.md` |
| `code-reviewer` | 4 independent read-only gates (M1, M2/M3, M4/M5, and streaming/cache/fuzz final review) |

## Remaining External / Owner Items Before Public Release

- **Owner decisions required:** designate a public security contact (`SECURITY.md`), push `main` to `origin` when ready, and create a release tag if desired. (MIT `LICENSE` added.)
- **Unverified environments (unavailable locally):** **ThreadSanitizer (`linux-clang-tsan` — not shipped with Windows LLVM 21; CI-configured only)**, Linux GCC/Clang builds, Linux ASan+UBSan, `Makefile`, Docker `Containerfile` (unpinned `debian:bookworm-slim` base tag), remote GitHub Actions execution, `win-vs-msvc` preset, and optional standalone `libFuzzer` compilation. Note also that Clang/LLVM TSan does not fully model standalone `std::atomic_thread_fence` edges used in the Boehm seqlock and Dekker shutdown handshake; verify on Linux CI and ARM64 hardware before claiming weak-memory-model runtime validation.
- **Optional manual items:** NVDA/VoiceOver screen-reader narration, demo video recording (`docs/DEMO_SCRIPT.md`), and keeping `--checkpoint-cache` opt-in unless future hash-free delta snapshots make it beat `ddmin` at `N <= 2048`.
