<p align="center">
  <img src="docs/assets/replayfold-mark.svg" alt="ReplayFold logo" width="60" height="60">
</p>

<h1 align="center">ReplayFold</h1>

<p align="center">
  <strong>Deterministic causal trace recording, lossless folding, fault minimization, distributed SHM flight recording, formal invariant verification, and replay inspection — in one zero-dependency platform.</strong>
</p>

<p align="center">
  <code>v1.0.0</code> · <a href="LICENSE">MIT License</a> · ISO C++20 · C99 ABI v1.2 (<code>53</code> <code>rf_*</code> exports) · 5 Bindings · 19 MCP Tools · 5 Official Plugins · Zero Telemetry
</p>

![ReplayFold Workbench displaying a Bounded Queue invariant violation e3, highlighted backward causal cone, time-travel scrubber, and verified .rfbundle v1 TLA+ preview](docs/assets/workbench-overview.png)

![ReplayFold v1.0.0 End-to-End Deterministic Trace, Proof, and Replay Pipeline](docs/assets/architecture.svg)

---

## 1. Install (60 Seconds)

### Prebuilt Release Archive (verify SHA-256)

```powershell
# Windows x64 (PowerShell)
Get-FileHash replayfold-1.0.0-windows-x64.zip -Algorithm SHA256
Expand-Archive replayfold-1.0.0-windows-x64.zip -DestinationPath .
```

```bash
# Ubuntu Linux / macOS
sha256sum -c --ignore-missing SHA256SUMS.txt     # Linux (macOS: shasum -a 256 -c)
tar -xzf replayfold-1.0.0-linux-x64.tar.gz       # or: replayfold-1.0.0-macos-arm64.tar.gz
```

### Build From Source + Relocatable `cmake --install`

```powershell
# Windows x64 (MSVC — verified locally)
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-msvc-release && cmake --build --preset win-msvc-release && ctest --preset win-msvc-release && cmake --install build\win-msvc-release --prefix build\stage'
```

```bash
# Ubuntu/Linux GCC (CI-configured)
cmake --preset linux-gcc-release && cmake --build --preset linux-gcc-release && ctest --preset linux-gcc-release
cmake --install build/linux-gcc-release --prefix /opt/replayfold
```

Or drop ReplayFold in via `FetchContent` (`PROJECT_IS_TOP_LEVEL` guards keep parent flags untouched):

```cmake
include(FetchContent)
FetchContent_Declare(ReplayFold SOURCE_DIR "/path/to/ReplayFold") # or GIT_REPOSITORY + commit SHA
FetchContent_MakeAvailable(ReplayFold)
target_link_libraries(my_app PRIVATE ReplayFold::c_shared) # or ReplayFold::c_static / ReplayFold::core
```

| Platform / Channel | Toolchain | Verification Status |
| --- | --- | --- |
| Windows x64 | MSVC `19.44`, Clang `21.1.8` (`ASan`/`UBSan`) | **Verified locally** (`27/27` CTest, `53/53` `rf_*`, `1/1` `rf_plugin_init_v1`) |
| Ubuntu Linux x64 | GCC, Clang (`ASan`/`TSan`), ELF `.map`, `pkg-config` | **CI-configured** ([ci.yml](.github/workflows/ci.yml), [release.yml](.github/workflows/release.yml)) |
| macOS arm64/x64 | AppleClang, Mach-O `.exp` | **CI-configured** ([ci.yml](.github/workflows/ci.yml), [release.yml](.github/workflows/release.yml)) |
| `vcpkg` / `Conan 2` / Docker | [vcpkg.json](vcpkg.json), [conanfile.py](packaging/conan/conanfile.py), [Containerfile](packaging/Containerfile) | **Starter manifests** (unexecuted locally) |

---

## 2. Quickstart (CLI, Workbench IDE & MCP Agent)

### CLI: Verify, Explore, Prove & Gate

```powershell
$cli = ".\build\win-msvc-release\replayfold.exe"
$dir = Join-Path ([IO.Path]::GetTempPath()) "rf-quickstart"

python tools\generate_studio_samples.py --cli $cli --out-dir $dir --large-events 131072
& $cli verify-cpg "$dir\bounded_queue_fail.rftb" --check-dag
& $cli explore --workload bounded_queue --seeds 1..40 --reorder-pct 25 --drop-pct 0 --out-dir "$dir\chaos" --force
& $cli gate "$dir\bounded_queue_pass.rftf" "$dir\bounded_queue_fail.rftf" --spec "$dir\bounded_queue.rfspec" --max-diff-segments 0
& $cli bundle-verify "$dir\bounded_queue_fail.rfbundle" --require-causal-order
```

