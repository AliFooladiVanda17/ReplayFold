# ReplayFold Architecture

ReplayFold is a deterministic causal trace recording, equivalence-preserving folding, fault minimization, formal invariant monitoring, and replay inspection platform with **zero third-party C++ runtime dependencies**. See [REQUIREMENTS.md](REQUIREMENTS.md) for formal guarantees and [STATUS.md](STATUS.md) for verified milestone evidence.

## Repository Layout

| Directory | Role | Status |
| --- | --- | --- |
| `core/` (`include/replayfold/`, `src/`) | ISO C++20 engine (`ReplayFold::core`): JSONL v1, Case A/B simulation, Vector/ITC clocks, `RFTB` v1 binary codec, lock-free SPSC recorder, `RFTF` v1 folding, RFC 6962 Merkle store, causal HDD `ddmin`, 3-valued monitors, TLA+/SMT-LIB2 exporters, `.rfbundle` v1 proofs, PAL & `safe_io` | Active (`v0.1.0`) |
| `sdk/` (`c/`, `cpp/`, `shims/`) | ABI-stable C99 SDK (`ReplayFold::c_shared` / `ReplayFold::c_static`, `38` `rf_*` exports), C++11–23 no-exc/no-RTTI header wrapper, drop-in `legacy_shims.h`, ELF `.map` & Mach-O `.exp` export filters | Active (`v0.1.0`) |
| `cli/` | `replayfold` CLI (`main.cpp`) and bounded JSON query commands (`studio_query.{hpp,cpp}`) | Active (`v0.1.0`) |
| `workbench/` | Zero-dependency Canvas2D interactive Studio UI (upcoming dockable Workbench) | Active (`v0.1.0`) |
| `web/` & `tools/` | Classic offline Case A/B viewer (`web/viewer.*`, `tools/report.py`, `tools/view.html`), loopback `127.0.0.1` Studio server (`tools/studio_server.py`), sample generator, optional mock AI adapter | Active (`v0.1.0`) |
| `examples/` | Legacy C99 + C++11 integration testbed, optional interposition bridges, bounded-queue spec, cross-OS golden hashes, JSONL fixtures | Active (`v0.1.0`) |
| `tests/` | C++20/C99/C++11 CTest suite, `558`-input fuzz corpus & libFuzzer targets, chaos stress, Python oracles, Node Studio tests, out-of-tree `consumer_cmake` & `consumer_fetchcontent` | Active (`v0.1.0`) |
| `benchmarks/` | Controlled Release harness (`m8_bench.cpp`, `run_m8_benchmarks.py`) and prior reducer benchmark scripts | Active (`v0.1.0`) |
| `packaging/` | CMake config & `pkg-config` templates (`cmake/`), starter `vcpkg/` port, starter `conan/conanfile.py`, Linux `Containerfile` | Templates / starter |
| `scripts/` | Cross-platform deterministic release packager and verifier (`package_release.py`) | Active (`v0.1.0`) |
| `schemas/` & `docs/` | JSON Schemas (`*.v1.schema.json`), ADRs (`0001–0006`), wire specs, benchmarks, verification matrix & assets | Active (`v0.1.0`) |
| `plugins/`, `bindings/`, `mcp/` | Reserved extension boundaries (Plugin SDK, multi-language C ABI bindings, local MCP server) | Placeholder |

## Module Dependencies

```mermaid
flowchart TD
  App["Host C/C++ or Legacy App"] --> SDK_Shims["sdk/shims (legacy_shims.h)"]
  App --> SDK_CPP["sdk/cpp (replayfold.hpp)"]
  SDK_Shims --> SDK_C["sdk/c (replayfold_c.h / 38 rf_* exports)"]
  SDK_CPP --> SDK_C
  SDK_C --> Core["core (ReplayFold::core, ISO C++20)"]
  CLI["cli (replayfold + studio_query)"] --> Core
  Server["tools/studio_server.py (127.0.0.1 only)"] --> CLI
  Workbench["workbench (Canvas2D Studio UI)"] --> Server
  Plugins["plugins (planned)"] -. "C ABI only" .-> SDK_C
  Bindings["bindings (planned)"] -. "C ABI only" .-> SDK_C
  MCP["mcp (planned)"] -. "bounded read-only CLI" .-> CLI
  Packager["scripts/package_release.py"] --> Packaging["packaging/ (CMake/pc/vcpkg/Conan/Containerfile)"]
```

## Core Design Invariants

1. **Strict layering:** Public headers under `core/include/replayfold/` and `sdk/*/include/replayfold/` never expose `core/src/pal.hpp`, `core/src/safe_io.hpp`, `<windows.h>` macros, or STL types across `extern "C"`. Installed headers flatten cleanly to `${CMAKE_INSTALL_INCLUDEDIR}/replayfold/`.
2. **Determinism & 64-bit precision:** Events carry immutable `uint64_t` source IDs serialized as canonical decimal strings across JSON/JS boundaries. Generators use `SplitMix64` and persist all faults inside traces; replay never consumes ambient randomness or wall clocks.
3. **Three-way oracle separation:** Runtime policy (`faulty`/`fixed`), independent observer/monitor state, and generic reducers (`core/src/reduce.hpp`, `causal_reduce.cpp`) never share mutable verdict state ([ADR-0002](ADR/0002-oracle-separation-and-failure-identity.md)).
4. **Honest gap & taint semantics:** Lock-free SPSC ring drops emit explicit `kDiscontinuityGap` markers; lossy folds set mandatory header flags; `MonitorEngine` never returns `kSatisfied` across missing evidence (`kInconclusiveDueToGap` instead).
5. **Safe untrusted I/O:** Every binary/JSON decoder enforces strict bounds before allocating and guarantees zero UB on truncated/corrupt inputs. File operations in `core/src/safe_io.cpp` reject symlinks/reparse points and write atomically.

## Deep-Dive References

- Wire formats & models: [DESIGN.md](DESIGN.md) · [TRACE.md](TRACE.md) · [CAUSAL_TRACE.md](CAUSAL_TRACE.md) · [FOLDING.md](FOLDING.md) · [FORMAL_VALIDATION.md](FORMAL_VALIDATION.md) · [FORMAL_MODEL.md](FORMAL_MODEL.md)
- SDK & legacy adoption: [C_SDK.md](C_SDK.md) · [LEGACY_INTEGRATION_GUIDE.md](LEGACY_INTEGRATION_GUIDE.md)
- Algorithms, benchmarks & decisions: [ALGORITHMS.md](ALGORITHMS.md) · [BENCHMARKS.md](BENCHMARKS.md) · [ADR/](ADR/)
