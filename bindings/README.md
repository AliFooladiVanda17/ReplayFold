# Language Bindings

Reserved for future safe, idiomatic bindings layered exclusively over the ABI-stable C99 SDK ([`sdk/c/include/replayfold/replayfold_c.h`](../sdk/c/include/replayfold/replayfold_c.h)):

- Python (`ctypes` / `cffi` or native wheel)
- Rust (`replayfold-sys` + safe wrapper)
- Go (`cgo`)
- C# / .NET (`P/Invoke`)

Binding packages must target the installed `ReplayFold::c_shared` / `ReplayFold::c_static` ABI and never link directly against internal C++ headers in `core/src/`.

> **Status:** Architectural placeholder (no language bindings are shipped in `v0.1.x`).
