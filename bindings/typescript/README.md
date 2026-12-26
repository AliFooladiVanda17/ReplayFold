# ReplayFold Node.js / TypeScript SDK

Zero-dependency ESM SDK with strict TypeScript declarations (`src/index.d.ts`), `AsyncLocalStorage` context propagation, exact Castagnoli CRC32C 32-byte binary header & W3C `traceparent`/`tracestate` codecs, an `RFTB` v1 trace writer (emitting optional `kTraceContextTable` `0x0005` chunks compatible with `replayfold stitch`), a `replayfold` CLI bridge, and an optional native `replayfold_c` loader hook (`tryLoadNative`).

> **Note:** Node.js does not bundle a C ABI FFI runtime natively. By default this package records directly to the documented portable `RFTB` v1 wire format and delegates verification, stitching, and `.rfbundle` v1 proofs to the `replayfold` CLI (override with `REPLAYFOLD_BIN` or `cliPath`).

## Quickstart

```js
import { Context, formatW3cHeaders, encodeBinaryHeader } from "@replayfold/sdk";

const ctx = new Context({ startActive: true });
const rec = ctx.openRecorder("node_service.rftb", { nodeId: 3n, serviceName: "node_gw", forceOverwrite: true });
rec.runWithSpan("handle_request", () => {
  const { traceContext } = rec.send("http.out", 3n, "{}");
  const { traceparent, tracestate } = formatW3cHeaders(traceContext);
  const wire32 = encodeBinaryHeader({ ...traceContext, traceIdHi: 0n });
  rec.checkpoint("state", { pos: 1 });
});
rec.close();
```

## Test

```bash
node --test bindings/typescript/tests/sdk.test.mjs
```
