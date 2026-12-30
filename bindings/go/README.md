# ReplayFold Go SDK (`cgo`, ABI v1.2)

Idiomatic Go binding over `replayfold_c` (C99 ABI v1.2; backward-compatible v1.1 surface) with `context.Context` trace propagation, `defer span.End()`, `HTTPMiddleware`, refcounted context cleanup, and 32-byte binary + W3C codecs.

> **Toolchain status:** `go` was not installed on the local Windows build host; this package is CI-configured in `.github/workflows/ci.yml`.

## Quickstart

```go
ctx, _ := replayfold.NewContext(true)
defer ctx.Close()
rec, _ := ctx.OpenRecorder("app.rftb", 1, true)
defer rec.Close()
span, _ := rec.StartSpan("handle_order")
defer span.End()
_, msgCtx, _ := rec.Send("order.send", 1, []byte("{}"), nil)
tp, ts, _ := replayfold.FormatW3CHeaders(msgCtx)
```

## Test

```bash
CGO_LDFLAGS="-L/path/to/lib -lreplayfold_c" go test ./...
```
