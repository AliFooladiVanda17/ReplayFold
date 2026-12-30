# ReplayFold Requirements (`v1.0.0`)

Authoritative requirements baseline covering all implemented `v1.0.0` contracts across `core/`, `sdk/`, `cli/`, `bindings/`, `mcp/`, `plugins/`, `workbench/`, and `web/`. Traceability to code and tests lives in [VERIFICATION_MATRIX.md](VERIFICATION_MATRIX.md).

## 1. Functional Requirements

- **FR-1 Causal Recording (`RFTB` v1):** Capture immutable append-only Causal Provenance Graph events with actor/thread IDs, per-actor sequence numbers, explicit causal dependencies, Vector/ITC clocks, descriptors, inputs/outputs, `SEND`/`RECV`/`TRIGGER` kinds, and bounded state snapshots via lock-free per-thread SPSC ring buffers.
- **FR-2 Lossless Folding & Merkle Commitments (`RFTF` v1):** Hierarchically fold `RFTB` v1 traces with bit-identical unfolding (`unfold(fold(T)) == T`), `O(log L + D)` random access, crossing-edge queries, RFC 6962 odd-promotion SHA-256 Merkle roots, content-addressed `ChunkStore` deduplication, and sublinear Merkle diffing.
- **FR-3 Distributed SHM Sidecar & 24/7 Flight Recorder:** Expose wait-free SPSC/MPSC shared-memory rings (`replayfold-agent`), compact 32-byte binary + W3C `traceparent`/`tracestate` HLC propagation, multi-node `stitch`, isolated `replay-service`, and bounded rolling Flight-Recorder windows with 4 freeze triggers (`monitor_violated`, `latency_spike`, `host_trigger`, `operator_trigger`) and unforgeable `kWindowWrapped` gap prefixes.
- **FR-4 Time-Travel, Counterfactual & Chaos Exploration:** Support bidirectional state-checkpoint stepping (`step`), deterministic seam-patch counterfactual comparisons (`counterfactual`), generic ordered & causal HDD `ddmin` fault minimization verifying `1-minimality` / `causal_one_minimal`, and systematic PCT-inspired seeded schedule exploration (`explore`).
- **FR-5 `.rfspec` DSL, Formal Monitors, Solvers & `.rfbundle` v1:** Parse declarative `.rfspec` (10 rule kinds with `line:col` errors and `MonitorEngine::Init` parity) and `MonitorSpec` v1 JSON with 3-valued verdicts (`satisfied`, `violated`, `inconclusive_due_to_gap`). Export deterministic LF-normalized TLA+ harnesses, `QF_LIA` SMT-LIB2 scripts, Perfetto/Chrome Trace, and OTLP JSON (with strict OTLP import emitting orphan/cycle gap markers). Package tamper-evident `.rfbundle` v1 archives (domain `0x08` binding), run safe `prove` checks (`SOLVER_UNAVAILABLE` when `z3`/`cvc5`/`tlc` are absent), and evaluate fail-closed CI regression gates (`gate`).
- **FR-6 ABI-Stable C99 SDK & Multi-Language Bindings:** Expose recording, seams, checkpoints, monitoring, replay, SHM, context propagation, and bundles through `sdk/c/include/replayfold/replayfold_c.h` (ABI v1.2, `53` `rf_*` exports), C++11–23 no-exceptions/no-RTTI wrapper (`replayfold.hpp`), `REPLAYFOLD_DISABLE=1` compile-out, `legacy_shims.h`, and unified bindings under `bindings/` (Python, TypeScript, Rust, Go, C#).
- **FR-7 Dockable Workbench IDE, Offline Viewer, MCP & Plugins:** Deliver zero-dependency `workbench/` (`127.0.0.1` loopback, 4 dock presets, dynamic `Plugins` menu, Git panel, opt-in terminal/counterfactual, Chaos/`.rfspec`/CI Gate panels, 131k+ Canvas2D rendering), unified Graphite Dark / Porcelain Light offline `web/` viewer (`docs/index.html`), spec-compliant `replayfold-mcp` (`19` tools, read-only default), and versioned Plugin SDK (`rf_plugin_v1.h`, `rf_plugin_init_v1`, JSON-RPC isolation, 5 official plugins).

## 2. Non-Functional Guarantees

| Category | Requirement |
| --- | --- |
| **Hot-path latency** | Zero heap allocations and zero global mutexes on the recording / SHM hot path. Dormant hot-toggle executes a single relaxed atomic load; `REPLAYFOLD_DISABLE=1` compiles probes to `((void)0)`. |
| **Memory & input safety** | Zero third-party C++ runtime dependencies. Zero UB on untrusted, truncated, or corrupted wire bytes; strict bounds enforced before allocation across all decoders and parsers. Clean under ASan + UBSan. |
| **ABI stability** | Strict ISO C99 public surface (`extern "C"`, zero C++ types/STL/exceptions crossing boundary). Every option/descriptor carries `struct_size` + `abi_version` (v1.2, backward-compatible with v1.0/v1.1). Shared libraries export **exactly** `53` `rf_*` symbols (`replayfold_c`) and `1` `rf_plugin_init_v1` symbol (`protocol_decoder`). |
| **Host safety** | Preserve `errno` / `GetLastError()` across probes and shims. Zero non-trivial namespace-scope globals in `sdk/c/src/replayfold_c.cpp` (SIOF/SDOF safe). |
| **Determinism & honesty** | Fixed little-endian binary wire formats, LF line endings on text/JSON/TLA+/SMT exports, canonical decimal strings for 64-bit IDs, and zero ambient randomness. Drops, truncations, wrapped windows, orphan spans, and lossy folds must never be silently certified as `satisfied`. |
| **Cross-OS parity** | Relocatable `cmake --install` (`ReplayFold::core`, `ReplayFold::c_static`, `ReplayFold::c_shared`), `FetchContent` isolation (`PROJECT_IS_TOP_LEVEL` guards), and identical canonical Merkle/bundle hashes across compilers/OSes (CI-only OSes explicitly labeled). |

## 3. Security Boundaries

- **Untrusted inputs:** All traces, specs, bundles, OTLP batches, XML reports, URLs, and query parameters are untrusted; never executed as code, shell commands, or HTML.
- **File & subprocess I/O (`core/src/safe_io.cpp`, `solver_prove.cpp`, `plugin.cpp`):** Reject symlinks, reparse points, directories, and non-regular files (POSIX `O_NONBLOCK`); exclusive temp dirs (`working_dir`); atomic writes refusing overwrite without `--force`; `shell=false` explicit `argv`, bounded stdout/stderr drain threads joined before handle close, hard timeout + kill.
- **Loopback servers (`tools/studio_server.py`, `replayfold-mcp --http`):** Bind strictly to literal `127.0.0.1`, enforce strict single `Host`/`Origin`/token validation, reject traversal/`%`/control characters/symlinks, strict CSP (zero external loads, zero `innerHTML`/`eval`).
- **Default-deny permissions:** Terminal, counterfactual HTTP POST, MCP `--allow-exec`/`--allow-write`, and plugin `run_external_tool` are all disabled by default. Core engine, SDK, CLI, and UIs perform zero telemetry or outbound network calls.
