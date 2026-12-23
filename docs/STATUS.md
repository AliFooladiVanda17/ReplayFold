# ReplayFold Project Status

Last updated: 2026-12-23 (Milestone: Equivalence-Preserving Trace Folding `RFTF` v1, RFC 6962 Merkle Commitments & Causal Fault Minimization)

## Current State

- Branch: `main` (pushed to `origin` at `4fa297b`; Phase 2, Causal Core, and Folding/Merkle/Causal-Reduce commits local pending user push)
- Folding, Merkle & Causal Reduction additions (`fcd28e0`..`020e448`):
  - Specifications & public APIs: `docs/FOLDING.md`, `docs/ADR/0004-folding-merkle-and-causal-reduction.md`, `include/replayfold/merkle.hpp`, `include/replayfold/fold.hpp`, `include/replayfold/causal_reduce.hpp` (RFC 6962 `leaf_count` external binding contract and internal `distinct_actor_count` lower-bound contract documented)
  - Merkle & content-addressed store (`src/merkle.cpp`): pure zero-dep ISO C++20 FIPS 180-4 SHA-256, domain separation `0x00`..`0x06`, constant-time `DigestEqual`, RFC 6962 odd-node promotion (no CVE-2012-2459 duplication), streaming `O(log N)` `MerkleBuilder`, `HashChain`, tamper-evident bounded `ChunkStore`, inclusion proofs, and sublinear `O(k log N)` `MerkleTree::Diff`
  - Trace folding & `RFTF` v1 CLI (`src/fold.cpp`, `CMakeLists.txt`, `src/main.cpp`): lossless hierarchical folding (`FoldMode::kBitIdentical`, opt-in `kObservationalEquivalence` with transitive metadata dependency bridging), tandem-repeat loop RLE + bounded deterministic Re-Pair + power-of-2 RFC 6962 block tree, `O(log L + D)` iterative `EventAt`/`RangeUnfold`, exact `HasExternalCausalEdge`/`QueryCrossingEdges` (zero-unfold on full leaves, exact intra-leaf/partial-leaf scans on boundary leaves), verified `RFTF` v1 wire codec (`"RFTF"`/`"RFTE"`, CRC32C, full summary + `actor_boundaries` + dangling-dep verification on `verify_merkle = true`, duplicate-chunk/lossy-flag/symlink/reparse-point rejection), and thin `fold-cpg`, `unfold-cpg`, `diff-cpg` CLI commands (JSONL v1, `RFTB` v1, `src/reduce.hpp`, and existing 8 CLI commands preserved)
  - Causal fault minimization (`src/causal_reduce.cpp`): dual `O(V + E)` CSR graph (`CloseBackward`, `RemoveForward`, default `ClosureMode::kCausalAndProgramOrder`), trigger-anchored backward slice, folded-block HDD `ddmin`, event-level complement-first causal `ddmin`, bounded collision-safe `CandidateCache` (`0x06`), Stage 5 exact causal 1-minimality pass (skipping empty `{}` candidates), and `provenance_incomplete`/gap honesty
  - Verification & CI (`tests/CMakeLists.txt`, `tests/test_merkle.cpp`, `tests/test_fold.cpp`, `tests/test_causal_reduce.cpp`, `tests/test_merkle_oracle.py`, `.github/workflows/ci.yml`): 3 new C++20 suites (including 7 audit-remediation regression checks in `test_fold` + `stage5_skips_empty_candidate` in `test_causal_reduce`) and independent pure-Python `hashlib.sha256` RFC 6962 CLI oracle for `fold-cpg`/`unfold-cpg`/`diff-cpg`
- Causal Core additions (`f4d3030`..`cf243dd`):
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
- Latest implementation commit: `020e448` (`docs(fold): fix ADR link and record verified 1M scaling benchmarks`)
- Build status (verified after all `verification-engineer` audit remediations): **Green (`0` compile warnings across `include/`, `src/`, and `tests/`)** on:
  - Windows MSVC `19.44.35229` Debug (`win-msvc-debug`) and Release (`win-msvc-release`)
  - Windows Clang `21.1.8` Debug (`win-clang-debug`) and Release (`win-clang-release`)
  - Windows Clang `21.1.8` ASan (`win-clang-asan-rel`) and UBSan (`win-clang-ubsan-mt`; 5 benign `LNK4217` linker warnings inside `clang_rt.ubsan_standalone-x86_64.lib` only)
