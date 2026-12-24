# ReplayFold Project Status

Last updated: 2026-12-24 (Milestone 5: ABI-Stable C99 Embeddable SDK & Legacy Codebase Integration)

## Current State

- Branch: `main` (`origin/main` at `7bde0a9`; Milestone 4 `b2a3894..d3619ff`, Milestone 5 `78c0216..6ea0214` and this status update local pending user push)
- Milestone 5 additions (`78c0216`..`6ea0214`):
  - Specifications & public APIs (`docs/C_SDK.md`, `docs/ADR/0006-c99-abi-sdk-and-legacy-integration.md`, `include/replayfold/replayfold_c.h`, `include/replayfold/replayfold.hpp`, `include/replayfold/legacy_shims.h`): strict ISO C99 ABI v1.0 (`struct_size` + `abi_version` validation, forward-compat `minor > 0`, frozen `rf_allocator_t` layout covering the 4 SDK-owned handle objects, `RF_EVENT_*` enum parity locked by `static_assert`s, `RF_API` export macros, `REPLAYFOLD_DISABLE` compile-out with side-effect-preserving `RF_EVAL_WITH_PROBE` / `RF_CPP_PRESERVE`, anti-shadowing single-eval `rec` macros), header-only C++11–C++23 RAII wrapper compatible with `-fno-exceptions -fno-rtti` / `/EHs-c- /GR-` (`Context`, `Recorder`, `Monitor`, `Replay` including `rewind()`, plain `std::atomic<std::uint32_t>` relaxed hot-toggle), and drop-in boundary shims (`rf_shim_time_ns` with `_POSIX_C_SOURCE >= 199309L` guard + C11 `timespec_get` fallback + `counter.QuadPart >= 0` QPC check, `rf_shim_rand_u64`, `rf_shim_yield`, `rf_shim_io_event`)
  - Shared/static SDK implementation & build hygiene (`src/replayfold_c.cpp`, `src/replayfold_c.map`, `CMakeLists.txt`, `CMakePresets.json`): zero C++/STL/exceptions crossing `extern "C"` (`std::bad_alloc` -> `RF_ERR_OOM`, `...` -> `RF_ERR_INTERNAL`), `ErrnoGuard` preserving `errno` / `GetLastError()` across all non-leaf calls (leaf atomic hot-toggles zero-overhead), zero non-trivial namespace-scope globals (constant-init immortal `GlobalActiveFlag()` verified zero `_Init_thread_header` / `__cxa_guard_acquire` in disassembly), `rf_context_{set,get}_seams` preserving caller headers, zero-copy `MemorySpanStreambuf` (`validate_unique_ids=true` on replay open, `decode_events=false` in bundle creation), 32-bit `max_chunk_bytes` overflow guard, byte-copy `Utf8PathFromC`, `FillBundleSummary` `reserved0=0`, `rf_replay_next_event` check-before-write + overflow guard, `POSITION_INDEPENDENT_CODE ON` + hidden visibility on `replayfold_core` / `replayfold_c_static` / `replayfold_c`, ELF `-Wl,--exclude-libs,ALL` + `src/replayfold_c.map` version script (`rf_*`), and explicit `CMAKE_C_COMPILER` across `CMakePresets.json`
  - Isolated optional interposition bridges (`examples/legacy_interposition/`): `win_hook_table.{h,c}` (Windows hook-table redirection, verified locally), `posix_wrap_bridge.c` (Linux/POSIX link-time `--wrap`, variadic `__wrap_open`, `ssize_t __wrap_write`, `__atomic_*`, source/CI-only unverified locally), and `finstrument_bridge.c` (GCC/Clang `-finstrument-functions` with `__extension__ __thread` guard + `__atomic_*`, verified Clang C99 `-pedantic-errors` syntax-only on Windows)
  - Legacy integration testbed & SDK tests (`examples/legacy_integration/`, `tests/CMakeLists.txt`, `tests/test_c_sdk_c99.c`, `tests/test_c_sdk_disabled.c`, `tests/test_c_sdk_cpp11_noexc.cpp`, `tests/test_c_sdk_abi.cpp`): mixed pure C99 global-state ledger (`legacy_store.c` preserving `errno` & `GetLastError()`, skipping `snprintf` under `REPLAYFOLD_DISABLE`) + C++11 no-exc/no-RTTI raw OS threads (`legacy_worker.cpp`, `_beginthreadex` / `pthread_create`, global static ctor/dtor probe) + shared DLL (`legacy_integration_demo`: dormant hot-toggle -> active recording -> `RF_MONITOR_VIOLATED` detection -> deterministic replay -> verified `.rfbundle`) + static compile-out (`legacy_integration_disabled`, `--bench`), pure C99 `test_c_sdk_c99`, unlinked pure C99 `test_c_sdk_disabled` (proving zero `rf_*` link references under `REPLAYFOLD_DISABLE=1`), C++11 `-fno-exceptions -fno-rtti` / `/EHs-c- /GR-` `test_c_sdk_cpp11_noexc`, and shared-DLL `test_c_sdk_abi` (ABI mismatches, v1.1 forward-compat seams, custom allocator balance, OOM rollback on context & recorder open, SIOF/SDOF + `atexit`, `errno`/`GetLastError()`, online violation & gap honesty, `state_buf` non-mutation, multi-threaded recording, replay, `.rfbundle` tamper reject)
