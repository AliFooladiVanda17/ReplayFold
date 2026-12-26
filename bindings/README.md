# Language Bindings

Safe, idiomatic multi-language SDKs backed by the ABI-stable C99 `replayfold_c` v1.1 shared library (`51` `rf_*` exports), keeping one unified mental model (`Context`, `Recorder`, `Span`, `send`/`recv`, `checkpoint`, `encode_binary_header`/`decode_binary_header`, `format_w3c_headers`/`parse_w3c_headers`, `ShmRing`, `Monitor`, `Replay`, and `.rfbundle` v1 verification).

| Language | Directory | Backend | Local Verification Status |
| --- | --- | --- | --- |
| **Python** (`>=3.9`) | [`python/`](python/) | `ctypes` -> `replayfold_c.{dll,so,dylib}` (`py.typed`, `pyproject.toml`) | **Verified locally** (Windows MSVC & Clang DLLs) |
| **Node.js / TypeScript** (`>=18`) | [`typescript/`](typescript/) | Pure ESM + strict `.d.ts`, `AsyncLocalStorage`, `RFTB` v1 writer, CLI bridge, optional native loader | **Verified locally** (`node --test`) |
| **Rust** (`2021`) | [`rust/`](rust/) | `replayfold-sys` (`#[repr(C)]`) + safe `replayfold` (`Arc`, `SpanGuard`, `Drop`) | CI-configured (`cargo`/`rustc` absent locally) |
| **Go** (`>=1.22`) | [`go/`](go/) | `cgo` (`context.Context`, `defer span.End()`, `HTTPMiddleware`) | CI-configured (`go` absent locally) |
| **C# / .NET** (`net8.0`) | [`dotnet/`](dotnet/) | `P/Invoke` (`CallingConvention.Cdecl`, `SafeHandle`, `ReadOnlySpan<byte>`) | CI-configured (`dotnet` absent locally) |

See [`tests/test_polyglot_interop.py`](../tests/test_polyglot_interop.py) for the live 4-runtime distributed causal stitch test (**Python -> pure C99 -> C++ -> Node.js -> Python**).
