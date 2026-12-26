# ReplayFold C# / .NET SDK (`P/Invoke`, ABI v1.1)

Zero-NuGet-dependency .NET 8 SDK using `CallingConvention.Cdecl` matching `RF_CALL`, refcounted `SafeHandle` + `IDisposable`, `ReadOnlySpan<byte>` marshaling, and W3C / 32-byte wire codecs.

> **Toolchain status:** `dotnet` was not installed on the local Windows build host; this project is CI-configured in `.github/workflows/ci.yml`.

## Quickstart

```csharp
using var ctx = new ReplayFoldContext(startActive: true);
using var rec = ctx.OpenRecorder("app.rftb", traceId: 1, forceOverwrite: true);
using var span = rec.BeginSpan("handle_order");
var (_, msgCtx) = rec.Send("order.send", 1, "{}"u8);
var (tp, ts) = WireCodec.FormatW3cHeaders(msgCtx);
```

## Build & Test

Ensure the directory containing `replayfold_c.dll` (Windows `PATH`), `libreplayfold_c.so` (Linux `LD_LIBRARY_PATH`), or `libreplayfold_c.dylib` (macOS `DYLD_LIBRARY_PATH`) is on the loader search path:

```bash
dotnet run --project bindings/dotnet/tests/ReplayFold.Sdk.Tests
```