- Milestone 4 additions (`7bde0a9`, `b2a3894`..`d502f6b`):
  - Specifications & public APIs (`docs/FORMAL_VALIDATION.md`, `docs/ADR/0005-monitors-formal-export-and-proof-bundles.md`, `include/replayfold/monitor.hpp`, `include/replayfold/formal_export.hpp`, `include/replayfold/proof_bundle.hpp`): domain tags `kDomainMonitorSpec = 0x07` and `kDomainProofBundle = 0x08` (disjoint from `merkle.hpp`), 3-valued monitor semantics (`satisfied`, `violated`, `inconclusive_due_to_gap`), `max_seen_event_ids`, `require_causal_order_checked`, `causal_order_checked`, `original_merkle_root_hex`
  - Safe file I/O (`src/safe_io.hpp`, `src/safe_io.cpp`): handle-based `ReadRegularFileSafe` (Windows `FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS` + `GetFileType == FILE_TYPE_DISK`, POSIX `O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC` + `S_ISREG`), atomic temp-file-and-rename `WriteBytesFileSafe` (16-attempt collision retry, POSIX parent-dir `fsync`, symlink/reparse refusal), ancestor-checked `EnsureRealDirectorySafe` (skipping bare Windows drive prefix, failing on non-`not_found` stat errors), and `u8string()`-based `PathToUtf8Safe`
  - Declarative Monitor Engine (`src/monitor.cpp`): all 10 rule kinds (`state_invariant`, `action_contract`, `always`, `eventually_within`, `since`, `precedes`, `monotonic`, `conservation`, `fifo`, `linearizable`) with checked `int64_t` arithmetic, online/offline/folded parity, strict unknown-key rejection, `lossy_folded_trace` rejection on lossy `RFTF` v1 (`kFoldFlagLossyCanonicalized | kFoldFlagDropMetadata | kFoldFlagDropSnapshots`), `eventually_within` deadline expiration before `target_hit`, deterministic `per_actor` `Finalize` ordering, `action_contract` `prev_state` clear + taint across any `state_tainted` event, conservative all-actor + unseen-actor (`temp_default_gap_obscured`) gap reset, `CheckCpgReaderWithMonitor` `!= kEofComplete` check, `kLinearizable` default `kInput` / explicit `kState` scope + cleared `latest_value` + missing-field taint, streaming `enforce_causal_order` (`<=` seq check, gap-obscured deps reported as `__causal_order__` `inconclusive_due_to_gap`), and rule-wide/map `MonitorLimits` enforcement
  - Formal Methods Exporters (`src/formal_export.cpp`): deterministic TLA+ structural trace-validation exporter (`trace.ndjson` compact single-line NDJSON + `TraceSpec.tla` with `saw_trunc`, `__unset__` snapshot-truncation clears, `NoGapCertified`, `NoTruncationCertified`, sanitized comments + `TraceSpec.cfg`) and deterministic SMT-LIB2 `(set-logic QF_LIA)` exporter (scoped `(push 1) ... (check-sat) (pop 1)` causal checks, `is_gap_<i>` / `is_trunc_<i>` disjuncted into `viol_terms`, per-step `_i`/`_b` sort-checked vars, `r.scope` honored in `conservation` including `{}` with `require_all_keys`, `INT64_MIN`-safe `(- 9223372036854775808)`, sanitized `; skipped_rule:` notes, no unconditional `(get-model)`)
  - Proof Bundles & CLI (`src/proof_bundle.cpp`, `src/main.cpp`, `CMakeLists.txt`, `examples/bounded_queue_case/bounded_queue_spec.json`): `.rfbundle` v1 (`"RFBD"` / `"RFBE"`, CRC32C, `tla_sha256` / `smt_sha256` committed in `manifest_json` and chained into domain-`0x08` binding digest, full manifest/header/chunk validation, `MonitorEngine` re-execution defeating full-recompute verdict forgery, `--require-causal-order`, strict report cross-check even with `--no-recheck-monitor`), plus `check-cpg`, `export-tla`, `export-smt`, `bundle-create`, and `bundle-verify` CLI commands (all prior 11 CLI commands, JSONL v1, `RFTB` v1, `RFTF` v1, and `src/reduce.hpp` preserved)
  - Verification & CI (`tests/CMakeLists.txt`, `tests/test_monitor.cpp`, `tests/test_formal_and_bundle.cpp`, `tests/test_formal_oracle.py`, `.github/workflows/ci.yml`): full C++20 unit, parity, negative-control, gap-honesty, `C1`/`H1`–`H8`/`M1`–`M8`, `safe_io`, full-recompute forgery, bounded-queue case study (passing + injected conservation bug -> `ReduceCausalTraceIndices` `causal_one_minimal` -> TLA+/SMT -> failing `.rfbundle`), and independent pure-Python reference monitor / S-expression SMT-LIB2 / `.rfbundle` CLI oracle (`12` cross-check cases + `lossy_folded_trace` + `--require-causal-order` + tamper exit `2`)