- Test, static-check & benchmark status (exact observed runs on Folding/Merkle/Causal-Reduce milestone):
  - `win-msvc-debug` CTest: **`13/13`** (`47.17s`, `0` warnings)
  - `win-msvc-release` CTest: **`13/13`** (`20.03s`, `0` warnings)
  - `win-clang-debug` CTest: **`13/13`** (`45.03s`, `0` warnings)
  - `win-clang-release` CTest: **`13/13`** (`19.75s`, `0` warnings)
  - `win-clang-asan-rel` CTest (`ASAN_OPTIONS=halt_on_error=1`): **`13/13`** (`30.30s`, `0` memory errors)
  - `win-clang-ubsan-mt` CTest (`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`): **`13/13`** (`51.34s`, `0` UB errors)
  - Python suite (`REPLAYFOLD_BIN=D:\ReplayFold\build\win-msvc-release\replayfold.exe`, `python -m unittest discover -s tests -p "test_*.py" -v`): **`55/55`** passed (`17.479s`: `30` blind JSONL oracle + `11` E2E CLI + `3` independent `RFTB` v1 binary oracle + `1` independent `hashlib.sha256` `RFTF` v1/Merkle/diff CLI oracle + `6` `test_report.py` + `4` `test_ai_adapter.py`)
  - `clang-format --dry-run --Werror` across all new/modified `.hpp`/`.cpp` files (`merkle`, `fold`, `causal_reduce`, `main.cpp`, tests): exit **`0`**
  - Focused `clang-tidy` (with MSVC headers via `vcvars64.bat`, `--checks=-*,clang-analyzer-*,bugprone-*,cert-*,-bugprone-easily-swappable-parameters,-cert-err58-cpp` on `src/merkle.cpp`, `src/causal_reduce.cpp`, `src/fold.cpp`): exit **`0`**, **`0`** findings in repository code (1 diagnostic in MSVC's `xfilesystem_abi.h:132` only; note: run prior to final audit edits)
  - `tools/report.py --check-drift`: passed (`348,539` bytes)
  - Empirical Release scaling (`N = 100k, 1M`, MSVC `19.44.35229.0` `/O2`, single run, recorded in `docs/FOLDING.md` §5): `tight_loop_10` `N=1M` `788.85x` (`74.2 MB -> 94.1 KB`, `fold=7.26s`, `unfold=1.57s`, `EventAt p50/p99=1.5/2.3 µs`); `nested_sync` `N=1M` `39.73x` (`64.1 MB -> 1.61 MB`, `EventAt 0.9/2.2 µs`); `random_8actor` `N=1M` `0.88x` (`65.9 MB -> 74.6 MB`, saturated `65,536`-template worst case, `EventAt 0.7/1.8 µs`); `MerkleTree::Diff` `N=1M` 1-leaf diff **`0.0152 ms`** (`46` node comparisons, `25` pruned) / 100-leaf diff **`0.2863 ms`** (`2,842` comps, `1,324` pruned); `ReduceCausalTraceIndices` `N=1M` `50`-event chain **`1,196.18 ms`** (`51` evals, `slice_removed=999,950`, `causal_one_minimal=true`)
  - Independent `verification-engineer` read-only audit (initial **`NO-GO`**: `1` Critical, `5` High, `4` Medium, `11` Low) remediated and covered by regression tests:
    - Critical: `kVcSingleActorTick` missing `base_c > 0` check corrupting absent-actor `VectorClock` bytes
    - High: template saturation leaking `op_dict`/`chunk_store`/`vc_checkpoints` (fixed via pre-check + staging; also improved `random_8actor` `1M` from `83.3 MB` / `8.70s` to `74.6 MB` / `4.44s`), `VerifyAndRebuildAfterDecode` trusting unverified summaries/`actor_boundaries`/dangling-dep flags + decoder missing duplicate-chunk/`cres`/`id_runs`/`seq_runs`/sortedness checks, sub-leaf crossing-edge queries missing intra-leaf edges & fabricating `src_pos = end - 1`, internal-node `min/max_external_*_pos` & dangling-dep `inbound_cross_count`, and `FoldedTrace::Diff` returning `identical=true` when truncated at `max_diff_ranges=0`
    - Medium/Low: transitive `causal_deps` bridging across dropped `kMetadata`, documented RFC 6962 external `leaf_count` binding & `distinct_actor_count` lower bound, `vc_ref_runs` `uint32_t` bounds, `kFoldFlagLossyCanonicalized` consistency, `ReadFile` symlink/reparse-point rejection, `cross_out_idx` `uint32_t` guard, `MergeVcBounds` dead loop + `min/max_vc_sum` clearing, Stage 5 empty-candidate guard
    - Audit scope note: **no second post-fix re-audit pass** was executed after remediation (verified directly by `test_fold::audit_remediations`, `test_causal_reduce::stage5_skips_empty_candidate`, 6-preset CTest + ASan/UBSan, and `test_merkle_oracle.py`); remaining test-coverage gaps noted by the auditor (`>4096 B` residual payload, `>8` residual deps, randomized DAG reduction, full-matrix `test_merkle_oracle.py` edge sizes, `ChunkStore` corruption unit test) are deferred follow-ups
  - Prior Causal Core & release-gate checks retained unchanged: `RFTB` v1 `code-reviewer` + `verification-engineer` audits closed (`cf243dd`), viewer offline audit (`30/30` live headless Chrome CDP, WCAG 2.2 AA contrast min **`4.99:1`**, `3` PNGs + `replayfold-demo.gif`), `benchmarks/analyze_benchmarks.py --verify` (`34,100` chars), and local RC archive (`dist/replayfold-0.1.0-rc-windows-x64.zip`, built at `a98ff3b`, pre-Phase-2/Causal/Folding).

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
- `cf243dd` — `docs(status): record verified causal trace and recorder milestone`
- `fcd28e0` — `docs(fold): define RFTF v1, Merkle commitments, and causal reducer API`
- `ca88c24` — `fix(api): document Merkle leaf_count binding and actor count bound`
- `7b2ceec` — `feat(merkle): add SHA-256, RFC 6962 Merkle tree, diff, and ChunkStore`
- `2e207c0` — `feat(fold): add RFTF v1 hierarchical folding, index, and CLI commands`
- `f1603e4` — `feat(causal-reduce): add closure-preserving slice and HDD ddmin reducer`
- `03923da` — `test(fold): add Merkle, folding, causal reducer, and SHA-256 oracle tests`
- `020e448` — `docs(fold): fix ADR link and record verified 1M scaling benchmarks`

## Milestone Checklist

- [x] **M0. Repo, contracts & build**
- [x] **M1. Case A vertical slice** (`code-reviewer` gate closed: 11/11)
- [x] **M2. Case B, cross-component checks & fault scheduling** (`code-reviewer` gate closed)
- [x] **M3. Advanced reducers & checkpoint reuse** (`PrefixCheckpointCache` v2 + sorted-vector `future_release_ids_`)
- [x] **M4. Accessible offline trace viewer** (`30/30` live Chrome CDP, WCAG 2.2 AA contrast min `4.99:1`, `3` real PNGs in `docs/assets/`)
- [x] **M5. Benchmarks, 1M streaming, fuzz/sanitizers, AI adapter, CI, docs & packaging** (final `code-reviewer` gate closed: 0 critical, 0 high, 2 medium + 5 low addressed)
- [x] **Phase 2. ProbDD/WProbDD, `docs/RESEARCH.md`, and live-Chrome demo GIF**
- [x] **Causal Core. Portable `RFTB` v1 binary format, Vector/ITC clocks & lock-free SPSC recorder** (`code-reviewer` + `verification-engineer` audits closed; `10/10` CTest across MSVC/Clang/ASan/UBSan + `54/54` Python)
- [x] **Folding, Merkle & Causal Reduction. `RFTF` v1 folding, RFC 6962 Merkle commitments & closure-preserving HDD `ddmin`** (`verification-engineer` audit findings remediated; `13/13` CTest across MSVC/Clang/ASan/UBSan + `55/55` Python + `N=1M` Release benchmark)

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
