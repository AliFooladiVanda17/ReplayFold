# ADR-0006: ABI-Stable C99 Embeddable SDK and Legacy Codebase Integration

- **Status**: Accepted
- **Date**: 2026-12-24

## Context
Large, long-lived C and C++ production systems often cannot upgrade to C++20, enable C++ exceptions or RTTI, expose STL types across binary boundaries, or refactor global mutable state and OS calls upfront. To embed ReplayFold safely in those codebases, we need a strict C99 ABI, a header-only C++11–C++23 wrapper usable under `-fno-exceptions -fno-rtti` / `/EHs-c- /GR-`, zero-overhead compile-out and runtime hot-toggle modes, and isolated optional interposition adapters.

## Decision
1. **Strict C99 ABI (`sdk/c/include/replayfold/replayfold_c.h`):**
   - Opaque handles (`rf_context_t*`, `rf_recorder_t*`, `rf_monitor_t*`, `rf_replay_t*`), explicit `int32_t` `rf_status_t` codes, explicit `struct_size` and `abi_version` on every option/descriptor struct, and zero C++ types or exceptions across `extern "C"` (outer `try`/`catch` translates `std::bad_alloc` -> `RF_ERR_OOM` and any other exception -> `RF_ERR_INTERNAL`).
   - Explicit `RF_API` visibility macros (`__declspec(dllexport/dllimport)` on Windows, `__attribute__((visibility("default")))` on POSIX) with hidden default visibility on the shared library target `replayfold_c` so only `rf_*` symbols are exported.
   - Optional `rf_allocator_t` custom allocator hooks (layout-frozen across `v1.x`) for the four SDK-owned handle structs (`rf_context_t`, `rf_recorder_t`, `rf_monitor_t`, `rf_replay_t`), never cross-freeing between host and SDK. C-API scratch buffers and internal C++ STL containers inside `Recorder`/`MonitorEngine`/`FoldedTrace`/`ProofBundle` remain on standard `operator new` (zero allocations on the steady-state recording hot path after thread registration).
2. **Thin C++11–C++23 Wrapper (`sdk/cpp/include/replayfold/replayfold.hpp`):**
   - Uses only `<atomic>`, `<cstddef>`, `<cstdint>`, `<cstring>`, and `replayfold_c.h`, with `__cplusplus` guards for C++11 through C++23 and full compatibility with `-fno-exceptions -fno-rtti` / `/EHs-c- /GR-`.
   - Provides both `REPLAYFOLD_DISABLE` compile-out (zero instructions, explicit `RF_EVAL_WITH_PROBE` side-effect safety) and a lock-free relaxed-atomic runtime hot-toggle (`Context::is_active()` backed by a plain `std::atomic<std::uint32_t>` with zero aliasing UB).
3. **Host-Safety Guarantees:**
   - Every probe, toggle, seam, and recording call saves and restores `errno` (and `GetLastError()` on Windows) via RAII.
   - Process-wide state uses trivially/constinit-initialized atomics and immortal function-local statics so probes during global constructors, destructors, or `atexit` handlers never crash, deadlock, or dereference destroyed globals.
   - Async-signal-safety boundaries are explicitly documented: only `rf_abi_version()`, `rf_version_string()`, `rf_global_is_active()`, and `rf_context_is_active(ctx)` (with a valid non-null `ctx`) are signal-safe; recording/registration/flush/monitor/replay/bundle APIs and locking/allocating seams are forbidden in signal handlers.
4. **Isolated Optional Interposition Bridges (`examples/legacy_interposition/`):**
   - POSIX link-time `--wrap` (NOT `LD_PRELOAD`), GCC/Clang `-finstrument-functions`, and Windows hook-table redirection stay isolated outside `replayfold_core` and `replayfold_c`, keeping the core SDK lean and dependency-free.

## Alternatives Considered
- **Exposing `replayfold::Recorder` directly as a DLL:** Violates C++ ABI stability across compilers, standard libraries, build flags, and exception/RTTI settings.
- **Forcing global allocator replacement (`malloc` override):** Invasive and unsafe for legacy hosts with custom arenas; per-context `rf_allocator_t` keeps memory control explicit.
- **Using `reinterpret_cast<std::atomic<uint32_t>*>` on a C `uint32_t*` in C++11:** Undefined behavior under strict aliasing; the C++ wrapper maintains its own `std::atomic<std::uint32_t>` mirrored with `rf_context_set_active`.

## Trade-offs & Limitations
- POSIX link-time `--wrap` and GCC/Clang `-finstrument-functions` examples are CI/source-provided and unverified on Windows MSVC hosts.
- Custom `rf_allocator_t` covers the four SDK handle objects only; C-API scratch buffers and internal C++ core containers (`std::vector`, `std::string`, `std::unordered_map`) use standard C++ heap allocation outside the hot path.
