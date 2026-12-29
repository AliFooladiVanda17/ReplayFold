# Legacy Codebase Integration Guide

This playbook walks through adopting ReplayFold inside large, long-lived Windows or Ubuntu/Linux C and C++ codebases without language upgrades, exceptions/RTTI requirements, or invasive refactoring.

See [C_SDK.md](C_SDK.md) for the authoritative ABI contract and [examples/legacy_integration/](../examples/legacy_integration/) for a working mixed C99 + C++11 (`-fno-exceptions -fno-rtti` / `/EHs-c- /GR-`) testbed.

---

## Phase 1: Zero-Risk Dormant Integration

1. Link against `ReplayFold::c_shared` (recommended for huge multi-module binaries so the core stays isolated behind 53 `rf_*` exports, ABI v1.2) or `ReplayFold::c_static`.
2. Create a single process `rf_context_t` (or `replayfold_sdk::Context`) with `start_active = 0`:
   - Under Clang `-O3`, a dormant probe measures **`0.164 ns/op`** (matching the native baseline; see [BENCHMARKS.md](BENCHMARKS.md)).
   - Under MSVC `/O2`, a dormant probe measures **`1.025 ns/op`**.
   - Define `REPLAYFOLD_DISABLE=1` per target for a zero-instruction compile-out build while preserving host side effects via `RF_EVAL_WITH_PROBE(expr, probe_expr)` or `RF_CPP_PRESERVE(expr)`.
3. Confirm host builds pass cleanly with `/W4 /WX /EHs-c- /GR-` (MSVC) or `-Wall -Wextra -Werror -fno-exceptions -fno-rtti` (GCC/Clang).

## Phase 2: Incremental Probes & Host-Safety Contracts

1. **Wrap entry/exit/causal edges** at module boundaries with 1-line macros:
   - C99: `RF_PROBE_ENTER`, `RF_PROBE_EXIT`, `RF_PROBE_EDGE`, `RF_PROBE_CHECKPOINT`.
   - C++11–C++23: `RF_CPP_PROBE_OP`, `RF_CPP_PROBE_CHECKPOINT`.
2. **`errno` & `GetLastError()` preservation:** All public probe, seam, toggle, checkpoint, and recording APIs save and restore `errno` (and Win32 `GetLastError()`) before returning. Existing error checks in legacy callers remain intact.
3. **Static initialization / destruction order (SIOF/SDOF):** `sdk/c/src/replayfold_c.cpp` holds zero non-trivial namespace-scope globals. Probes invoked during global C++ constructors, destructors, or `atexit` handlers safely observe the immortal relaxed atomic toggle.
4. **Custom allocator (`rf_allocator_t`):** Optionally supply `alloc_fn`/`free_fn` in `rf_context_options_t` to account for the 4 SDK-owned handle objects (`rf_context_t`, `rf_recorder_t`, `rf_monitor_t`, `rf_replay_t`). Note that internal C++20 core containers outside the steady-state hot path use standard `operator new`.
5. **Async-signal safety:** Only `rf_abi_version()`, `rf_version_string()`, `rf_global_is_active()`, and `rf_context_is_active(live_ctx)` are safe inside async signal handlers. Never call `rf_recorder_*`, `rf_monitor_*`, `rf_replay_*`, `rf_bundle_*`, or `rf_last_error_message()` from a signal handler.

## Phase 3: Wrapping Legacy Non-Determinism With Seams

Replace direct OS calls incrementally using [legacy_shims.h](../sdk/shims/include/replayfold/legacy_shims.h):

| Legacy Call | Shim | Seam Callback (`rf_seams_t`) |
| --- | --- | --- |
| `QueryPerformanceCounter` / `clock_gettime` | `rf_shim_time_ns(ctx)` | `clock_now_ns` |
| `rand()` / PRNG | `rf_shim_rand_u64(ctx, &state)` | `entropy_next_u64` |
| `SwitchToThread` / `sched_yield` | `rf_shim_yield(ctx, site_id)` | `schedule_yield` |
| File/socket read/write boundaries | `rf_shim_io_event(ctx, op, handle, buf, len, rc)` | `io_hook` |
| `getenv` | `rf_seam_get_env(ctx, key, buf, cap, &len)` | `env_get` |

On POSIX, pass `-D_POSIX_C_SOURCE=200809L` before the first header include so `rf_shim_time_ns` enables the `clock_gettime(CLOCK_MONOTONIC)` fallback. For isolated opt-in hooking without altering legacy call sites, inspect [examples/legacy_interposition/](../examples/legacy_interposition/) (`win_hook_table.c`, link-time `--wrap` `posix_wrap_bridge.c`, and `finstrument_bridge.c`).

## Phase 4: Diagnosing Heisenbugs & Filing `.rfbundle` Bug Reports

1. **Toggle on live:** Flip `rf_context_set_active(ctx, 1)` when an anomaly or watchdog triggers; open a trace file with `RF_BACKPRESSURE_DROP_WITH_MARKER` so any ring saturation emits explicit discontinuity gap markers instead of silent drops.
2. **Close cleanly in reverse lifetime order:** Call `rf_recorder_flush(rec, 0)`, `rf_recorder_close(rec)`, and destroy any `rf_monitor_t`/`rf_replay_t` handles **before** `rf_context_destroy(ctx)`.
3. **Check invariants:**
   ```bash
   replayfold check-cpg capture.rftb --spec service_spec.json --enforce-causal-order
   ```
   A return code of `3` (`inconclusive_due_to_gap`) means a ring drop or payload truncation prevents certifying `satisfied` — increase `ring_capacity` or trigger capture earlier.
4. **Package & attach to bug tickets / CI artifacts:**
   ```bash
   replayfold bundle-create capture.rftb --spec service_spec.json --out repro.rfbundle \
     --include-tla --include-smt --enforce-causal-order --force
   replayfold bundle-verify repro.rfbundle --require-causal-order
   ```
5. **Inspect interactively:** Open `repro.rfbundle` and the folded `.rftf` trace in Workbench (`python tools/studio_server.py --root <dir> --cli <replayfold>`).

## Windows & Ubuntu/Linux Rollout Checklist

- [ ] Build against `ReplayFold::c_shared` with zero leaked C++ symbols (`llvm-readobj --coff-exports` / `nm -D` / `nm -gU`: 53 `rf_*` / `_rf_*` exports).
- [ ] Run host test suite with `start_active = 0` confirming zero behavioral change and preserved `errno` / `GetLastError()`.
- [ ] Exercise `REPLAYFOLD_DISABLE=1` build verifying zero `rf_*` link dependencies.
- [ ] Capture one known injected fault, verify `RF_MONITOR_VIOLATED`, replay deterministically, and archive its verified `.rfbundle`.
- [ ] Wire `replayfold bundle-verify --require-causal-order` into CI for regression bundles.
