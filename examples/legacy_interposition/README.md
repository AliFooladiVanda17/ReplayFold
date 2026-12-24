# Optional Legacy Interposition Bridges

These adapters are strictly isolated from `replayfold_core` and `replayfold_c` so the core SDK remains pure, lean, and dependency-free.

- `win_hook_table.h` / `win_hook_table.c`: zero-dependency Windows hook-table redirection bridge (verified locally in Milestone 5; install during single-threaded initialization).
- `posix_wrap_bridge.c`: Linux/POSIX link-time `--wrap` reference bridge (`__wrap_open` / `__wrap_write`; **NOT** `LD_PRELOAD` and **NOT** async-signal-safe; source/CI-only, unverified locally on Windows).
- `finstrument_bridge.c`: GCC/Clang `-finstrument-functions` bridge with thread-local reentrancy guard (compile without `-finstrument-functions`; **NOT** async-signal-safe; unverified on MSVC/Linux locally).
