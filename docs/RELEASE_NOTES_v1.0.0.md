# ReplayFold v1.0.0

**ReplayFold `v1.0.0` is a zero-dependency, MIT-licensed deterministic causal trace recording, equivalence-preserving folding, fault minimization, distributed SHM tracing, formal verification, and replay inspection platform.** It embeds cleanly into greenfield ISO C++20 services, legacy C99/C++11+ codebases, trading engines, and polyglot microservices via a single ABI-stable C99 library (`replayfold_c` v1.2, `53` pure `rf_*` exports). Every stage preserves strict determinism and honest discontinuity accounting so dropped events, wrapped rolling windows, orphan spans, or truncated payloads can never masquerade as a clean proof.

---

## What's New in `v1.0.0`

- **Distributed SHM Tracing & 24/7 Flight Recorder:** Wait-free local SPSC/MPSC shared-memory rings + out-of-process `replayfold-agent` collector, compact 32-byte binary + W3C `traceparent`/`tracestate` HLC propagation, multi-node `replayfold stitch`, isolated `replayfold replay-service`, and bounded rolling windows with 4 freeze triggers (`monitor_violated`, `latency_spike`, `host_trigger`, `operator_trigger`) and unforgeable `kWindowWrapped` gap prefixes.
- **Bidirectional Time-Travel & Counterfactual "What-If" Replay:** `replayfold step` key-level state diffs and `replayfold counterfactual` seam patches (`drop`, `duplicate`, `delay_skew_ms`, `inject_error`, `override_rng`, `mutate_payload`) with RFC 6962 Merkle diff + monitor verdict deltas.
- **Systematic Chaos Exploration, `.rfspec` DSL, OTLP/Perfetto Interop & CI Gate:** PCT-inspired `replayfold explore`, declarative `.rfspec` DSL (10 rule kinds, `line:col` diagnostics, `MonitorEngine::Init` parity), honest `replayfold prove` solver runner (`SOLVER_UNAVAILABLE` when `z3`/`cvc5`/`tlc` are absent; strict multi-file TLC split matching `BundleTraceSpec`), Chrome Trace & OTLP JSON import/export (orphan/cycle gap markers), and fail-closed `replayfold gate` with overflow-safe p99 regression budgets.
- **Multi-Language Bindings (`bindings/`):** Unified `Context`/`Recorder`/`span()`/`wire32`/`W3C`/`ShmRing` SDKs for **Python** & **TypeScript** (verified locally) plus **Rust**, **Go**, and **C#/.NET** (CI-configured).
- **Spec-Compliant MCP Server (`replayfold-mcp`):** Zero-dependency `stdio` + loopback Streamable HTTP server exposing `19` schema-validated tools (read-only default; `--allow-exec` and `--allow-write` opt-ins).
- **Plugin SDK & 5 Official Plugins:** Versioned C99 ABI (`rf_plugin_v1.h`, single export `rf_plugin_init_v1`) + crash-isolated JSON-RPC 2.0 runtime shipping `cppcheck`, `valgrind`, `system-telemetry`, `filesystem-trace`, and native C99 `protocol-decoder`.
- **Dockable Workbench IDE & Unified Offline Viewer:** Zero-dependency Canvas 2D Workbench (`127.0.0.1` loopback, 4 presets, dynamic `Plugins` menu, Git correlation, opt-in terminal/counterfactual, Chaos/`.rfspec`/CI Gate panels, 2× HiDPI captures) plus unified Graphite Dark / Porcelain Light offline `web/` viewer (`docs/index.html`).

---

## Quick Install & Verification

```powershell
# Windows x64 (PowerShell)
Get-FileHash replayfold-1.0.0-windows-x64.zip -Algorithm SHA256
Expand-Archive replayfold-1.0.0-windows-x64.zip -DestinationPath .
cd replayfold-1.0.0-windows-x64
.\bin\replayfold.exe --version
python studio\generate_studio_samples.py --cli .\bin\replayfold.exe --out-dir .\samples --large-events 131072
.\bin\replayfold.exe bundle-verify .\samples\bounded_queue_fail.rfbundle --require-causal-order
python studio\studio_server.py --root .\samples --cli .\bin\replayfold.exe --port 8787
```

