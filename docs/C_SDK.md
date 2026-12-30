# ReplayFold C99 Embeddable SDK & Legacy Integration Guide

Status: Authoritative contract for [replayfold_c.h](../sdk/c/include/replayfold/replayfold_c.h), [replayfold.hpp](../sdk/cpp/include/replayfold/replayfold.hpp), and [legacy_shims.h](../sdk/shims/include/replayfold/legacy_shims.h). See [ADR-0006](ADR/0006-c99-abi-sdk-and-legacy-integration.md).

---

## 1. ABI Stability & Versioning

- **ABI version macro:** `RF_ABI_VERSION` (`major=1, minor=2`, encoded as `(major << 16) | minor` = `0x00010002u`; backward-compatible with `v1.0` and `v1.1` callers).
  - **v1.1 additions:** `rf_shm_ring_t`, `rf_shm_*`, `rf_trace_ctx_t`, `rf_trace_ctx_*`, `RF_EVENT_SEND`, `RF_EVENT_RECV`.
  - **v1.2 additions:** `RF_EVENT_TRIGGER`, `RF_TRIGGER_*`, `rf_recorder_trigger_dump()`, `rf_shm_trigger_dump()` (total: **53** pure `rf_*` exports).
- **Option/descriptor structs:** Every public input/output struct starts with `uint32_t struct_size;` and `uint32_t abi_version;`. Initialize structs with `RF_INIT_STRUCT(&cfg, rf_recorder_config_t)` (zeroes memory, sets `struct_size` and `abi_version`).
- **Validation rules:**
  - Null required pointers return `RF_ERR_INVALID_ARG`.
  - Mismatched `abi_version` major, `struct_size < sizeof(T)`, or `abi_minor == RF_ABI_VERSION_MINOR && struct_size != sizeof(T)` returns `RF_ERR_ABI_MISMATCH`.
  - Higher minor versions with `struct_size >= sizeof(T)` are forward-compatible (unknown trailing bytes ignored).
- **Symbol exports:** Shared library `replayfold_c` compiles with hidden default visibility (with `-fPIC`, hidden core visibility, `-Wl,--exclude-libs,ALL`, and `sdk/c/src/replayfold_c.map` linker version script on Linux/ELF) and exports **only** `rf_*` C ABI symbols via `RF_API` (`__declspec(dllexport/dllimport)` on Windows, `__attribute__((visibility("default")))` on POSIX). Static library consumers define `RF_STATIC` (automatically propagated by CMake target `replayfold_c_static`).
- **Frozen embedded struct:** `rf_allocator_t` is embedded by value inside `rf_context_options_t` and is therefore layout-frozen across all `v1.x` minor releases.
- **Handle lifetime order:** Close/destroy every child handle (`rf_recorder_t`, `rf_shm_ring_t`, `rf_monitor_t`, `rf_replay_t`) before calling `rf_context_destroy(ctx)`.
- **Exception & RTTI boundary:** Zero C++ types or exceptions cross `extern "C"`. Every entry point catches `std::bad_alloc` -> `RF_ERR_OOM` and any other exception -> `RF_ERR_INTERNAL`.

---

## 2. Memory Control (`rf_allocator_t`)

Pass an optional `rf_allocator_t` inside `rf_context_options_t` to control allocations of the four SDK-owned handle objects (`rf_context_t`, `rf_recorder_t`, `rf_monitor_t`, `rf_replay_t`). Both `alloc_fn` and `free_fn` must be non-null if either is provided. Caller-owned buffers (`char* buf, size_t cap, size_t* out_len`) return `RF_ERR_BUFFER_TOO_SMALL` with `*out_len` populated when insufficient.

*Disclosure:* C-API scratch buffers and internal C++20 core containers inside `Recorder`, `MonitorEngine`, `FoldedTrace`, and `ProofBundle` use standard `operator new` outside the steady-state recording hot path (the per-thread SPSC recording hot path itself performs zero heap allocations after one-time thread registration).