### Workbench IDE (127.0.0.1 Only, Zero CDN)

```powershell
python tools\studio_server.py --root $dir --cli $cli --port 8787
# Open http://127.0.0.1:8787/  (Ctrl+Shift+P palette · ? shortcuts · t Dark/Light)
```

For the zero-server Case A/B static report, open [docs/index.html](docs/index.html) offline via `file://`.

### MCP Server for AI Coding Agents (19 Tools, Read-Only Default)

```json
{
  "mcpServers": {
    "replayfold": {
      "command": "python",
      "args": ["mcp/replayfold_mcp.py", "--root", "/path/to/traces", "--cli", "/path/to/replayfold"]
    }
  }
}
```

Add `--allow-exec` or `--allow-write` only when you explicitly want counterfactual/minimization/export mutation tools enabled. See [docs/MCP_GUIDE.md](docs/MCP_GUIDE.md).

---

## 3. Embed Into Any Project or Language

### C99 (`replayfold_c.h`, ABI v1.2 — `53` pure `rf_*` exports)

```c
#include "replayfold/replayfold_c.h"
#include <string.h>

rf_context_options_t copts;
rf_context_t* ctx = NULL;
RF_INIT_STRUCT(&copts, rf_context_options_t);
copts.start_active = 0u; /* Ship dormant; toggle on live during incidents */
rf_context_create(&copts, &ctx);

rf_recorder_config_t rcfg;
rf_recorder_t* rec = NULL;
RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
rcfg.force_overwrite = 1u;
rf_recorder_open_file(ctx, "app.rftb", &rcfg, &rec);

rf_context_set_active(ctx, 1);
RF_PROBE_ENTER(ctx, rec, "enqueue");
RF_PROBE_CHECKPOINT(ctx, rec, "queue_state", "{\"size\":1,\"cap\":4}", 18u, NULL);
rf_recorder_flush(rec, 0);
rf_recorder_close(rec);
rf_context_destroy(ctx);
```

### Legacy C++11–23 (`replayfold.hpp`, `-fno-exceptions -fno-rtti`, `REPLAYFOLD_DISABLE=1`)

```cpp
#include "replayfold/replayfold.hpp"

int process_order(replayfold_sdk::Context& ctx, replayfold_sdk::Recorder& rec, int qty) {
  RF_CPP_PROBE_OP(ctx, rec, "process_order");     // Compiles to ((void)0) with -DREPLAYFOLD_DISABLE=1
  const int out = RF_CPP_PRESERVE(qty * 2);       // Side effects always execute even when disabled
  RF_CPP_PROBE_CHECKPOINT(ctx, rec, "after", "{\"size\":1,\"cap\":4}", 18u, NULL);
  return out;
}
```

### 24/7 SHM Flight Recorder (Distributed Trading & Microservices)

Publish lock-free to local shared memory (`rf_shm_create` / `rf_shm_publish`, propagating `rf_trace_ctx_t` via `wire32` or W3C `traceparent`/`tracestate`) with zero disk I/O or mutex contention on the hot path:

```powershell
.\build\win-msvc-release\replayfold-agent.exe --flight-recorder `
  --window-events 4096 --window-bytes 4194304 --post-trigger-events 64 `
  --trigger-latency-us 500 --ring matching_core --out-dir .\flight_out
```

Triggers on invariant violation, hop latency spike, `rf_shm_trigger_dump()`, or `replayfold trigger --ring matching_core` — emitting an unforgeable `kWindowWrapped` gap prefix if history rolled over.

### Python, TypeScript, Rust, Go & C# (`bindings/`)

```python
import replayfold as rf
with rf.Context(start_active=True) as ctx, rf.Recorder(ctx, "py.rftb") as rec:
    with rec.span("order_submit"):
        tctx = rf.TraceContext(trace_id_lo=1, origin_node_id=1001, origin_event_id=1, hlc_ns=100)
        wire32 = rf.encode_binary_header(tctx)
```

```js
import { encodeBinaryHeader, formatW3cHeaders, withTraceContext } from "./bindings/typescript/src/index.js";
const ctx = { traceIdHi: 0n, traceIdLo: 1n, originNodeId: 1001n, originEventId: 1n, hlcNs: 100n };
const { traceparent, tracestate } = formatW3cHeaders(ctx);
const wire32 = encodeBinaryHeader(ctx);
```

Python (`2/2` SDK + polyglot E2E) and TypeScript (`6/6` SDK + polyglot E2E) are verified locally; idiomatic **Rust** ([bindings/rust/](bindings/rust/)), **Go** ([bindings/go/](bindings/go/)), and **C# / .NET** ([bindings/dotnet/](bindings/dotnet/)) bindings are CI-configured. See [docs/EMBEDDING_GUIDE.md](docs/EMBEDDING_GUIDE.md).