- Gate 3.5 additions (`ab986f6`..`81e1e92`, no new features):
  - Hardening fixes (`src/fold.cpp`): reject nonzero `cflags`/`cres` on mandatory chunks (`kChunkStore`, `kTemplates`, `kRules`, `kBlocks`) and unknown flags/nonzero `cres` on `kCrossEdges`; skip global-CSR-covered `(dst_pos, src_event_id)` entries in sub-leaf scans so duplicate `event_id`s across leaves cannot emit spurious intra-leaf edges or false positives; clear `min_vc_sum`/`max_vc_sum` in `FoldLeafBlock` when `!has_comparable_bounds`; add strict `(src_pos, dst_pos, src_event_id, dst_event_id)` tie-break in `QueryCrossingEdges`; run `actor_boundaries` leaf-bounds check unconditionally even with `verify_merkle = false`; reject `kFoldFlagDropMetadata | kFoldFlagDropSnapshots` in `kBitIdentical`; reject `PayloadMode::kResidual` in `clock_literals` and `mask == 0` in `payload_literals`; add 32-bit overflow guards on `itc_d`/`itc_n`/`dist_actors` and `rcount * 32ULL`; set `stop_truncated` on `ld.truncated`; fix stale promotion comment
  - Deferred coverage closed (`tests/test_merkle.cpp`, `tests/test_fold.cpp`, `tests/test_causal_reduce.cpp`, `tests/test_merkle_oracle.py`): `residual_payloads_over_4096` (`4095, 4096, 4097, 65536, 70001` B across input/output/snapshot), `residual_causal_deps_over_8` (`9, 16, 64` default + `200` with `max_deps = 256`, unsorted/duplicate/dangling), `randomized_dag_causal_reduction` (`30` seeded chain/diamond/random DAGs checking closure on every trial + independent 1-minimality oracle, plus `audit_edge_gaps` covering dropped-actor gap honesty, `verify_interior` budget exhaustion, `CandidateCache` limit exhaustion, misleading `folded_hint`, and `OracleRemoveForward` duplicate-`seq_in_actor` tie-break), `merkle_diff_randomized_brute_oracle` (`40` random pairs) + `test_edge_leaf_counts_and_large_odd_oracle` (`20` event counts `0..1003` cross-checked via Python `hashlib.sha256`), `chunk_store_direct_corruption_and_boundaries` (API-level digest bit-flips and exact limits) + `chunk_store_wire_corruption` (2-leaf 128-event `RFTF` covering `kChunkStore`, `kTemplates`, `kRules`, `kBlocks`, `kCrossEdges` headers/flags/digests/payloads/lengths/trailing bytes/truncations/framing with exact error codes), and `audit_remediations` #8 (duplicate `event_id` across leaves) & #9 (in-memory mixed VC+`kNone` `min/max_vc_sum == 0`)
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
- Latest implementation commit: `6ea0214` (`test(sdk): add C99, C++11 no-exc, ABI, and compile-out suites`)
- Build status (verified on exact Milestone 5 audited bytes): **Green (`0` compiler warnings across `include/`, `src/`, `examples/`, and `tests/`)** on:
  - Windows MSVC `19.44.35229` Debug (`win-msvc-debug`) and Release (`win-msvc-release`)
  - Windows Clang `21.1.8` Debug (`win-clang-debug`) and Release (`win-clang-release`)
  - Windows Clang `21.1.8` ASan (`win-clang-asan-rel`) and UBSan (`win-clang-ubsan-mt`; 5 benign `LNK4217` linker warnings inside `clang_rt.ubsan_standalone-x86_64.lib` only)
