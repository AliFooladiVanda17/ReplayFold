# ReplayFold Architecture (`v1.0.0`)

ReplayFold is a deterministic causal trace recording, equivalence-preserving folding, fault minimization, formal invariant monitoring, distributed tracing, and replay inspection platform with **zero third-party C++ runtime dependencies**. See [REQUIREMENTS.md](REQUIREMENTS.md) for guarantees and [STATUS.md](STATUS.md) for verified milestone evidence.

## Repository Layout

| Directory | Role | Status |
| --- | --- | --- |
| `core/` (`include/replayfold/`, `src/`) | ISO C++20 engine (`ReplayFold::core`): JSONL v1, Case A/B, Vector/ITC clocks, `RFTB` v1 codec, lock-free SPSC recorder, `RFTF` v1 folding, RFC 6962 Merkle store, causal `ddmin`, 3-valued monitors, `.rfspec` DSL, PCT `chaos_explore`, `otel_interop`, `ci_gate`, `solver_prove`, `shm_ring`, `stitch`, `flight_recorder`, `time_travel`, `proof_bundle`, PAL & `safe_io` | Active (`v1.0.0`) |
| `sdk/` (`c/`, `cpp/`, `shims/`) | ABI-stable C99 SDK v1.2 (`ReplayFold::c_shared` / `ReplayFold::c_static`, `53` `rf_*` exports), C++11–23 no-exc/no-RTTI wrapper, `legacy_shims.h`, ELF `.map` & Mach-O `.exp` filters | Active (`v1.0.0`) |
| `cli/` | `replayfold` CLI (`main.cpp`), `replayfold-agent` SHM/Flight-Recorder collector (`agent_main.cpp`), and bounded JSON query endpoints (`studio_query.{hpp,cpp}`) | Active (`v1.0.0`) |
| `bindings/` | Multi-language SDKs over `replayfold_c` v1.2: `python/` & `typescript/` (locally verified), `rust/`, `go/`, `dotnet/` (CI-configured) | Active (`v1.0.0`) |
| `mcp/` | Zero-dependency spec-compliant MCP server (`replayfold-mcp`, `stdio` + loopback Streamable HTTP, `19` tools, `4` prompts, `2` resources) | Active (`v1.0.0`) |
| `plugins/` | Versioned C99 ABI (`sdk/rf_plugin_v1.h`, `rf_plugin_init_v1`) + JSON-RPC out-of-process host + 5 official plugins (`cppcheck`, `valgrind`, `system-telemetry`, `filesystem-trace`, `protocol-decoder`) | Active (`v1.0.0`) |
| `workbench/` | Zero-dependency dockable Canvas 2D Workbench IDE (4 presets, dynamic `Plugins` menu, Git, opt-in terminal/counterfactual, Chaos/`.rfspec`/CI Gate) | Active (`v1.0.0`) |
| `web/` & `tools/` | Unified Graphite Dark / Porcelain Light offline Case A/B viewer (`web/viewer.*`, `tools/view.html`, `tools/report.py`, `docs/index.html`), hardened `127.0.0.1` Studio server (`tools/studio_server.py`), sample generator | Active (`v1.0.0`) |
| `examples/` | Legacy C99+C++11 integration testbed, optional interposition bridges, 4-process synthetic distributed exchange (`distributed_exchange/`), specs & fixtures | Active (`v1.0.0`) |
| `tests/` | `27` CTest executables (incl. fuzz corpus, chaos stress, M12–M18 suites), `86` Python tests/oracles, `18` Workbench JS tests, out-of-tree consumer checks | Active (`v1.0.0`) |
| `benchmarks/` | Controlled Release benchmark harness (`m8_bench.cpp`, `shm_bench.cpp`, `run_m8_benchmarks.py`) | Active (`v1.0.0`) |
| `packaging/` & `scripts/` | CMake config & `pkg-config` templates, starter `vcpkg`/`conan` recipes, `Containerfile`, deterministic `scripts/package_release.py` | Active / starter |

## Module Dependencies

```mermaid
flowchart TD
  App["App / Service (C99, C++11+, Python, TS, Rust, Go, C#)"] --> Bindings["bindings/ & sdk/shims & sdk/cpp"]
  Bindings --> SDK_C["sdk/c (replayfold_c.h · ABI v1.2 · 53 rf_* exports)"]
  SDK_C --> Core["core (ReplayFold::core · ISO C++20)"]
  CLI["cli (replayfold + replayfold-agent + studio_query)"] --> Core
  Server["tools/studio_server.py (127.0.0.1)"] --> CLI
  Workbench["workbench (Dockable Canvas2D IDE)"] --> Server
  MCP["mcp (replayfold-mcp · 19 tools)"] --> CLI
  Plugins["plugins/ (5 official: C99 ABI + JSON-RPC)"] --> SDK_C
  Plugins -. "plugin list / run" .-> CLI
  Packager["scripts/package_release.py"] --> Packaging["packaging/ (CMake/pc/vcpkg/Conan/Containerfile)"]
```

## Core Design Invariants

1. **Strict layering:** Public headers under `core/include/replayfold/` and `sdk/*/include/replayfold/` never expose `pal.hpp`, `safe_io.hpp`, `<windows.h>` macros, or STL types across `extern "C"`.
2. **Determinism & 64-bit precision:** Immutable `uint64_t` source IDs serialize as canonical decimal strings across JSON/JS boundaries; generators use `SplitMix64` and persist faults inside traces.
3. **Three-way oracle separation:** Policy (`faulty`/`fixed`), independent observer/monitor, and generic reducers never share mutable verdict state ([ADR-0002](ADR/0002-oracle-separation-and-failure-identity.md)).
4. **Honest gap & taint semantics:** Ring drops, wrapped Flight-Recorder windows, orphan OTLP parents, and lossy folds emit explicit markers and forbid false `SATISFIED` certification.
5. **Safe untrusted I/O:** Strict bounds before allocation, zero UB on corrupt/truncated inputs, symlink/reparse rejection, atomic writes, and `shell=false` bounded subprocesses.
