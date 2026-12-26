# ReplayFold Requirements

Concise authoritative requirements baseline covering implemented `v0.1.0` contracts and architectural constraints for future extensions (`plugins/`, `bindings/`, `mcp/`, `workbench/`). Traceability to code and tests lives in [VERIFICATION_MATRIX.md](VERIFICATION_MATRIX.md).

## 1. Functional Requirements

- **FR-1 Causal Recording:** Capture immutable append-only Causal Provenance Graph (`RFTB` v1) events with actor/thread IDs, per-actor sequence numbers, explicit causal dependencies, Vector/ITC clocks, descriptors, inputs/outputs, and optional bounded state snapshots via lock-free per-thread SPSC ring buffers.
- **FR-2 Lossless Folding & Merkle Commitments:** Hierarchically fold `RFTB` v1 traces into `RFTF` v1 blocks with bit-identical unfolding by default (`unfold(fold(T)) == T`), `O(log L + D)` random access, unmaterialized crossing-edge queries, RFC 6962 odd-promotion Merkle roots, content-addressed `ChunkStore` deduplication, and sublinear Merkle diffing.
- **FR-3 Deterministic Replay & Fault Minimization:** Reproduce recorded traces and synthetic Case A/B fault families deterministically across runs and compilers. Reduce failing traces via generic ordered strategies (`single_delete`, `ddmin`, `hierarchical`, `dependency`, `probdd`, `wprobdd`) and closure-preserving causal HDD `ddmin` verifying exact failure identity and `1-minimality` / `causal_one_minimal`.
- **FR-4 Formal Monitors, Exporters & Proof Bundles:** Evaluate declarative `MonitorSpec` v1 rules online or offline with 3-valued verdicts (`satisfied`, `violated`, `inconclusive_due_to_gap`). Export deterministic LF-normalized TLA+ harnesses and `QF_LIA` SMT-LIB2 scripts. Package traces, specs, verdicts, and optional exports into tamper-evident `.rfbundle` v1 (`RFBD`) archives bound with domain-`0x08` hashes.
- **FR-5 Embeddable C99 & Legacy C++ SDK:** Expose recording, seams (clock/entropy/schedule/I/O/env), checkpoints, monitoring, replay, and bundle operations via opaque handles in `sdk/c/include/replayfold/replayfold_c.h`, plus a C++11–23 no-exceptions/no-RTTI wrapper (`replayfold.hpp`), compile-out mode (`REPLAYFOLD_DISABLE=1`), and drop-in boundary shims (`legacy_shims.h`).
- **FR-6 Inspection Workbench & Classic Viewer:** Provide bounded CLI query endpoints (`studio-summary`, `studio-blocks`, `studio-range`, `diff-cpg`) and zero-dependency browser UIs (`workbench/` over `127.0.0.1`, plus offline `file://` viewer in `web/` / `docs/index.html`) that render 100k+ folded events smoothly without DOM explosion.

## 2. Non-Functional Guarantees

| Category | Requirement |
| --- | --- |
| **Hot-path latency** | Zero heap allocations and zero global mutexes on the recording fast path after one-time thread registration. Dormant hot-toggle executes a single relaxed atomic load; `REPLAYFOLD_DISABLE=1` compiles probes to `((void)0)`. |
| **Memory & input safety** | Zero third-party C++ runtime dependencies. Zero UB on untrusted, truncated, or corrupted wire bytes; explicit bounds enforced before allocation across all decoders (`CpgLimits`, `FoldLimits`, `MonitorLimits`, `ProofBundleLimits`, `Limits`). Clean under ASan + UBSan. |
| **ABI stability** | Strict ISO C99 public surface (`extern "C"`, zero C++ types/STL/exceptions crossing boundary). Every option/descriptor carries `struct_size` + `abi_version` validated on entry. Shared libraries export **exactly** the `38` `rf_*` C symbols (Windows PE, Linux ELF `.map`, macOS Mach-O `.exp`). |
| **Host safety** | Preserve `errno` / `GetLastError()` across probes and shims. Zero non-trivial namespace-scope globals in `sdk/c/src/replayfold_c.cpp` (SIOF/SDOF safe). Explicitly document async-signal-safe vs. forbidden APIs. |
| **Determinism & honesty** | Fixed little-endian binary wire formats, LF line endings on text/JSON/TLA+/SMT exports, canonical decimal strings for 64-bit IDs in JSON, and zero ambient randomness. Drops, truncations, and lossy folds must never be silently certified as `satisfied`. |
| **Cross-OS parity** | Relocatable `cmake --install` (`ReplayFold::core`, `ReplayFold::c_static`, `ReplayFold::c_shared`), `FetchContent` isolation (`PROJECT_IS_TOP_LEVEL` guards), and identical canonical Merkle/bundle hashes across Windows, Linux, and macOS (unexecuted OSes clearly labeled CI-configured only). |

## 3. Security Boundaries

- **Untrusted inputs:** All traces, specs, bundles, URLs, and query parameters are untrusted; never executed as code, shell commands, or HTML.
- **File I/O (`core/src/safe_io.cpp`):** Reject symlinks, junctions/reparse points, directories, and non-regular files (e.g., FIFOs via `O_NONBLOCK`); use exclusive atomic temp-file creation and refuse overwrites unless `--force` is specified.
- **Loopback bridge (`tools/studio_server.py`):** Bind strictly to `127.0.0.1`, enforce strict `Host`/`Origin` validation, reject traversal/`%`/control characters/symlinks, cap stdout/stderr/timeouts, and emit strict CSP (`script-src 'self'`, zero external network loads, zero `innerHTML`).
- **Offline / AI boundary:** Core engine, SDK, CLI, and UIs perform zero telemetry or outbound network calls. Optional `tools/ai_adapter.py` is disabled by default (`mock` only) and never sets verdicts.

## 4. Future Extension Standards (`plugins/`, `bindings/`, `mcp/`, `workbench/`)

- **Plugins (`plugins/`):** Must cross a versioned C99 ABI with `struct_size`/`abi_version`, declare explicit capabilities, and never weaken gap/taint honesty or leak C++ exceptions into `core/`.
- **Bindings (`bindings/`):** Must layer solely on `ReplayFold::c_shared` / `ReplayFold::c_static` (never `core/src/`) and preserve caller ownership and error-status propagation.
- **MCP server (`mcp/`):** Local-only transport by default, allowlisted workspace roots via `safe_io`, bounded payloads/timeouts, read-only query semantics, and authoritative simulator verdicts (no LLM certification).
- **Workbench (`workbench/`):** Offline-capable zero-CDN architecture, strict CSP, WCAG 2.2 AA contrast targets, Canvas/virtualized rendering for 100k–1M+ events, and faithful display of `INCONCLUSIVE_DUE_TO_GAP` / lossy / mismatch states.
