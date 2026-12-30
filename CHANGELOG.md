# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

- Nothing yet.

## [1.0.0] - 2026-12-29 (Local Release Candidate)

### Added
- **Distributed SHM tracing & 24/7 Flight Recorder (Milestones 12 & 17):**
  - Backward-compatible C99 ABI v1.2 (`53` pure `rf_*` exports) adding `rf_trace_ctx_t`, compact 32-byte Castagnoli-CRC32C binary wire headers, strict W3C `traceparent`/`tracestate` HLC propagation, `SEND`/`RECV`/`TRIGGER` events, and `rf_shm_*` wait-free SPSC/MPSC shared-memory rings.
  - Out-of-process `replayfold-agent` sidecar collector with zero hot-path disk I/O, crash recovery, bounded rolling Flight-Recorder windows, 4 freeze-and-dump triggers (`monitor_violated`, `latency_spike`, `host_trigger`, `operator_trigger`), and unforgeable `kWindowWrapped` gap markers.
  - Multi-node `replayfold stitch`, isolated single-service `replayfold replay-service`, and synthetic 4-process `examples/distributed_exchange/` reference stack.
- **Bidirectional Time-Travel & Counterfactual "What-If" Replay (Milestone 17):**
  - Indexed `replayfold step` with key-level state diffs and `replayfold counterfactual` supporting `drop`, `duplicate`, `delay_skew_ms`, `inject_error`, `override_rng`, and `mutate_payload` seam patches with RFC 6962 Merkle diff + monitor verdict deltas.
- **Multi-language SDK bindings (Milestone 13):**
  - Unified `Context`/`Recorder`/`span()`/`wire32`/`W3C`/`ShmRing` SDKs under `bindings/` for Python (`ctypes`, locally verified), TypeScript/Node.js (`AsyncLocalStorage`, locally verified), Rust (`cargo`), Go (`cgo`), and C#/.NET (`SafeHandle`/`Cdecl`), plus live 5-node polyglot interop test (`tests/test_polyglot_interop.py`).
- **Spec-compliant MCP server (Milestone 14):**
  - Zero-dependency `replayfold-mcp` (`stdio` + loopback Streamable HTTP with bearer auth and strict `Host`/`Origin` checks), `19` schema-validated tools (read-only default; `--allow-exec` and `--allow-write` opt-ins), `4` prompts, and `2` resources.
- **Plugin SDK & 5 official plugins (Milestone 15):**
  - Versioned C99 ABI (`plugins/sdk/rf_plugin_v1.h`, single export `rf_plugin_init_v1`) and crash-isolated JSON-RPC 2.0 plugin runtime with deny-by-default capabilities and manifest validation.
  - Official plugins: `cppcheck`, `valgrind`, `system-telemetry`, `filesystem-trace`, and native C99 `protocol-decoder`.
- **Dockable Workbench IDE & unified offline viewer (Milestones 16–19):**
  - Zero-dependency dockable Canvas 2D Workbench (`workbench/`) with 4 layout presets, dynamic `Plugins` menu, grouped `Ctrl+Shift+P` Command Palette, Time-Travel Scrubber, Counterfactual Split Lens, Flight-Recorder Trigger HUD, Chaos Explorer, `.rfspec` Studio, CI Gate scorecard, read-only Git correlation, and opt-in token-authenticated Terminal.
  - Unified Graphite Dark + Porcelain Light offline Case A/B viewer (`web/`, `tools/view.html`, `docs/index.html`) with bespoke 16px SVG icons, custom hairline range scrubber, Dark/Light toggle, and strict offline CSP.
- **Systematic Chaos Exploration, `.rfspec` DSL, OTLP/Perfetto Interop & CI Gate (Milestone 18):**
  - PCT-inspired `replayfold explore` (`bounded_queue` and `distributed_exchange`), declarative `.rfspec` DSL (10 rule kinds with `line:col` diagnostics and `MonitorEngine::Init` parity), honest `replayfold prove` solver runner (`SOLVER_UNAVAILABLE` when `z3`/`cvc5`/`tlc` are absent, strict multi-file TLC split matching `BundleTraceSpec`), Perfetto/Chrome Trace & OTLP JSON export/import (orphan & self-cycle gap markers), and fail-closed `replayfold gate` with overflow-safe p99 regression budgets.