---

## 3. Compile-Out & Runtime Hot-Toggle

| Mode | Macro / API | Dormant Overhead | Host Side-Effects |
| --- | --- | --- | --- |
| Compile-out | `#define REPLAYFOLD_DISABLE 1` | Zero instructions | Never dropped if wrapped in `RF_EVAL_WITH_PROBE(expr, probe)` |
| Runtime-disabled | `rf_context_set_active(ctx, 0)` / `ctx.set_active(false)` | Single relaxed atomic load (C++ wrapper) or 1 leaf call (C99) | Always execute normally |
| Active | `rf_context_set_active(ctx, 1)` / `ctx.set_active(true)` | Lock-free SPSC push (no global mutex, no hot-path heap alloc) | Unchanged |

---

## 4. Host-Safety Contracts

- **`errno` & `GetLastError()`:** Every public probe, seam, toggle, checkpoint, and recording function saves and restores `errno` (and Win32 `GetLastError()` on `_WIN32`) before returning.
- **`rf_global_is_active()` vs `rf_context_is_active(ctx)`:** `RF_PROBE_*`, `RF_CPP_PROBE_*`, and `rf_shim_*` gate exclusively on the per-context flag (`rf_context_is_active(ctx)` / `ctx.is_active()`). `rf_global_is_active()` is a separate immortal process-wide atomic toggle for SIOF/SDOF and custom host integrations.
- **Static initialization / destruction order (SIOF/SDOF):** Zero non-trivial namespace-scope globals exist in `sdk/c/src/replayfold_c.cpp`. Process-wide state uses trivially-initialized atomics and immortal function-local state so probes invoked during global C++ constructors, destructors, or `atexit` handlers never crash, deadlock, or access destroyed globals.
- **Async-signal safety:**
  - **Safe inside async signal handlers:** `rf_global_is_active()`, `rf_context_is_active(ctx)` (valid non-null `ctx` only), and `rf_abi_version()` / `rf_version_string()`.
  - **Forbidden inside async signal handlers:** `rf_context_create/destroy`, `rf_recorder_*` (registration may allocate/lock; notification uses condition variables), `rf_monitor_*`, `rf_replay_*`, `rf_bundle_*`, `rf_last_error_message()`, and any seam callback that allocates or locks.

---

## 5. Incremental Legacy Integration

1. **1-line probes:** `RF_PROBE_ENTER`, `RF_PROBE_EXIT`, `RF_PROBE_EDGE`, `RF_PROBE_CHECKPOINT` (C99) and `RF_CPP_PROBE_*` (C++11–C++23).
2. **Boundary shims ([legacy_shims.h](../sdk/shims/include/replayfold/legacy_shims.h)):** drop-in wrappers for clock (`rf_shim_time_ns`; on POSIX define `-D_POSIX_C_SOURCE=200809L` before the first include to enable `clock_gettime(CLOCK_MONOTONIC)` fallback), PRNG (`rf_shim_rand_u64`), yield/schedule (`rf_shim_yield`), and I/O event hooks (`rf_shim_io_event`), delegating cleanly through `rf_seams_t`.
3. **Optional interposition bridges ([examples/legacy_interposition/](../examples/legacy_interposition/)):** strictly isolated outside `replayfold_core` / `replayfold_c`:
   - `win_hook_table.h` / `win_hook_table.c` (Windows hook-table redirection interface, zero 3rd-party detour deps; install single-threaded).
   - `posix_wrap_bridge.c` (Linux/POSIX link-time `--wrap` reference bridge — **not** `LD_PRELOAD`, **not** async-signal-safe; CI/source-only, unverified locally on Windows).
   - `finstrument_bridge.c` (GCC/Clang `-finstrument-functions` bridge with thread-local reentrancy guard — **not** async-signal-safe; unverified on MSVC/Linux locally).