---

## 4. Prove Correctness, Hunt Heisenbugs & Replay Faults

- **Declarative `.rfspec` DSL:** Write `invariant`, `always`, `contract pre/post`, `eventually_within`, `precedes`, `since`, `monotonic`, `conservation`, `fifo`, and `linearizable` rules with `line:col` errors and honest 3-valued verdicts (`SATISFIED`, `VIOLATED`, `INCONCLUSIVE_DUE_TO_GAP`).
- **PCT Chaos Exploration (`replayfold explore`):** Systematically explores seeded schedules with reorder/drop/dup/skew faults, minimizes counterexamples via causal `ddmin`, and outputs a self-contained failing `.rfbundle` + reproducible seed report.
- **Counterfactual "What-If" Replay & Time-Travel:** Step forward/backward (`replayfold step`) and patch seams (`drop`, `duplicate`, `delay_skew_ms`, `inject_error`, `override_rng`, `mutate_payload`) via `replayfold counterfactual` with RFC 6962 Merkle diffs.
- **CI Regression Gate & Observability Interop:** Fail-closed `replayfold gate` enforces invariant, Merkle-diff, and p99 latency budgets; `export-trace`/`import-trace` interoperate with Perfetto/Chrome Trace and OTLP JSON (flagging orphan/cycle parents with explicit gap markers); `replayfold prove` safely runs local `z3`/`cvc5`/`tlc` or honestly reports `SOLVER_UNAVAILABLE`.

| 4-Service Distributed Exchange & Native C99 Decoder | Wrapped 24/7 Flight-Recorder Dump & Trigger Beacon |
| :---: | :---: |
| ![ReplayFold Workbench 4-service exchange topology and native C99 protocol-decoder output](docs/assets/workbench-distributed.png) | ![ReplayFold Workbench wrapped Flight-Recorder dump with hazard banner and trigger beacon](docs/assets/workbench-flight-recorder.png) |

| Counterfactual "What-If" Split Lens (`VIOLATED` → `SATISFIED`) | CI Regression Gate & `.rfspec` Studio |
| :---: | :---: |
| ![ReplayFold Workbench What-If split lens comparing violated and satisfied counterfactual branches](docs/assets/workbench-counterfactual.png) | ![ReplayFold Workbench CI regression gate showing latency delta bars and .rfspec syntax gutter](docs/assets/workbench-gate.png) |

---

## 5. Extend With Plugins

ReplayFold discovers versioned C99 ABI plugins (single export `rf_plugin_init_v1`) and crash-isolated JSON-RPC 2.0 plugins with deny-by-default capabilities. A minimal `plugin.json` menu contribution:

```json
{
  "id": "io.replayfold.protocol-decoder",
  "version": "1.0.0", "api_version": 1, "runtime": "native_c_abi",
  "capabilities": ["decode_payload", "ui_contribute"],
  "ui": { "menus": [{ "path": "Plugins/Decoders/Protocol Decoder", "command": "decode", "context": "event" }] }
}
```

| Official Plugin | Runtime | Purpose |
| --- | --- | --- |
| [`cppcheck`](plugins/official/cppcheck/) | `jsonrpc_process` | Import Cppcheck XML v2 reports (or run gated `cppcheck`) |
| [`valgrind`](plugins/official/valgrind/) | `jsonrpc_process` | Import Memcheck/Helgrind/DRD XML reports (or run gated `valgrind`) |
| [`system-telemetry`](plugins/official/system-telemetry/) | `jsonrpc_process` | Process RSS & handle snapshot KPI + SVG timeseries panel |
| [`filesystem-trace`](plugins/official/filesystem-trace/) | `jsonrpc_process` | JSONL/CSV I/O latency ingest → `IoSeam` records |
| [`protocol-decoder`](plugins/official/protocol-decoder/) | `native_c_abi` | Zero-alloc `wire32`, `exchange_packet_v1`, FIX, and strict JSON decoder |

![ReplayFold Workbench showing Git commit correlation, distributed topology, declarative plugin tab, and authenticated integrated terminal](docs/assets/workbench-plugins-terminal.png)

---

## 6. Measured Performance Highlights

Clean-tree Release measurements (`82edb00`, `dirty=false`, Windows 11 `x64`, Intel i7-13650HX, `20` logical CPUs). Full tables, p95/p99/IQR, flags, and limitations live in [docs/BENCHMARKS.md](docs/BENCHMARKS.md) ([MSVC raw JSON](docs/benchmarks/m8_raw_msvc.json), [Clang raw JSON](docs/benchmarks/m8_raw_clang.json)).

