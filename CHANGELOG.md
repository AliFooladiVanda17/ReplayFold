# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html) (`0.x.y` pre-1.0; no public release tags have been published yet).

## [Unreleased]

- Nothing yet.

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
