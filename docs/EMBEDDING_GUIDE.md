# ReplayFold Embedding Guide (`v1.0.0`)

Embed ReplayFold into greenfield ISO C++20 services, legacy C99/C++11+ codebases, distributed trading engines, and polyglot microservices via the single ABI-stable `replayfold_c` v1.2 shared library (`53` pure `rf_*` exports, zero leaked C++ symbols).

## 1. CMake Integration

### `find_package(ReplayFold CONFIG REQUIRED)`

```cmake
find_package(ReplayFold CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE ReplayFold::c_shared) # or ReplayFold::c_static / ReplayFold::core
```

Configure with `-DCMAKE_PREFIX_PATH=/path/to/replayfold-1.0.0-<os>-<arch>`. On Windows, copy `$<TARGET_FILE:ReplayFold::c_shared>` beside your binary.

### `FetchContent` (No Global Flag Pollution)

```cmake
include(FetchContent)
FetchContent_Declare(ReplayFold SOURCE_DIR "/path/to/ReplayFold")
FetchContent_MakeAvailable(ReplayFold)
target_link_libraries(my_app PRIVATE ReplayFold::c_static)
```

## 2. Pure C99 SDK (`replayfold_c.h`)

Every option/descriptor struct starts with `struct_size` and `abi_version` initialized via `RF_INIT_STRUCT`. `errno` and `GetLastError()` are preserved across probes.

```c
#include "replayfold/replayfold_c.h"
#include <string.h>

int main(void) {
  rf_context_options_t copts;
  rf_context_t* ctx = NULL;
  rf_recorder_config_t rcfg;
  rf_recorder_t* rec = NULL;
  uint64_t ev_id = 0u;
  const char* state = "{\"size\":1,\"cap\":4,\"enqueued\":1,\"dequeued\":0}";

  RF_INIT_STRUCT(&copts, rf_context_options_t);
  copts.start_active = 0u; /* Dormant by default in production */
  if (rf_context_create(&copts, &ctx) != RF_OK) return 1;

  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.force_overwrite = 1u;
  if (rf_recorder_open_file(ctx, "app.rftb", &rcfg, &rec) != RF_OK) {
    rf_context_destroy(ctx);
    return 1;
  }

  (void)rf_context_set_active(ctx, 1); /* Hot-toggle ON live */
  RF_PROBE_ENTER(ctx, rec, "enqueue");
  RF_PROBE_CHECKPOINT(ctx, rec, "queue_state", state, strlen(state), &ev_id);
  RF_PROBE_EXIT(ctx, rec, "enqueue", ev_id);
  (void)rf_recorder_flush(rec, 0);
  (void)rf_recorder_close(rec); /* Always close child handles before ctx */
  rf_context_destroy(ctx);
  return 0;
}
```

## 3. Legacy C++11–C++23, No-Exceptions/No-RTTI & Compile-Out (`replayfold.hpp`)

Works under `-fno-exceptions -fno-rtti` (Clang/GCC) and `/EHs-c- /GR-` (MSVC; MSVC `14.44` STL headers enforce a C++14 floor on Windows). Compile with `-DREPLAYFOLD_DISABLE=1` to eliminate instrumentation completely while preserving side effects inside `RF_CPP_PRESERVE`.

```cpp
#include "replayfold/replayfold.hpp"
#include <cstring>

int process_order(replayfold_sdk::Context& ctx, replayfold_sdk::Recorder& rec, int qty) {
  RF_CPP_PROBE_OP(ctx, rec, "process_order");
  const int out = RF_CPP_PRESERVE(qty * 2);
  const char* state = "{\"size\":1,\"cap\":4}";
  RF_CPP_PROBE_CHECKPOINT(ctx, rec, "after_order", state, std::strlen(state), NULL);
  return out;
}
```

## 4. Non-Invasive Legacy Shims (`legacy_shims.h`)

Wrap OS clock, PRNG, yield, or I/O call sites one line at a time (on POSIX, define `-D_POSIX_C_SOURCE=200809L` before the first include):

```c
#include "replayfold/legacy_shims.h"

uint64_t now_ns = rf_shim_time_ns(ctx);
uint64_t r      = rf_shim_rand_u64(ctx, &rng_state);
rf_shim_yield(ctx, 42u);
rf_shim_io_event(ctx, "write", fd, buf, len, rc);
```

Optional link-time / compiler-assisted bridges live isolated in [examples/legacy_interposition/](../examples/legacy_interposition/).

## 5. Distributed SHM Sidecar & Context Propagation (ABI v1.2)

Publish events directly into RAM with zero disk I/O, zero mutex contention, and zero heap allocation on the hot path; `replayfold-agent` drains slots out-of-process and freezes rolling Flight-Recorder windows on `monitor_violated`, `latency_spike`, `rf_recorder_trigger_dump()`, `rf_shm_trigger_dump()`, or `replayfold trigger`.

- **Compact 32-byte wire header:** `rf_trace_ctx_encode_wire32` / `rf_trace_ctx_decode_wire32` (little-endian, Castagnoli CRC32C).
- **W3C HTTP/gRPC propagation:** `rf_trace_ctx_format_w3c` / `rf_trace_ctx_parse_w3c` (`traceparent` / `tracestate`).
- Full 4-process reference stack: [examples/distributed_exchange/](../examples/distributed_exchange/).

## 6. Multi-Language Bindings (`bindings/`)

All bindings share the unified `Context` / `Recorder` / `span()` / `send()` / `recv()` / `wire32` / `W3C` / `ShmRing` model on top of `replayfold_c` v1.2:

| Language | Directory | Local Status |
| --- | --- | --- |
| **Python** (`ctypes`, PEP 561) | [`bindings/python/`](../bindings/python/) | Verified locally (`2/2` SDK + polyglot E2E) |
| **TypeScript / Node.js** (`AsyncLocalStorage`) | [`bindings/typescript/`](../bindings/typescript/) | Verified locally (`6/6` SDK + polyglot E2E) |
| **Rust** (`replayfold` + `replayfold-sys`) | [`bindings/rust/`](../bindings/rust/) | CI-configured (`cargo`/`rustc` absent locally) |
| **Go** (`cgo`, `context.Context`, HTTP middleware) | [`bindings/go/`](../bindings/go/) | CI-configured (`go` absent locally) |
| **C# / .NET** (`net8.0`, `SafeHandle`, `Cdecl`) | [`bindings/dotnet/`](../bindings/dotnet/) | CI-configured (`dotnet` absent locally) |

See [C_SDK.md](C_SDK.md) and [LEGACY_INTEGRATION_GUIDE.md](LEGACY_INTEGRATION_GUIDE.md) for ABI guarantees, `rf_allocator_t`, and async-signal-safety boundaries.
