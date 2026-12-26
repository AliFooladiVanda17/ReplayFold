import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

import {
  Context,
  EventKind,
  ReplayFoldError,
  TraceCtxFlag,
  crc32c,
  currentTraceContext,
  decodeBinaryHeader,
  encodeBinaryHeader,
  formatW3cHeaders,
  parseW3cHeaders,
  tryLoadNative,
  withTraceContext,
} from "../src/index.js";

test("crc32c matches standard Castagnoli test vectors", () => {
  assert.equal(crc32c(new Uint8Array(0)), 0x00000000);
  assert.equal(crc32c(new TextEncoder().encode("123456789")), 0xe3069283);
});

test("wire32 golden vector parity and corruption rejection", () => {
  const ctx = {
    traceIdHi: 0n,
    traceIdLo: 5001n,
    originNodeId: 1001n,
    originEventId: 7n,
    hlcNs: 1798000000123000n,
    hlcLogical: 9,
    flags: 0x03,
  };
  const wire = encodeBinaryHeader(ctx);
  assert.deepEqual(
    [...wire],
    [
      0x52, 0x13, 0x09, 0xad, 0x89, 0x13, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xe9, 0x03, 0x00, 0x00,
      0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x09, 0xb0, 0xc7, 0x6b, 0x12, 0x2a, 0x1a, 0x00,
    ]
  );
  assert.deepEqual(decodeBinaryHeader(wire), ctx);

  const bad = new Uint8Array(wire);
  bad[12] ^= 1;
  assert.throws(() => decodeBinaryHeader(bad), ReplayFoldError);
  assert.throws(() => encodeBinaryHeader({ ...ctx, traceIdHi: 1n }), ReplayFoldError);
  assert.throws(() => encodeBinaryHeader({ ...ctx, originNodeId: 0x100000000n }), ReplayFoldError);
  assert.throws(() => encodeBinaryHeader({ ...ctx, flags: 0x08 }), ReplayFoldError);
});

test("W3C headers round-trip and symmetric originEventId == 0 rejection", () => {
  const ctx = {
    traceIdHi: 0x0123456789abcdefn,
    traceIdLo: 0xfedcba9876543210n,
    originNodeId: 0xabcdef0123456789n,
    originEventId: 42n,
    hlcNs: 1798000123456000n,
    hlcLogical: 4095,
    flags: TraceCtxFlag.SAMPLED,
  };
  const { traceparent, tracestate } = formatW3cHeaders(ctx);
  assert.equal(traceparent.length, 55);
  assert.deepEqual(parseW3cHeaders(traceparent, `foo=bar, ${tracestate}`), ctx);
  assert.throws(() => formatW3cHeaders({ ...ctx, originEventId: 0n }), ReplayFoldError);
  assert.throws(() => parseW3cHeaders(traceparent, `${tracestate},${tracestate}`), ReplayFoldError);
  assert.throws(() => parseW3cHeaders(`${traceparent}\n`, ""), ReplayFoldError);
  assert.throws(() => parseW3cHeaders(`${traceparent}\r`, ""), ReplayFoldError);
  assert.throws(() => parseW3cHeaders(`${traceparent}\v`, ""), ReplayFoldError);
  assert.throws(() => parseW3cHeaders(`${traceparent}\f`, ""), ReplayFoldError);
  assert.throws(() => parseW3cHeaders(`${traceparent}\u00a0`, ""), ReplayFoldError);
});

test("AsyncLocalStorage propagates trace context across awaits", async () => {
  const ctx = {
    traceIdHi: 0n,
    traceIdLo: 99n,
    originNodeId: 3n,
    originEventId: 5n,
    hlcNs: 1000000n,
    hlcLogical: 1,
    flags: 0x03,
  };
  const observed = await withTraceContext(ctx, async () => {
    await new Promise((r) => setTimeout(r, 5));
    return currentTraceContext();
  });
  assert.deepEqual(observed, ctx);
  assert.equal(currentTraceContext(), undefined);
});

test("tryLoadNative reports unavailable cleanly without throwing", () => {
  const info = tryLoadNative();
  assert.equal(info.loaded, false);
  assert.ok(typeof info.reason === "string" && info.reason.length > 0);
});

test("RFTB v1 pure-JS writer verifies cleanly via replayfold CLI", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "rf_ts_sdk_"));
  try {
    const tracePath = path.join(dir, "node.rftb");
    const ctx = new Context({ startActive: false });
    const dormRec = ctx.openRecorder(path.join(dir, "dorm.rftb"), { nodeId: 3n, forceOverwrite: true });
    assert.equal(dormRec.record("ignored"), 0n);
    assert.equal(dormRec.checkpoint("ignored_ck", { pos: 0 }), 0n);
    assert.equal(dormRec.send("ignored_tx", 3n, "{}").eventId, 0n);
    assert.equal(dormRec.recv("ignored_rx", { traceIdHi: 0n, traceIdLo: 1n, originNodeId: 1n, originEventId: 1n, hlcNs: 0n, hlcLogical: 0, flags: 3 }, "{}"), 0n);
    dormRec.close();

    ctx.setActive(true);
    const rec = ctx.openRecorder(tracePath, { nodeId: 3n, serviceName: "node_svc", forceOverwrite: true });
    rec.runWithSpan("request", () => {
      const s1 = rec.send("msg.tx1", 3n, "{}");
      const s2 = rec.send("msg.tx2", 3n, "{}");
      assert.ok(s2.traceContext.hlcNs > s1.traceContext.hlcNs);
      rec.recv("msg.rx", s1.traceContext, "{}");
      rec.checkpoint("state", { pos: 2 });
    });
    assert.throws(
      () => rec.record("gap", { kind: EventKind.DISCONTINUITY_GAP }),
      ReplayFoldError
    );
    assert.throws(() => rec.record("x".repeat(70000)), ReplayFoldError);
    for (let i = 0; i < 260; i++) {
      rec.record(`bulk_${i}`);
    }
    rec.close();

    if (fs.existsSync(ctx.cliPath)) {
      const vr = ctx.verifyCpg(tracePath);
      assert.equal(vr.exitCode, 0, vr.stderr + vr.stdout);
      assert.equal(vr.json?.summary?.eof_status, "eof_complete");
      assert.ok(vr.json?.summary?.event_chunks >= 2);
    }
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
