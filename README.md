# ReplayFold

**Deterministic causal trace recording, equivalence-preserving folding, fault minimization, formal invariant verification, and replay inspection — embeddable into both greenfield C++20 and huge legacy C/C++ codebases via an ABI-stable C99 SDK.**

*`0.1.0` Release Candidate · [MIT License](LICENSE) · ISO C++20 · ABI-Stable C99 SDK (`53` `rf_*` exports) · Zero Third-Party C++ Runtime Dependencies · Zero Telemetry or External Network Calls*

![ReplayFold Workbench displaying a Bounded Queue invariant violation e3, highlighted backward causal cone e1 to e2 to e3, and verified .rfbundle v1 TLA+ preview](docs/assets/workbench-overview.png)

### Quick Navigation

| Goal | Start Here |
| --- | --- |
| **Try CLI & Workbench in 60s** | [§2 60-Second CLI & Studio Quickstart](#2-60-second-cli--studio-quickstart) · [Interactive Workbench Views](#5-interactive-workbench--classic-case-ab-viewer) |
| **Embed in C/C++ or Legacy Code** | [§3 Installation](#3-installation) · [§4 Embedding Into Your Software](#4-embedding-into-your-software-tracing--fault-replay) · [Legacy Guide](docs/LEGACY_INTEGRATION_GUIDE.md) · [C SDK Spec](docs/C_SDK.md) |
| **Verify Proofs & Formal Exports** | [§6 Bug-to-`.rfbundle` Workflow](#6-end-to-end-workflow-from-legacy-bug-to-verified-rfbundle-proof) · [Formal Model](docs/FORMAL_MODEL.md) · [Benchmarks](docs/BENCHMARKS.md) · [Changelog](CHANGELOG.md) |

---

## 1. Architecture Overview

![ReplayFold End-to-End Deterministic Trace, Proof, and Replay Pipeline](docs/assets/architecture.svg)

Every stage preserves strict determinism, bounded memory/input limits, and honest gap/truncation accounting: no dropped-event gap (`kDiscontinuityGap`) or tainted payload scope can ever be silently certified as `satisfied`.

---

## 2. 60-Second CLI & Studio Quickstart

### Build (Windows MSVC — Verified Locally)

```powershell
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-msvc-release && cmake --build --preset win-msvc-release && ctest --preset win-msvc-release'
```

### Build (Ubuntu/Linux GCC — CI-Configured)

```bash
cmake --preset linux-gcc-release
cmake --build --preset linux-gcc-release
ctest --preset linux-gcc-release
```

### Generate Real Artifacts, Verify, Export & Launch Studio

```powershell
$cli = "D:\ReplayFold\build\win-msvc-release\replayfold.exe"
$dir = Join-Path ([IO.Path]::GetTempPath()) "rf-quickstart"

# 1. Generate realistic bounded-queue & legacy traces + .rfbundle pair + 131k folded trace
python tools\generate_studio_samples.py --cli $cli --out-dir $dir --large-events 131072

# 2. Verify, fold, diff, check invariants, and verify tamper-evident .rfbundle v1 proofs
& $cli verify-cpg "$dir\bounded_queue_fail.rftb" --check-dag
& $cli fold-cpg "$dir\bounded_queue_fail.rftb" --out "$dir\bq_fail.rftf" --mode bit-identical --force
& $cli diff-cpg "$dir\bounded_queue_pass.rftf" "$dir\bounded_queue_fail.rftf"
& $cli check-cpg "$dir\bounded_queue_fail.rftf" --spec "$dir\bounded_queue_spec.json" --enforce-causal-order
& $cli bundle-verify "$dir\bounded_queue_pass.rfbundle" --require-causal-order
& $cli bundle-verify "$dir\bounded_queue_fail.rfbundle" --require-causal-order

# 3. Export formal verification artifacts (TLA+ structural harness + QF_LIA SMT-LIB2 query)
& $cli export-tla "$dir\bounded_queue_fail.rftf" --spec "$dir\bounded_queue_spec.json" --out-dir "$dir\tla" --force
& $cli export-smt "$dir\bounded_queue_fail.rftf" --spec "$dir\bounded_queue_spec.json" --out "$dir\bq.smt2" --force

# 4. Launch the hardened local-only Studio UI (binds strictly to 127.0.0.1)
python tools\studio_server.py --root $dir --cli $cli --port 8787
# Open http://127.0.0.1:8787/ in your browser
```

---

## 3. Installation

### Prebuilt Release Archives

No prebuilt binary archives are checked into Git (`dist/` is gitignored). Build cleanly from source using the commands below, or package a relocatable staging prefix via `cmake --install`.

### CMake Build + Relocatable `cmake --install`

```bash
cmake --preset win-msvc-release   # or win-clang-release / linux-gcc-release
cmake --build --preset win-msvc-release
cmake --install build/win-msvc-release --prefix /path/to/rf-prefix
```

Exported namespaced targets via `find_package(ReplayFold CONFIG REQUIRED)`:
- **`ReplayFold::c_shared`** — ABI-stable C99 shared library (`replayfold_c.dll` / `libreplayfold_c.so` / `libreplayfold_c.dylib`); exports **only** the `53` `rf_*` C symbols.
- **`ReplayFold::c_static`** — static C99 SDK (`RF_STATIC` defined automatically).
- **`ReplayFold::core`** — ISO C++20 core library (folding, Merkle, monitors, causal reduction, and proof bundles).

### Multi-Platform & Package Manager Matrix

| Platform / Channel | Toolchain / Manifest | Verification Status |
| --- | --- | --- |
| Windows x64 (MSVC) | `win-msvc-debug`, `win-msvc-release` (`19.44.35229`) | **Verified locally** (`27/27` CTest, `4/4` installed consumers, `1/1` `FetchContent`, `53/53` DLL exports) |
| Windows x64 (Clang) | `win-clang-debug`, `win-clang-release` presets + local `win-clang-asan-rel`, `win-clang-ubsan-mt` configs (`21.1.8`) | **Verified locally** (`27/27` CTest on all 4 builds, `0` ASan/UBSan errors) |
| Ubuntu/Linux x64 | `linux-gcc-{debug,release}`, `linux-clang-{asan,tsan}`, ELF `sdk/c/src/replayfold_c.map`, `pkg-config` `.pc` | **CI-configured only** in [.github/workflows/ci.yml](.github/workflows/ci.yml) (WSL2 unavailable locally) |
| macOS ARM64/x64 | `macos-clang-{debug,release,asan}`, Mach-O `sdk/c/src/replayfold_c.exp` (`53` `_rf_*` symbols) | **CI-configured only** in [.github/workflows/ci.yml](.github/workflows/ci.yml) |
| `vcpkg` | [vcpkg.json](vcpkg.json) & [packaging/vcpkg/](packaging/vcpkg/) | **Starter manifest only** (`REF`/`SHA512` placeholders; unexecuted locally) |
| `Conan 2` | [packaging/conan/conanfile.py](packaging/conan/conanfile.py) | **Starter recipe only** (unexecuted locally) |

---

## 4. Embedding Into Your Software (Tracing & Fault Replay)

### 4.1 CMake `find_package(ReplayFold CONFIG REQUIRED)`

```cmake
cmake_minimum_required(VERSION 3.24)
project(MyLegacyApp LANGUAGES C CXX)

find_package(ReplayFold CONFIG REQUIRED)

add_executable(my_c_app main.c)
set_target_properties(my_c_app PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(my_c_app PRIVATE ReplayFold::c_shared)
```

Pass `-DCMAKE_PREFIX_PATH=/path/to/rf-prefix` when configuring your application. On Windows, copy `$<TARGET_FILE:ReplayFold::c_shared>` next to your executable (or onto `PATH`).

### 4.2 CMake `FetchContent` Drop-In Subproject

`ReplayFold` guards global options and language standards with `PROJECT_IS_TOP_LEVEL`, so embedding it never pollutes your parent project:

```cmake
include(FetchContent)
FetchContent_Declare(
  ReplayFold
  SOURCE_DIR "/path/to/ReplayFold"   # or GIT_REPOSITORY + pinned commit SHA
)
FetchContent_MakeAvailable(ReplayFold)

target_link_libraries(my_app PRIVATE ReplayFold::c_static)
```

### 4.3 Pure C99 Minimal Example (`replayfold_c.h`)

Every option/descriptor struct starts with `struct_size` and `abi_version` initialized via `RF_INIT_STRUCT`. Zero C++ types or exceptions cross `extern "C"`, and `errno` / `GetLastError()` are preserved across probes.

```c
#include "replayfold/replayfold_c.h"
#include <stdio.h>
#include <string.h>

int main(void) {
  rf_context_options_t copts;
  rf_context_t* ctx = NULL;
  rf_recorder_config_t rcfg;
  rf_recorder_t* rec = NULL;
  rf_monitor_report_t report;
  uint64_t ev_id = 0u;
  const char* state = "{\"size\":1,\"cap\":4,\"enqueued\":1,\"dequeued\":0}";

  RF_INIT_STRUCT(&copts, rf_context_options_t);
  copts.start_active = 0u; /* Ship dormant in production; toggle on demand */
  if (rf_context_create(&copts, &ctx) != RF_OK) return 1;

  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.force_overwrite = 1u;
  if (rf_recorder_open_file(ctx, "app.rftb", &rcfg, &rec) != RF_OK) {
    rf_context_destroy(ctx);
    return 1;
  }

  (void)rf_context_set_active(ctx, 1); /* Hot-toggle ON */
  RF_PROBE_ENTER(ctx, rec, "enqueue");
  RF_PROBE_CHECKPOINT(ctx, rec, "queue_state", state, strlen(state), &ev_id);
  RF_PROBE_EXIT(ctx, rec, "enqueue", ev_id);
  (void)rf_recorder_flush(rec, 0);
  (void)rf_recorder_close(rec); /* Always close child handles before ctx */

  RF_INIT_STRUCT(&report, rf_monitor_report_t);
  (void)rf_monitor_check_trace_file(ctx, "app.rftb", "spec.json", NULL, &report);
  printf("monitor status=%u events=%llu\n",
         (unsigned)report.status, (unsigned long long)report.total_events);

  rf_context_destroy(ctx);
  return 0;
}
```

### 4.4 Legacy C++11–C++23, No-Exceptions/No-RTTI & Compile-Out (`replayfold.hpp`)

Works cleanly with `-std=c++11` through `-std=c++23`, **without exceptions or RTTI** (`-fno-exceptions -fno-rtti` on Clang/GCC, `/EHs-c- /GR-` on MSVC; note that on Windows against MSVC `14.44` STL headers, both `cl` and `clang++` enforce a C++14 STL floor via `/std:c++14` / `-std=c++14`, whereas `-std=c++11` is CI-configured on Linux/macOS). Compile with `-DREPLAYFOLD_DISABLE=1` to eliminate instrumentation probes completely (side effects wrapped in `RF_CPP_PRESERVE` / `RF_EVAL_WITH_PROBE` always execute).

```cpp
#include "replayfold/replayfold.hpp"
#include <cstring>

int process_order(replayfold_sdk::Context& ctx, replayfold_sdk::Recorder& rec, int qty) {
  /* Single relaxed atomic load when dormant; compiles to ((void)0) if REPLAYFOLD_DISABLE=1 */
  (void)ctx;
  (void)rec;
  RF_CPP_PROBE_OP(ctx, rec, "process_order");
  const int result = RF_CPP_PRESERVE(qty * 2);
  const char* state = "{\"size\":1,\"cap\":4}";
  (void)state;
  RF_CPP_PROBE_CHECKPOINT(ctx, rec, "after_order", state, std::strlen(state), NULL);
  return result;
}
```

### 4.5 Non-Invasive Legacy Shims (`legacy_shims.h`)

Wrap OS time, PRNG, yield, or I/O sites one line at a time without refactoring legacy internals. When dormant or compiled out, calls fall through to host OS APIs while preserving `errno` / `GetLastError()`:

```c
#include "replayfold/legacy_shims.h"

uint64_t now_ns = rf_shim_time_ns(ctx);              /* Calls rf_seams_t.clock_now_ns when active */
uint64_t r      = rf_shim_rand_u64(ctx, &rng_state); /* Calls rf_seams_t.entropy_next_u64 */
rf_shim_yield(ctx, 42u);                             /* Deterministic yield hook site */
rf_shim_io_event(ctx, "write", fd, buf, len, rc);    /* Non-invasive I/O record hook */
```

For isolated optional link-time or compiler-assisted hooking, see [examples/legacy_interposition/](examples/legacy_interposition/) (`win_hook_table.c`, `posix_wrap_bridge.c`, and `finstrument_bridge.c`). On POSIX, define `-D_POSIX_C_SOURCE=200809L` before the first include of `legacy_shims.h`.

---

## 5. Interactive Workbench & Classic Case A/B Viewer

The zero-dependency dock-based Workbench IDE (`workbench/`, served strictly over `127.0.0.1` by `tools/studio_server.py`) ships with 4 layout presets (*Fault Debugging*, *Distributed Services*, *Formal Verification*, *Compact*), a 9-menu Application Menu Bar with a **dynamic `Plugins` menu** populated strictly from installed `plugin.json` manifests, a `Ctrl+Shift+P` Command Palette, color-blind-safe semantic status badges (`✓ SATISFIED`, `✕ VIOLATED`, `▲ INCONCLUSIVE_DUE_TO_GAP`, `◆ CONFLICT`), HiDPI Canvas 2D causal DAG / swimlane rendering with critically damped spring physics and Reduced Motion support, a read-only Git panel, a default-disabled token-authenticated integrated Terminal (`--enable-terminal`), Dark/Light themes (`t`), and `?` Keyboard Shortcuts & Visual Legend.

| Welcome Hero & Symmetrical Sample Launcher | 4-Service Exchange Topology & Native C99 Protocol Decoder |
| :---: | :---: |
| ![ReplayFold Workbench welcome hero with origami brand mark, Minkowski light-cone backdrop, and real sample workspaces](docs/assets/workbench-welcome.png) | ![ReplayFold Workbench showing 4-service distributed exchange topology, cross-service packets, full 34-event causal cone, and native C99 protocol-decoder output](docs/assets/workbench-distributed.png) |

| Git Commit Correlation, Plugins & Authenticated Terminal | Wrapped 24/7 Flight-Recorder Dump & Trigger Beacon |
| :---: | :---: |
| ![ReplayFold Workbench showing read-only Git commit correlation, distributed topology, declarative plugin tab, and token-authenticated integrated terminal](docs/assets/workbench-plugins-terminal.png) | ![ReplayFold Workbench showing a wrapped Flight-Recorder dump with WINDOW WRAPPED hazard banner, latency_spike trigger beacon, time-travel scrubber, and baseline state watch chips](docs/assets/workbench-flight-recorder.png) |

| Counterfactual "What-If" Split Lens (`VIOLATED` → `SATISFIED`) | PCT Chaos Explorer, `.rfspec` Studio & CI Gate |
| :---: | :---: |
| ![ReplayFold Workbench What-If split lens comparing ORIGINAL violated trace against COUNTERFACTUAL satisfied branch with Merkle divergence at step 2](docs/assets/workbench-counterfactual.png) | ![ReplayFold Workbench CI regression gate displaying p50 and p99 latency delta bars and pass-vs-fail Merkle comparison](docs/assets/workbench-gate.png) |

A self-contained offline HTML report for the classic discrete-event failure case studies (`retry` Case A and `dispatch` Case B) is also generated reproducibly at [docs/index.html](docs/index.html) (`file://`, zero external assets or fetches):

```powershell
& $cli generate --case retry --seed 17 --events 512 --out "$dir\retry512.jsonl" --force
& $cli reduce "$dir\retry512.jsonl" --strategy ddmin --out "$dir\retry4.jsonl" --verification-out "$dir\retry4.verif.json" --force
& $cli compare "examples\dispatch-golden.jsonl" --out "$dir\dispatch-compare.json" --force
```

---

## 6. End-to-End Workflow: From Legacy Bug to Verified `.rfbundle` Proof

1. **Instrument minimally & deploy dormant:** Embed `replayfold_c.h` / `replayfold.hpp` with `start_active = 0` (`~0.164 ns` Clang / `~1.088 ns` MSVC hot-toggle check).
2. **Capture on trigger:** Call `rf_context_set_active(ctx, 1)` to emit an append-only `RFTB` v1 trace via lock-free per-thread SPSC ring buffers (`kDropWithMarker` ensures drops emit explicit gap records).
3. **Detect invariant violations:** Run `replayfold check-cpg trace.rftb --spec spec.json --enforce-causal-order` (or online `MonitorEngine`). Any dropped-event gap prevents false `satisfied` certification (`inconclusive_due_to_gap`, exit `3`).
4. **Fold & minimize causally:** Run `fold-cpg` for `RFTF` v1 storage/diffing and `ReduceCausalTraceIndices` (or `reduce` on discrete-event JSONL traces) to isolate a causally-closed failing slice.
5. **Replay deterministically & export proofs:** Replay via `rf_replay_open_file` / `replay`, package trace + spec hash + RFC 6962 root + domain-`0x08` binding + optional TLA+/SMT-LIB2 exports with `bundle-create`, and verify with `bundle-verify --require-causal-order`.
6. **Inspect in Studio:** Launch `python tools/studio_server.py --root <dir> --cli <replayfold>` to inspect folded swimlanes, backward causal cones, Merkle diffs, seam payloads, and embedded TLA+/SMT previews.

---

## 7. Measured Performance Highlights

Copied verbatim from [docs/BENCHMARKS.md](docs/BENCHMARKS.md) (raw artifacts: [m8_raw_msvc.json](docs/benchmarks/m8_raw_msvc.json), [m8_raw_clang.json](docs/benchmarks/m8_raw_clang.json)). Measured on Windows 11 `x64`, 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs), MSVC `19.44` (`/O2 /Ob2 /DNDEBUG`) and Clang `21.1.8` (`-O3 -DNDEBUG`), Git SHA `ff17d55` (`dirty=false`).

| Metric | MSVC Release (`m8-msvc-rel`) | Clang Release (`m8-clang-rel`) |
| --- | ---: | ---: |
| Hot-path native baseline (p50 `ns/op`) | `0.557` | `0.164` |
| Hot-path runtime-disabled hot-toggle (p50 `ns/op`) | `1.088` | `0.164` |
| Hot-path active C99 `rf_recorder_record_op` (p50 `ns/op`, `300,000` deliv / `0` drop) | `515.075` | `393.750` |
| Hot-path active C++ `Recorder::RecordOp` (p50 `ns/op`, `300,000` deliv / `0` drop) | `503.560` | `406.850` |
| `16`-thread `NullSink` recording (p50 `ev/s`, `4,000,000` deliv / `0` drop) | `5,374,595.898` | `7,386,724.579` |
| `1M` `tight_loop` fold (`70,078,268 B` → `67,530 B`) | `1037.735x` (`2848.507 ms`) | `1037.735x` (`2714.222 ms`) |
| `1M` `rpc_messaging` fold (`79,765,768 B` → `1,414,718 B`) | `56.383x` (`2511.575 ms`) | `56.383x` (`2478.209 ms`) |
| `1M` `concurrent_sm` fold (`89,936,964 B` → `51,560,874 B`) | `1.744x` (`4705.944 ms`) | `1.744x` (`4725.274 ms`) |
| Sublinear Merkle `Diff` on `1M` (`1` mutated event, `47` comps / `24` pruned) | `9.236–10.706 ms` p50 | `8.522–10.143 ms` p50 |
| Causal reduction (`1,024 → 6`, `7` evals, `causal_one_minimal=true`) | `0.216 ms` p50 | `0.214 ms` p50 |
| Monitor throughput (`100k` bounded-queue events, p50 `ev/s`) | `524,717.059` | `586,405.364` |
| `.rfbundle` v1 verify (`1k` ev, `recheck=true`, p50 `ms`) | `7.931` | `7.439` |
| Cold CLI `studio-summary` (`131,072` ev / `1,000,000` ev, p50 `ms`) | `161.207` / `1821.464` | `158.017` / `1793.291` |

See [docs/BENCHMARKS.md](docs/BENCHMARKS.md) for full `p50 / p95 / p99 / IQR / min / max` tables, warmup disclosures, and `100 ns` timer quantization notes. Prior reducer strategy benchmarks (`probdd` / `wprobdd` / `1M --stream`) remain in [docs/benchmarks/RESULTS.md](docs/benchmarks/RESULTS.md).

---

## 8. Formal Guarantees & Explicit Non-Guarantees

| ReplayFold **Guarantees** | ReplayFold **Does NOT Guarantee** |
| --- | --- |
| Bit-identical unfolding for `RFTF` v1 `FoldMode::kBitIdentical` (`unfold(fold(T)) == T`) | Arbitrary native OS thread/kernel-level replay outside explicit seams |
| Tamper-evident CRC32C framing + RFC 6962 odd-promotion Merkle roots + domain-`0x08` `.rfbundle` binding | Certification across unrecorded external side effects (network, GPU, raw hardware) |
| Honest 3-valued verdicts: never certifies `satisfied` across a `kDiscontinuityGap` or tainted scope | Global shortest trace length (verified reduction guarantees causal/1-minimality, not global optimum) |
| Strict ISO C99 ABI v1.2 (`struct_size`/`abi_version`, zero exceptions/STL crossing `extern "C"`, `53` `rf_*` exports) | Custom-allocator control over internal C++20 core containers outside steady-state hot paths |
| `errno` & `GetLastError()` preservation and zero non-trivial globals in `replayfold_c.cpp` | Async-signal safety for recording, monitor, replay, or bundle APIs (only toggles/version are safe) |
| Zero `innerHTML` / external CDN deps in Studio; strict `127.0.0.1` binding + CSP + path/symlink guards | Automated execution of external `z3`/`cvc5`/`tlc` solvers (unavailable locally; exporters validated via Python oracle) |

---

## 9. Documentation Index

| Guide | Purpose |
| --- | --- |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) · [docs/REQUIREMENTS.md](docs/REQUIREMENTS.md) | 1-page monorepo layout, module dependency diagram, and concise requirements baseline |
| [docs/LEGACY_INTEGRATION_GUIDE.md](docs/LEGACY_INTEGRATION_GUIDE.md) | Phased rollout playbook for embedding ReplayFold in huge legacy C/C++ codebases |
| [docs/FORMAL_MODEL.md](docs/FORMAL_MODEL.md) | Concise math/contract summary: CPG, clocks, folding, Merkle, monitors, causal reduction & TLA+/SMT |
| [docs/C_SDK.md](docs/C_SDK.md) | Authoritative C99 ABI v1.0, C++11–23 wrapper, host-safety, and interposition specification |
| [docs/FORMAL_VALIDATION.md](docs/FORMAL_VALIDATION.md) | Authoritative monitor rules, TLA+/SMT-LIB2 exporters, and `.rfbundle` v1 wire spec |
| [docs/CAUSAL_TRACE.md](docs/CAUSAL_TRACE.md) | `RFTB` v1 binary wire format, Vector/ITC clocks, and SPSC lock-free recorder |
| [docs/FOLDING.md](docs/FOLDING.md) | `RFTF` v1 hierarchical folding, RFC 6962 Merkle store, and causal reducer |
| [docs/BENCHMARKS.md](docs/BENCHMARKS.md) | Controlled Milestone 8 MSVC & Clang Release benchmarks and raw JSON artifacts |
| [docs/VERIFICATION_MATRIX.md](docs/VERIFICATION_MATRIX.md) | Traceability matrix mapping specification requirements to code, tests, and observed verdicts |
| [docs/ENGINEERING_PROCESS.md](docs/ENGINEERING_PROCESS.md) | Multi-agent workflow, read-only audits, fuzzing/oracle methodology & platform honesty |
| [docs/STATUS.md](docs/STATUS.md) | Persistent milestone ledger, commit log, and unverified external targets |
| [examples/legacy_integration/](examples/legacy_integration/) | End-to-end legacy C99 + C++11 no-exc/no-RTTI testbed with fault capture, replay & `.rfbundle` |
| [docs/DESIGN.md](docs/DESIGN.md) · [docs/TRACE.md](docs/TRACE.md) · [docs/LIMITATIONS.md](docs/LIMITATIONS.md) · [docs/RESEARCH.md](docs/RESEARCH.md) | Discrete-event Case A/B contracts, JSONL v1 format, limits, and literature survey |
| [LICENSE](LICENSE) · [CHANGELOG.md](CHANGELOG.md) · [CONTRIBUTING.md](CONTRIBUTING.md) · [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) · [SECURITY.md](SECURITY.md) · [AI_USAGE.md](AI_USAGE.md) | License, changelog, contributor guide, CoC, security reporting & AI transparency |