- **Flagship documentation & assets (Milestone 19):**
  - Added `docs/USER_GUIDE.md`, `docs/EMBEDDING_GUIDE.md`, `docs/RELEASE_NOTES_v1.0.0.md`, `docs/assets/replayfold-mark.svg`, refreshed `docs/assets/architecture.svg`, and 2× HiDPI (`2880×1800`) Workbench screenshots.

### Fixed
- Closed all M18 and README/web audit items: Windows loopback RST drain on rejected POST bodies (`tools/studio_server.py`), dark `--status-conflict-border` raised to `#b074e8` (`L1`), OS-dark CSS fallback shadows/tokens (`L2`), SVG play/pause icons in `updatePlayButton()` (`L3`), and updated `plugins/README.md` (`L4`).
- Removed legacy `docs/assets/replayfold-demo.gif` from `README.md` and `docs/assets/`.

### Version Synchronization
- Synchronized package/build versions to `1.0.0` across `CMakeLists.txt`, `types.hpp`, `otel_interop.cpp`, `replayfold_c.cpp`, `report.py`, `workbench/`, `vcpkg`, `conan`, `Containerfile`, `bindings/`, `mcp/`, and `scripts/package_release.py` while keeping C99 ABI at backward-compatible **v1.2**.

## [0.1.0] - 2026-12-25 (Local Release Candidate)

### Added
- **Interactive Studio UX overhaul (`web/studio/`):** 1-click sample/artifact switcher (`Bounded Queue Fault`, `Pass-vs-Fail Diff`, `131k Folded Trace`, `Gap-Inconclusive`, `Local File…`), color-blind-safe semantic badges with iconography (refusing `SATISFIED` on gaps, truncations, lossy traces, or mismatches), collapsible right-hand Inspector drawer (`i`), `?` Keyboard Shortcuts & Visual Legend dialog, loading/empty states, and copy-to-clipboard buttons for Merkle roots, `.rfbundle` hashes, CLI commands, and TLA+/SMT-LIB2 snippets.
- **Documentation & open-source governance:** theme-friendly vector architecture diagram (`docs/assets/architecture.svg`), high-DPI Studio screenshots (`docs/assets/studio-{overview,causal-cone,diff}.png`), aligned `README.md` with 3-path quick navigation, `CODE_OF_CONDUCT.md`, `.github/ISSUE_TEMPLATE/{bug_report,feature_request}.yml`, expanded `.gitattributes` LF rules, and updated `CONTRIBUTING.md`, `SECURITY.md`, and `.github/PULL_REQUEST_TEMPLATE.md`.
- **Discrete-event simulation & reduction core (Milestones 0–3, Phase 2):**
  - Strict zero-dependency RFC 8259 / UTF-8 JSON Lines v1 parser and validator, bounded-memory `--stream` mode (up to `1M` events).
  - Case A (`retry`, 4-event golden + 512-event noise fixture) and Case B (`dispatch`, 5-event golden + 100-rover warehouse + deterministic fault profiles), `TimeTravelSession`, and `PrefixCheckpointCache` v2.
  - Generic trace reducer (`src/reduce.hpp`): `single_delete`, `ddmin`, `hierarchical`, `dependency`, `probdd`, and `wprobdd` with `verification.v1` JSON records and `1`-minimality checks.
  - Accessible offline single-file HTML trace viewer (`docs/index.html`, `tools/report.py`, WCAG 2.2 AA), live-Chrome animated demo GIF (`docs/assets/replayfold-demo.gif`), literature survey (`docs/RESEARCH.md`), and optional disabled-by-default local mock AI adapter (`tools/ai_adapter.py`).
