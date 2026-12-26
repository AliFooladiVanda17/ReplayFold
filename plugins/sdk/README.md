# Plugin SDK

Reserved for the future versioned ReplayFold Plugin SDK headers, capability manifests, and conformance tests.

All plugins will obey the strict C99 ABI discipline established in [`sdk/c/`](../../sdk/c/include/replayfold/replayfold_c.h): explicit `struct_size`/`abi_version`, sandboxed capabilities, and zero leaked C++ types or exceptions across boundaries.

> **Status:** Architectural placeholder (not yet implemented).