| Workload | MSVC `19.44` Release (`p50`) | Clang `21.1.8` Release (`p50`) |
| --- | ---: | ---: |
| Runtime-disabled hot-toggle | `1.025 ns/op` | `0.164 ns/op` |
| Active C99 `rf_recorder_record_op` (file) | `547.965 ns/op` (`0` drops) | `411.855 ns/op` (`0` drops) |
| Active C++ `Recorder::RecordOp` (`NullSink`) | `517.450 ns/op` (`0` drops) | `411.120 ns/op` (`0` drops) |
| Local SHM ring publish (saturated, non-blocking) | `52.984 ns/op` (`p99` `76.2923 ns`) | `65.731 ns/op` (`p99` `91.1325 ns`) |
| 16-thread recording (`4,000,000` events, `0` drops) | `5,301,931.759 ev/s` | `7,202,496.385 ev/s` |
| Fold `tight_loop` `1,000,000` ev (`70.1 MB` -> `67.5 KB`, decimal SI) | `1037.735x` (`3551.849 ms`) | `1037.735x` (`3436.515 ms`) |
| Fold `rpc_messaging` `1,000,000` ev (`79.8 MB` -> `1.41 MB`, decimal SI) | `56.383x` (`3188.119 ms`) | `56.383x` (`3181.515 ms`) |
| Sublinear Merkle `Diff` (`1,000,000` ev) | `12.901 ms` (`47` cmp / `24` pruned) | `12.594 ms` (`47` cmp / `24` pruned) |
| Causal `ddmin` (`1024` -> `6` ev, 1-minimal) | `170.667x` (`0.215 ms`, `7` evals) | `170.667x` (`0.269 ms`, `7` evals) |
| Monitor `100,000` events | `428,876.237 ev/s` | `457,333.317 ev/s` |
| `.rfbundle` v1 verify (`1,000` ev, `recheck=true`) | `8.880 ms` | `8.919 ms` |
| Workbench Canvas frame (`131,072` ev folded trace, CDP, `ddc96bb`/`82edb00` identical `workbench/`) | `1.0 ms` (`768` DOM nodes, `70` prims) | — |

---

## 7. Guarantees & Explicit Non-Guarantees

| Guarantees | Does NOT Guarantee |
| --- | --- |
| Bit-identical unfolding for `RFTF` v1 `kBitIdentical` (`unfold(fold(T)) == T`) | Arbitrary OS/kernel-level replay outside explicit seams |
| Tamper-evident CRC32C framing, RFC 6962 Merkle roots & domain-`0x08` `.rfbundle` binding | Certification across unrecorded external side effects |
| Honest 3-valued verdicts (gaps, wraps, orphan spans never certify `SATISFIED`) | Global shortest trace length (1-minimal / `causal_one_minimal`) |
| C99 ABI v1.2 (`53` `rf_*` exports) + `errno`/`GetLastError()` preservation | Automated execution of uninstalled external solvers (`z3`/`cvc5`/`tlc`) |
| Strict `127.0.0.1` loopback, CSP, zero `innerHTML`/CDN deps, default-deny exec/write | Custom `rf_allocator_t` control over internal C++20 containers |

---

## 8. Documentation Index & License

- **Guides:** [User Guide](docs/USER_GUIDE.md) · [Embedding Guide](docs/EMBEDDING_GUIDE.md) · [Legacy Integration](docs/LEGACY_INTEGRATION_GUIDE.md) · [Plugin SDK](docs/PLUGIN_SDK.md) · [MCP Guide](docs/MCP_GUIDE.md) · [C SDK Spec](docs/C_SDK.md)
- **Architecture & Contracts:** [Architecture](docs/ARCHITECTURE.md) · [Requirements](docs/REQUIREMENTS.md) · [Formal Model](docs/FORMAL_MODEL.md) · [Formal Validation](docs/FORMAL_VALIDATION.md) · [Causal Trace](docs/CAUSAL_TRACE.md) · [Folding](docs/FOLDING.md)
- **Evidence & Governance:** [Benchmarks](docs/BENCHMARKS.md) · [Verification Matrix](docs/VERIFICATION_MATRIX.md) · [Release Notes v1.0.0](docs/RELEASE_NOTES_v1.0.0.md) · [Status](docs/STATUS.md) · [Changelog](CHANGELOG.md) · [Contributing](CONTRIBUTING.md) · [Security](SECURITY.md) · [License (MIT)](LICENSE)