- Test, export, syntax, static-check & benchmark status (exact observed runs on Milestone 5 final bytes):
  - `win-msvc-release` CTest: **`21/21`** (`12.97s`, `0` warnings)
  - `win-msvc-debug` CTest: **`21/21`** (`68.57s`, `0` warnings)
  - `win-clang-release` CTest: **`21/21`** (`33.47s`, `0` warnings)
  - `win-clang-debug` CTest: **`21/21`** (`83.48s`, `0` warnings)
  - `win-clang-asan-rel` CTest (`ASAN_OPTIONS=halt_on_error=1`): **`21/21`** (`64.55s`, `0` memory errors)
  - `win-clang-ubsan-mt` CTest (`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`): **`21/21`** (`55.64s`, `0` UB errors)
  - Standalone compiler gates: `clang -std=c99 -pedantic-errors -Wall -Wextra -Werror` passed on `replayfold_c.h` and `finstrument_bridge.c`; `cl /nologo /TC /W4 /WX /Zs` passed on `replayfold_c.h`; `test_c_sdk_c99` and `test_c_sdk_disabled` (zero `replayfold_c` linkage) passed strict C99 `-pedantic-errors -Werror` / `/TC /W4 /WX`; `test_c_sdk_cpp11_noexc` and `legacy_worker_*` passed C++11 `-fno-exceptions -fno-rtti` / `/EHs-c- /GR-` (`0` `D9025` warnings)
  - Shared-library export hygiene (`llvm-readobj --coff-exports`): both `build/win-clang-release/replayfold_c.dll` and `build/win-msvc-release/replayfold_c.dll` (`COFF-x86-64`) export **38/38 `rf_*` C ABI symbols**, ordinals 1–38, zero leaked C++/STL symbols
  - Release probe benchmark (`legacy_integration_{disabled,demo} --bench`, `2,000,000` dormant / `100,000` active ops, final audited binaries):
    - `win-msvc-release`: `compile_out=0.401 ns/op`, `runtime_disabled=0.638 ns/op`, `active_recording=414.431 ns/op` (`100,000` delivered, `0` dropped) — earlier quiescent pre-remediation run measured `0.215` / `0.215` / `185.151 ns/op`
    - `win-clang-release`: `compile_out=0.386 ns/op`, `runtime_disabled=0.678 ns/op`, `active_recording=775.380 ns/op` (`100,000` delivered, `0` dropped) — earlier quiescent pre-remediation run measured `0.233` / `0.233` / `193.560 ns/op`
  - Python suite (`REPLAYFOLD_BIN=D:\ReplayFold\build\win-msvc-release\replayfold.exe`, `python -m unittest discover -s tests -p "test_*.py" -v`): **`58/58`** passed (`14.434s`)
  - `clang-format --dry-run --Werror` across all Milestone 5 `.h`/`.hpp`/`.c`/`.cpp` files: exit **`0`**
  - Independent `verification-engineer` strict read-only Milestone 5 audits: initial audit (`NO-GO`: `3` High, `6` Medium, `14` Low) -> remediated all High/Medium and selected Low items -> post-fix re-audit: **`Verdict: GO`** (**`0` Critical, `0` High, `0` Medium**; `4` non-blocking Low follow-ups: `RF_CALL` empty instead of `__cdecl` on 32-bit Windows, stale `LD_PRELOAD` wording in `ADR-0006`, `-D_POSIX_C_SOURCE=200809L` note missing from `posix_wrap_bridge.c` build comment, and separate atomic load/store pairs in `finstrument_bridge.c` noting quiesce on any re-attach)
  - Prior Milestone 4 non-blocking Low follow-ups retained: residual TOCTOU window between symlink/reparse pre-check and `rename`/`MoveFileExW` under `force_overwrite=true`, `path.u8string()` throwing on unpaired Windows UTF-16 surrogates, `ParseFlatJsonStrict` dropping non-scalar JSON values rather than rejecting them like `DecodePayloadObject`, and extra test variations (`drop_metadata_events`, `kLinearizable` `state` scope, cyclic SMT DAG fixture, symlink/FIFO `safe_io` tests, manifest-field tamper cases).
  - Prior Gate 3.5 nit retained unedited: `src/fold.cpp:3419-3426` (`stop_truncated` placement in `FoldedTrace::Diff`).
  - Prior checks retained unchanged: focused `clang-tidy` (pre-audit run on `src/merkle.cpp`, `src/causal_reduce.cpp`, `src/fold.cpp`: exit `0`, `0` repo findings), `tools/report.py --check-drift` (`348,539` bytes), `N = 100k, 1M` Release benchmark (`docs/FOLDING.md` §5, pre-Gate-3.5 `020e448`), `RFTB` v1 `code-reviewer` + `verification-engineer` audits closed (`cf243dd`), viewer offline audit (`30/30` live headless Chrome CDP, WCAG 2.2 AA contrast min **`4.99:1`**, `3` PNGs + `replayfold-demo.gif`), `benchmarks/analyze_benchmarks.py --verify` (`34,100` chars), and local RC archive (`dist/replayfold-0.1.0-rc-windows-x64.zip`, built at `a98ff3b`, pre-Phase-2/Causal/Folding).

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
- `0a7d4f1` — `docs(status): record verified folding, Merkle, and causal reducer milestone`
- `ab986f6` — `fix(fold): harden chunk flags, duplicate IDs, and VC summary clears`
- `81e1e92` — `test(fold): close deferred payload, dep, DAG, Merkle, and wire coverage`
- `e196f4f` — `docs(status): record Gate 3.5 coverage closure and audit sign-off`
- `7bde0a9` — `docs(formal): define monitors, TLA+/SMT export, and rfbundle v1 API`
- `b2a3894` — `docs(formal): align formal validation spec, headers, and ADR-0005`
- `70e4a88` — `feat(formal): add monitors, TLA+/SMT export, rfbundle v1, and safe I/O`
- `d502f6b` — `test(formal): add monitor, export, bundle, safe_io, and oracle suites`
- `d3619ff` — `docs(status): record verified Milestone 4 formal validation and bundles`
- `78c0216` — `docs(sdk): define C99 ABI v1, C++11 wrapper, and ADR-0006`
- `2755021` — `feat(sdk): add C99 ABI library, C++11 wrapper, and legacy shims`
- `e56ee70` — `feat(examples): add legacy integration testbed and interposition bridges`
- `6ea0214` — `test(sdk): add C99, C++11 no-exc, ABI, and compile-out suites`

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
- [x] **Gate 3.5. Deferred coverage closure & post-fix read-only audit sign-off** (`verification-engineer` final **`GO`**: `0` Critical, `0` High, `0` Medium; `13/13` CTest across all 6 presets + `56/56` Python)
- [x] **Milestone 4 (Formal). Invariant monitors, TLA+/SMT-LIB2 exporters & `.rfbundle` v1 proof bundles** (`verification-engineer` final **`GO`**: `0` Critical, `0` High, `0` Medium; `15/15` CTest across all 6 presets + `58/58` Python + `clang-format` clean)
- [x] **Milestone 5 (SDK). ABI-stable C99 embeddable SDK, C++11–23 no-exc/no-RTTI wrapper & legacy integration testbed** (`verification-engineer` final **`GO`**: `0` Critical, `0` High, `0` Medium; `21/21` CTest across all 6 presets + `58/58` Python + `38/38` `rf_*` DLL exports + `clang-format` clean)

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
- **Unverified environments & external formal tools (unavailable locally):** Linux/ELF `replayfold_c` shared build (`-Wl,--exclude-libs,ALL` and `src/replayfold_c.map`), macOS symbol export lists, POSIX compilation paths (`legacy_shims.h`, `posix_wrap_bridge.c` `--wrap` bridge, Linux `finstrument_bridge.c`), 32-bit platforms (`max_chunk_bytes > SIZE_MAX` runtime branch), **`z3`, `cvc5`, `tlc` / `tla2tools.jar`, and Python `z3` bindings** (`java.exe` only); exported TLA+ modules and SMT-LIB2 scripts are validated structurally/syntactically via C++ tests and independent Python schema/S-expression oracles rather than live solver/model-checker execution. **ThreadSanitizer (`linux-clang-tsan` — not shipped with Windows LLVM 21; CI-configured only)**, Linux GCC/Clang builds, Linux ASan+UBSan, `Makefile`, Docker `Containerfile` (unpinned `debian:bookworm-slim` base tag), remote GitHub Actions execution, `win-vs-msvc` preset, and optional standalone `libFuzzer` compilation. Note also that Clang/LLVM TSan does not fully model standalone `std::atomic_thread_fence` edges used in the Boehm seqlock and Dekker shutdown handshake; verify on Linux CI and ARM64 hardware before claiming weak-memory-model runtime validation.
- **Optional manual items:** NVDA/VoiceOver screen-reader narration, demo video recording (`docs/DEMO_SCRIPT.md`), and keeping `--checkpoint-cache` opt-in unless future hash-free delta snapshots make it beat `ddmin` at `N <= 2048`.
