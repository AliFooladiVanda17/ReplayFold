# ReplayFold Python SDK (`ctypes`, ABI v1.1)

Zero-compiler-required Python binding over `replayfold_c.{dll,so,dylib}` with PEP 561 type annotations (`py.typed`), context-managed lifetime safety, `@trace`, SHM sidecar producer support, W3C + 32-byte wire codecs, monitor, replay, and `.rfbundle` v1 verification.

## Quickstart

```python
import replayfold as rf

with rf.Context(start_active=True) as ctx, ctx.open_recorder("app.rftb", force_overwrite=True) as rec:
    with rec.span("handle_order"):
        ev_id, msg_ctx = rec.send("order.send", node_id=1, payload=b"{}")
        traceparent, tracestate = rf.format_w3c_headers(msg_ctx)
        wire32 = rf.encode_binary_header(rf.TraceContext(trace_id_lo=1, origin_node_id=1, origin_event_id=ev_id))
        rec.checkpoint("book", {"pos": 1})
```

## Install & Test

```bash
pip install ./bindings/python
REPLAYFOLD_LIB_PATH=/path/to/replayfold_c.dll python -m unittest discover -s bindings/python/tests -v
```