- **Causal recording core (`RFTB` v1):** endian-normalized Castagnoli CRC32C binary format, `VectorClock` and Almeida–Shoker–Baquero `IntervalTreeClock`, tri-state consistent cut checks, and lock-free per-thread 512 B SPSC ring buffers with explicit `kDiscontinuityGap` markers.
- **Equivalence-preserving folding, Merkle & causal reduction (`RFTF` v1):** bit-identical hierarchical loop-RLE + bounded Re-Pair folding, RFC 6962 odd-promotion SHA-256 Merkle commitments, `ChunkStore` deduplication, sublinear `O(k log N)` `Diff`, and happens-before-closed causal HDD `ddmin` reducer.
- **Formal validation & proof bundles (`.rfbundle` v1):** 10 composable 3-valued monitor rule kinds (`satisfied` / `violated` / `inconclusive_due_to_gap`), `safe_io` handle/atomic I/O, TLA+ / TLC structural exporter, QF_LIA SMT-LIB2 exporter, domain-`0x08` bound `.rfbundle` v1 archives, and bounded-queue passing/failing case study.
- **ABI-stable C99 SDK & legacy integration:** `include/replayfold/replayfold_c.h` (`struct_size`/`abi_version`, 38 `rf_*` exports, `errno`/`GetLastError()` preservation, zero leaked C++ symbols), `replayfold.hpp` C++11–C++23 no-exc/no-RTTI RAII wrapper with `REPLAYFOLD_DISABLE=1`, `legacy_shims.h`, isolated interposition bridges (`examples/legacy_interposition/`), and mixed C99/C++11 `examples/legacy_integration/` testbed.
- **Portability & packaging:** internal PAL (`src/pal.hpp`), relocatable `cmake --install` (`ReplayFold::core`, `ReplayFold::c_static`, `ReplayFold::c_shared`), LF-only `pkg-config` `.pc` files, `FetchContent` subproject guards, starter `vcpkg`/`Conan 2` manifests, macOS Mach-O `src/replayfold_c.exp`, out-of-tree consumer tests, and cross-platform golden equivalence tests.
- **Interactive Canvas2D Studio:** bounded C++ `studio-summary`/`studio-blocks`/`studio-range` CLI endpoints, hardened loopback-only `127.0.0.1` bridge (`tools/studio_server.py`), and zero-dependency Canvas2D UI (`web/studio/`).
- **Fuzzing, chaos stress & benchmarks:** 5 `LLVMFuzzerTestOneInput` targets + `558`-input CTest regression corpus (`tests/fuzz_corpus/`), concurrency chaos + `1,600`-seed determinism suite (`tests/test_concurrency_chaos.cpp`), and controlled MSVC/Clang Release benchmarks (`docs/BENCHMARKS.md`).
- **Release engineering & automated packaging:** deterministic cross-platform `scripts/package_release.py` (`--verify-package` with zip-slip/tar-slip guards, SHA-256 verification, CLI/bundle checks, and out-of-tree C99 consumer test), relocatable `studio/` path resolution in `tools/studio_server.py` and `tools/generate_studio_samples.py`, tag-triggered `.github/workflows/release.yml` (least-privilege `contents: write` scoped strictly to `publish-release`), and publication-ready `docs/RELEASE_NOTES_v0.1.0.md`.
- **Release documentation:** `docs/LEGACY_INTEGRATION_GUIDE.md`, `docs/FORMAL_MODEL.md`, `docs/ENGINEERING_PROCESS.md`, and `docs/VERIFICATION_MATRIX.md`.

### Fixed
- Eliminated AB-BA lock-order deadlock between `Recorder::Flush()` (`flush_mutex`) and `ConsumerLoop()` (`wake->mutex -> flush_mutex`) in `src/recorder.cpp`, and documented the complete acyclic DAG including `stop_mutex -> wake->mutex`.
- Added process ID (`_getpid()` / `getpid()`) to `ScopedTempDir` naming in `tests/test_harness.hpp`.
- Closed partial temp-file streams before deletion in `tests/fuzz/fuzz_targets.cpp` and preserved standalone `/` and `C:/` roots in `.pc` trailing-slash stripping.
- Removed stale pre-Phase-2 `dist/replayfold-0.1.0-rc-windows-x64.zip` archive.

### Security
- Designated GitHub Private Vulnerability Reporting in `SECURITY.md`.
- Kept `studio_server.py` bound strictly to `127.0.0.1` with strict CSP (no `'unsafe-inline'`), duplicate `Host`/`Origin` rejection, traversal/encoding/symlink/reparse rejection, and streaming subprocess caps.

### License
- Licensed under the MIT License ([LICENSE](LICENSE)).