```bash
# Ubuntu Linux / macOS
sha256sum -c --ignore-missing SHA256SUMS.txt     # or: shasum -a 256 -c --ignore-missing SHA256SUMS.txt
tar -xzf replayfold-1.0.0-linux-x64.tar.gz       # or: replayfold-1.0.0-macos-arm64.tar.gz
```

CMake consumers link against `ReplayFold::c_shared`, `ReplayFold::c_static`, or `ReplayFold::core` via `find_package(ReplayFold CONFIG REQUIRED)` with `-DCMAKE_PREFIX_PATH=/path/to/replayfold-1.0.0-<os>-<arch>`.

---

## Verified Performance Snapshot (`dirty=false`)

Measured cleanly on commit `82edb00` (`dirty=false`, Windows 11 `x64`, Intel i7-13650HX, `20` logical CPUs; full p50/p95/p99/IQR tables in [BENCHMARKS.md](BENCHMARKS.md)):

| Metric | MSVC `19.44` Release (`p50`) | Clang `21.1.8` Release (`p50`) |
| --- | ---: | ---: |
| Runtime-disabled hot-toggle | `1.025 ns/op` | `0.164 ns/op` |
| Active C99 `rf_recorder_record_op` (file, `0` drops) | `547.965 ns/op` | `411.855 ns/op` |
| SHM sidecar ring publish (`15 × 200k` timed + `50k` warmup) | `52.984 ns/op` (`p99` `76.2923 ns`) | `65.731 ns/op` (`p99` `91.1325 ns`) |
| 16-thread recording (`4,000,000` ev, `0` drops) | `5,301,931.759 ev/s` | `7,202,496.385 ev/s` |
| Fold `tight_loop` (`1,000,000` ev) | `1037.735x` (`3551.849 ms`) | `1037.735x` (`3436.515 ms`) |
| Sublinear Merkle `Diff` (`1,000,000` ev) | `12.901 ms` (`47` cmp / `24` pruned) | `12.594 ms` (`47` cmp / `24` pruned) |
| Causal `ddmin` (`1024` -> `6` ev, 1-minimal) | `170.667x` (`0.215 ms`) | `170.667x` (`0.269 ms`) |
| `.rfbundle` v1 verify (`1,000` ev, `recheck=true`) | `8.880 ms` | `8.919 ms` |
| Local Windows verification archive (verify tagged GH Release via `SHA256SUMS.txt`) | `replayfold-1.0.0-windows-x64.zip` (`22,831,683 B`) | SHA-256 `5b5660c02e3d9148bf9294d9233ed670f176937ca4baca5d7cf1a3a36d95a061` |

---

## Platform Support & Honest Verification Boundaries

| Target | Status |
| --- | --- |
| Windows `x64` (MSVC `19.44` + Clang `21.1.8`, ASan/UBSan) | **Verified locally** (`27/27` CTest on all 6 configs, `53/53` `rf_*`, `1/1` `rf_plugin_init_v1`, `18/18` JS, Python/TS SDKs, `package_release.py --verify-package`) |
| Ubuntu `x64` (GCC / Clang, `TSan`, ELF) & macOS `arm64` (AppleClang, Mach-O) | **Automated in `.github/workflows/ci.yml` & `release.yml`** (CI-configured; unexecuted locally) |
| Rust / Go / C# bindings | **CI-configured** (`cargo`, `go`, `dotnet` absent locally) |
| `z3`, `cvc5`, `tlc`, `cppcheck`, `valgrind`, `docker`, `vcpkg`, `conan` | **Optional external tools** (absent locally; exporters & plugins verified against independent oracles/XML fixtures) |

Full guides: [USER_GUIDE.md](USER_GUIDE.md) · [EMBEDDING_GUIDE.md](EMBEDDING_GUIDE.md) · [PLUGIN_SDK.md](PLUGIN_SDK.md) · [MCP_GUIDE.md](MCP_GUIDE.md) · [BENCHMARKS.md](BENCHMARKS.md) · [VERIFICATION_MATRIX.md](VERIFICATION_MATRIX.md) · [CHANGELOG.md](../CHANGELOG.md).
