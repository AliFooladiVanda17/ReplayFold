import { AsyncLocalStorage } from "node:async_hooks";
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import { createRequire } from "node:module";
import path from "node:path";
import { fileURLToPath } from "node:url";

const require = createRequire(import.meta.url);
const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, "..", "..", "..");
const encoder = new TextEncoder();
const decoder = new TextDecoder("utf-8", { fatal: true });

export const RF_ABI_VERSION_MAJOR = 1;
export const RF_ABI_VERSION_MINOR = 2;
export const RF_ABI_VERSION = (RF_ABI_VERSION_MAJOR << 16) | RF_ABI_VERSION_MINOR;
export const RF_WIRE_HEADER_BYTES = 32;
export const RF_TRACEPARENT_LEN = 55;

export const EventKind = Object.freeze({
  OP: 1,
  SPAWN: 2,
  JOIN: 3,
  SYNC_SEND: 4,
  SYNC_RECV: 5,
  CHECKPOINT: 6,
  DISCONTINUITY_GAP: 7,
  THREAD_EXIT: 8,
  METADATA: 9,
  SEND: 10,
  RECV: 11,
  TRIGGER: 12,
});

export const TraceCtxFlag = Object.freeze({
  SAMPLED: 0x01,
  HAS_HLC: 0x02,
  RETRANSMIT: 0x04,
});

const WIRE32_MAGIC = 0x52;
const WIRE32_VERSION = 1;
const KNOWN_FLAGS = 0x07;
const HLC_LOGICAL_BITS = 12n;
const HLC_LOGICAL_MASK = (1n << HLC_LOGICAL_BITS) - 1n;
const HLC_MAX_US = (1n << (64n - HLC_LOGICAL_BITS)) - 1n;
const UINT32_MAX = 0xffffffffn;
const UINT64_MAX = 0xffffffffffffffffn;
const MAX_TRACESTATE_BYTES = 512;

const als = new AsyncLocalStorage();

export class ReplayFoldError extends Error {
  constructor(code, message) {
    super(`ReplayFold error (${code}): ${message}`);
    this.name = "ReplayFoldError";
    this.code = code;
  }
}

// Precomputed Castagnoli CRC32C table (reflected polynomial 0x82F63B78).
const CRC32C_TABLE = new Uint32Array(256);
for (let i = 0; i < 256; i++) {
  let c = i;
  for (let b = 0; b < 8; b++) {
    c = (c & 1) !== 0 ? (c >>> 1) ^ 0x82f63b78 : c >>> 1;
  }
  CRC32C_TABLE[i] = c >>> 0;
}

export function crc32c(bytes) {
  let crc = 0xffffffff;
  for (let i = 0; i < bytes.length; i++) {
    crc = CRC32C_TABLE[(crc ^ bytes[i]) & 0xff] ^ (crc >>> 8);
  }
  return (crc ^ 0xffffffff) >>> 0;
}

function packHlc64(hlcNs, logical) {
  const ns = BigInt(hlcNs);
  const log = BigInt(logical);
  if (ns < 0n || log < 0n || log > HLC_LOGICAL_MASK) {
    throw new ReplayFoldError("hlc_overflow", "HLC out of bounds");
  }
  const us = ns / 1000n;
  if (us > HLC_MAX_US) {
    throw new ReplayFoldError("hlc_overflow", "HLC microseconds overflow 52 bits");
  }
  return (us << HLC_LOGICAL_BITS) | log;
}

function unpackHlc64(packed) {
  return {
    hlcNs: (packed >> HLC_LOGICAL_BITS) * 1000n,
    hlcLogical: Number(packed & HLC_LOGICAL_MASK),
  };
}

function toHex64(v) {
  const b = BigInt(v);
  if (b < 0n || b > UINT64_MAX) {
    throw new ReplayFoldError("invalid_id", "64-bit value out of range");
  }
  return b.toString(16).padStart(16, "0");
}

function parseHex64Lower(s) {
  if (!/^[0-9a-f]{16}$/.test(s)) {
    throw new ReplayFoldError("w3c_bad_hex", "expected 16 lowercase hex chars");
  }
  return BigInt("0x" + s);
}

function hasControlChars(s) {
  for (let i = 0; i < s.length; i++) {
    const code = s.charCodeAt(i);
    if (code < 0x20 || code === 0x7f) return true;
  }
  return false;
}

export function encodeBinaryHeader(ctx) {
  const hi = BigInt(ctx.traceIdHi ?? 0n);
  const lo = BigInt(ctx.traceIdLo ?? 0n);
  const nodeId = BigInt(ctx.originNodeId ?? 0n);
  const evId = BigInt(ctx.originEventId ?? 0n);
  const flags = Number(ctx.flags ?? 0);
  if (hi !== 0n) {
    throw new ReplayFoldError("wire32_trace_id_overflow", "traceIdHi must be 0 for compact 32-byte header");
  }
  if (lo < 0n || lo > UINT64_MAX || evId < 0n || evId > UINT64_MAX) {
    throw new ReplayFoldError("invalid_id", "trace/event ID out of uint64 range");
  }
  if (nodeId < 0n || nodeId > UINT32_MAX) {
    throw new ReplayFoldError("wire32_node_id_overflow", "originNodeId must fit in uint32 for compact 32-byte header");
  }
  if (!Number.isInteger(flags) || (flags & ~KNOWN_FLAGS) !== 0) {
    throw new ReplayFoldError("wire32_unknown_flags", "flags must only contain bits in 0x07");
  }
  const hlcPacked = packHlc64(ctx.hlcNs ?? 0n, ctx.hlcLogical ?? 0);
  const buf = new Uint8Array(32);
  const view = new DataView(buf.buffer);
  buf[0] = WIRE32_MAGIC;
  buf[1] = (WIRE32_VERSION << 4) | (flags & 0x0f);
  view.setUint16(2, 0, true);
  view.setBigUint64(4, lo, true);
  view.setUint32(12, Number(nodeId), true);
  view.setBigUint64(16, evId, true);
  view.setBigUint64(24, hlcPacked, true);
  view.setUint16(2, crc32c(buf) & 0xffff, true);
  return buf;
}

export function decodeBinaryHeader(header) {
  if (!(header instanceof Uint8Array) || header.byteLength !== 32) {
    throw new ReplayFoldError("wire32_bad_length", "wire32 header must be exactly 32 bytes");
  }
  if (header[0] !== WIRE32_MAGIC) {
    throw new ReplayFoldError("wire32_bad_magic", "invalid 32-byte wire header magic");
  }
  if ((header[1] >>> 4) !== WIRE32_VERSION) {
    throw new ReplayFoldError("wire32_bad_version", "unsupported 32-byte wire header version");
  }
  const zeroed = new Uint8Array(header);
  zeroed[2] = 0;
  zeroed[3] = 0;
  const view = new DataView(header.buffer, header.byteOffset, header.byteLength);
  const storedCrc = view.getUint16(2, true);
  const calcCrc = crc32c(zeroed) & 0xffff;
  if (storedCrc !== calcCrc) {
    throw new ReplayFoldError("wire32_crc_mismatch", "32-byte wire header checksum mismatch");
  }
  const { hlcNs, hlcLogical } = unpackHlc64(view.getBigUint64(24, true));
  return {
    traceIdHi: 0n,
    traceIdLo: view.getBigUint64(4, true),
    originNodeId: BigInt(view.getUint32(12, true)),
    originEventId: view.getBigUint64(16, true),
    hlcNs,
    hlcLogical,
    flags: header[1] & 0x0f,
  };
}

export function formatW3cHeaders(ctx) {
  const hi = BigInt(ctx.traceIdHi ?? 0n);
  const lo = BigInt(ctx.traceIdLo ?? 0n);
  const nodeId = BigInt(ctx.originNodeId ?? 0n);
  const evId = BigInt(ctx.originEventId ?? 0n);
  const flags = Number(ctx.flags ?? 0) & 0xff;
  if (hi === 0n && lo === 0n) {
    throw new ReplayFoldError("w3c_zero_trace_id", "W3C traceparent forbids an all-zero trace-id");
  }
  if (evId === 0n) {
    throw new ReplayFoldError("w3c_zero_event_id", "W3C trace headers require originEventId >= 1");
  }
  const hlcPacked = packHlc64(ctx.hlcNs ?? 0n, ctx.hlcLogical ?? 0);
  const traceparent = `00-${toHex64(hi)}${toHex64(lo)}-${toHex64(evId)}-${flags.toString(16).padStart(2, "0")}`;
  const tracestate = `rf=v1.${toHex64(nodeId)}.${toHex64(evId)}.${toHex64(hlcPacked)}`;
  return { traceparent, tracestate };
}

function trimAsciiWs(s) {
  let start = 0;
  let end = s.length;
  while (start < end && (s.charCodeAt(start) === 0x20 || s.charCodeAt(start) === 0x09)) start++;
  while (end > start && (s.charCodeAt(end - 1) === 0x20 || s.charCodeAt(end - 1) === 0x09)) end--;
  return s.slice(start, end);
}

export function parseW3cHeaders(traceparent, tracestate = "") {
  const tp = trimAsciiWs(traceparent);
  if (tp.length !== RF_TRACEPARENT_LEN || hasControlChars(tp)) {
    throw new ReplayFoldError("w3c_bad_length", "traceparent must be exactly 55 printable ASCII bytes");
  }
  if (!tp.startsWith("00-") || tp[35] !== "-" || tp[52] !== "-") {
    throw new ReplayFoldError("w3c_bad_format", "traceparent must match 00-<32hex>-<16hex>-<2hex>");
  }
  const tidHi = parseHex64Lower(tp.slice(3, 19));
  const tidLo = parseHex64Lower(tp.slice(19, 35));
  const parentId = parseHex64Lower(tp.slice(36, 52));
  const flagStr = tp.slice(53, 55);
  if (!/^[0-9a-f]{2}$/.test(flagStr)) {
    throw new ReplayFoldError("w3c_bad_hex", "traceparent flags must be lowercase hex");
  }
  if ((tidHi === 0n && tidLo === 0n) || parentId === 0n) {
    throw new ReplayFoldError("w3c_zero_id", "traceparent forbids all-zero trace-id or parent-id");
  }
  const parsed = {
    traceIdHi: tidHi,
    traceIdLo: tidLo,
    originNodeId: 0n,
    originEventId: parentId,
    hlcNs: 0n,
    hlcLogical: 0,
    flags: parseInt(flagStr, 16),
  };
  if (tracestate.length > 0) {
    if (tracestate.length > MAX_TRACESTATE_BYTES || hasControlChars(tracestate)) {
      throw new ReplayFoldError("w3c_bad_tracestate", "tracestate oversized or contains control bytes");
    }
    let sawRf = false;
    for (const rawItem of tracestate.split(",")) {
      const item = trimAsciiWs(rawItem);
      if (item.startsWith("rf=v1.")) {
        if (sawRf) {
          throw new ReplayFoldError("w3c_duplicate_rf_state", "duplicate rf=v1 entry in tracestate");
        }
        sawRf = true;
        const rest = item.slice(6);
        if (rest.length !== 50 || rest[16] !== "." || rest[33] !== ".") {
          throw new ReplayFoldError("w3c_bad_rf_state", "malformed rf=v1 tracestate entry");
        }
        const nodeId = parseHex64Lower(rest.slice(0, 16));
        const evId = parseHex64Lower(rest.slice(17, 33));
        const hlcPacked = parseHex64Lower(rest.slice(34, 50));
        if (evId === 0n) {
          throw new ReplayFoldError("w3c_zero_rf_event_id", "rf tracestate originEventId must be >= 1");
        }
        const { hlcNs, hlcLogical } = unpackHlc64(hlcPacked);
        parsed.originNodeId = nodeId;
        parsed.originEventId = evId;
        parsed.hlcNs = hlcNs;
        parsed.hlcLogical = hlcLogical;
      }
    }
  }
  return parsed;
}

export function currentTraceContext() {
  return als.getStore();
}

export function withTraceContext(ctx, fn) {
  return als.run(ctx, fn);
}

/**
 * Probes for an optional user-installed native Node addon exposing the replayfold_c v1.1 ABI.
 * Returns { loaded: false, reason } cleanly when no optional native addon is present.
 */
export function tryLoadNative(explicitPath) {
  const target = explicitPath || process.env.REPLAYFOLD_NODE_ADDON;
  if (!target) {
    return {
      loaded: false,
      reason: "No optional native addon configured; using pure-JS RFTB v1 writer and replayfold CLI bridge.",
    };
  }
  try {
    const mod = require(target);
    if (typeof mod?.rf_abi_version !== "function") {
      return { loaded: false, path: target, reason: "Addon missing rf_abi_version export." };
    }
    const abiVersion = Number(mod.rf_abi_version());
    if ((abiVersion >>> 16) !== RF_ABI_VERSION_MAJOR || (abiVersion & 0xffff) < RF_ABI_VERSION_MINOR) {
      return { loaded: false, path: target, abiVersion, reason: "Incompatible ABI version." };
    }
    return { loaded: true, path: target, abiVersion };
  } catch (err) {
    return { loaded: false, path: target, reason: err instanceof Error ? err.message : String(err) };
  }
}

function defaultCliPath() {
  if (process.env.REPLAYFOLD_BIN) return process.env.REPLAYFOLD_BIN;
  const exe = process.platform === "win32" ? "replayfold.exe" : "replayfold";
  const candidates = [
    path.join(REPO_ROOT, "build", "win-msvc-release", exe),
    path.join(REPO_ROOT, "build", "win-clang-release", exe),
    path.join(REPO_ROOT, "build", "linux-gcc-release", exe),
    path.join(REPO_ROOT, "build", "macos-clang-release", exe),
  ];
  for (const c of candidates) {
    if (fs.existsSync(c)) return c;
  }
  return exe;
}

function toBytes(v) {
  if (v === undefined || v === null) return new Uint8Array(0);
  if (v instanceof Uint8Array) return v;
  if (typeof v === "string") return encoder.encode(v);
  return encoder.encode(JSON.stringify(v));
}

function packChunk(chunkType, chunkFlags, recordCount, payload) {
  const out = new Uint8Array(16 + payload.length + 4);
  const view = new DataView(out.buffer);
  view.setUint16(0, chunkType, true);
  view.setUint16(2, chunkFlags, true);
  view.setUint32(4, payload.length, true);
  view.setUint32(8, recordCount, true);
  view.setUint32(12, 0, true);
  out.set(payload, 16);
  const crc = crc32c(out.subarray(0, 16 + payload.length));
  view.setUint32(16 + payload.length, crc, true);
  return out;
}

function concatBytes(parts) {
  let total = 0;
  for (const p of parts) total += p.length;
  const out = new Uint8Array(total);
  let off = 0;
  for (const p of parts) {
    out.set(p, off);
    off += p.length;
  }
  return out;
}

function encodeEventRecord(ev) {
  if (ev.kind === EventKind.DISCONTINUITY_GAP) {
    throw new ReplayFoldError(
      "unsupported_gap_record",
      "pure-JS RFTB writer does not emit raw DISCONTINUITY_GAP records without gap metadata"
    );
  }
  const opB = encoder.encode(ev.op);
  const deps = ev.causalDeps ?? [];
  if (opB.length > 0xffff) {
    throw new ReplayFoldError("invalid_op", "op descriptor exceeds uint16 length limit");
  }
  if (deps.length > 0xffff) {
    throw new ReplayFoldError("invalid_deps", "causalDeps count exceeds uint16 length limit");
  }
  const inB = ev.inputBytes ?? new Uint8Array(0);
  const outB = ev.outputBytes ?? new Uint8Array(0);
  const snB = ev.stateSnapshotBytes ?? new Uint8Array(0);
  const flags = snB.length > 0 ? 0x01 : 0x00;

  const fixed = new Uint8Array(48);
  const fv = new DataView(fixed.buffer);
  fv.setBigUint64(0, ev.eventId, true);
  fv.setBigUint64(8, ev.actorId, true);
  fv.setBigUint64(16, ev.seqInActor, true);
  fixed[24] = ev.kind;
  fixed[25] = flags;
  fixed[26] = 0; // clock_tag = none
  fixed[27] = 0;
  fv.setUint16(28, deps.length, true);
  fv.setUint16(30, opB.length, true);
  fv.setUint32(32, 0, true); // clock_len
  fv.setUint32(36, inB.length, true);
  fv.setUint32(40, outB.length, true);
  fv.setUint32(44, snB.length, true);

  const depBuf = new Uint8Array(deps.length * 8);
  const dv = new DataView(depBuf.buffer);
  for (let i = 0; i < deps.length; i++) dv.setBigUint64(i * 8, BigInt(deps[i]), true);

  const body = concatBytes([fixed, depBuf, opB, inB, outB, snB]);
  const prefix = new Uint8Array(4);
  new DataView(prefix.buffer).setUint32(0, body.length, true);
  return concatBytes([prefix, body]);
}

function encodeMetadataChunk(entries) {
  const parts = [];
  for (const [k, v] of entries) {
    const kb = encoder.encode(k);
    const vb = encoder.encode(v);
    const kl = new Uint8Array(2);
    new DataView(kl.buffer).setUint16(0, kb.length, true);
    const vl = new Uint8Array(4);
    new DataView(vl.buffer).setUint32(0, vb.length, true);
    parts.push(kl, kb, vl, vb);
  }
  return packChunk(0x0003, 0, entries.length, concatBytes(parts));
}

function encodeTraceContextChunk(entries) {
  const buf = new Uint8Array(entries.length * 56);
  const dv = new DataView(buf.buffer);
  for (let i = 0; i < entries.length; i++) {
    const { eventId, ctx } = entries[i];
    const off = i * 56;
    const hlcPacked = packHlc64(ctx.hlcNs ?? 0n, ctx.hlcLogical ?? 0);
    dv.setBigUint64(off, eventId, true);
    dv.setBigUint64(off + 8, BigInt(ctx.traceIdHi ?? 0n), true);
    dv.setBigUint64(off + 16, BigInt(ctx.traceIdLo ?? 0n), true);
    dv.setBigUint64(off + 24, BigInt(ctx.originNodeId ?? 0n), true);
    dv.setBigUint64(off + 32, BigInt(ctx.originEventId ?? 0n), true);
    dv.setBigUint64(off + 40, hlcPacked, true);
    dv.setUint32(off + 48, Number(ctx.flags ?? 0), true);
    dv.setUint32(off + 52, 0, true);
  }
  return packChunk(0x0005, 0x0001, entries.length, buf);
}

export class Span {
  constructor(recorder, op, enterEventId) {
    this._rec = recorder;
    this._exitOp = `${op}.exit`;
    this.enterEventId = enterEventId;
    this.exitEventId = 0n;
    this._ended = false;
  }

  end(output) {
    if (this._ended) return this.exitEventId;
    this._ended = true;
    const deps = this.enterEventId > 0n ? [this.enterEventId] : [];
    this.exitEventId = this._rec.record(this._exitOp, {
      output,
      causalDeps: deps,
    });
    return this.exitEventId;
  }
}

if (typeof Symbol.dispose === "symbol") {
  Span.prototype[Symbol.dispose] = function () {
    this.end();
  };
}

export class Recorder {
  constructor(ctx, tracePath, options = {}) {
    this._ctx = ctx;
    this.tracePath = tracePath;
    this.traceId = BigInt(options.traceId ?? options.nodeId ?? 1n);
    this.nodeId = BigInt(options.nodeId ?? 1n);
    this.serviceName = String(options.serviceName ?? "node_svc");
    this._seed = BigInt(options.seed ?? 0n);
    this._force = Boolean(options.forceOverwrite ?? false);
    this._nextEventId = 1n;
    this._nextSeq = 1n;
    this._lastHlcNs = 1798000000000000n;
    this._events = [];
    this._traceContexts = [];
    this._closed = false;
  }

  actorId() {
    return 1n;
  }

  record(op, options = {}) {
    if (this._closed) throw new ReplayFoldError("stopped", "Recorder is already closed");
    if (!this._ctx.active) return 0n;
    const kind = options.kind ?? EventKind.OP;
    if (kind === EventKind.DISCONTINUITY_GAP) {
      throw new ReplayFoldError(
        "unsupported_gap_record",
        "pure-JS RFTB writer does not emit raw DISCONTINUITY_GAP records without gap metadata"
      );
    }
    const opStr = String(op);
    if (encoder.encode(opStr).length > 0xffff) {
      throw new ReplayFoldError("invalid_op", "op descriptor exceeds uint16 length limit");
    }
    const deps = options.causalDeps ? [...options.causalDeps] : [];
    if (deps.length > 0xffff) {
      throw new ReplayFoldError("invalid_deps", "causalDeps count exceeds uint16 length limit");
    }
    const eventId = this._nextEventId++;
    const seqInActor = this._nextSeq++;
    const ev = {
      eventId,
      actorId: 1n,
      seqInActor,
      kind,
      op: opStr,
      causalDeps: deps,
      inputBytes: toBytes(options.input),
      outputBytes: toBytes(options.output),
      stateSnapshotBytes: options.stateSnapshot !== undefined ? toBytes(options.stateSnapshot) : new Uint8Array(0),
    };
    this._events.push(ev);
    return eventId;
  }

  checkpoint(op, state, causalDeps = []) {
    return this.record(op, {
      kind: EventKind.CHECKPOINT,
      stateSnapshot: state,
      causalDeps,
    });
  }

  send(op, nodeId, payload = "{}", parentCtx = undefined) {
    if (this._closed) throw new ReplayFoldError("stopped", "Recorder is already closed");
    const parent = parentCtx ?? currentTraceContext();
    if (!this._ctx.active) {
      return {
        eventId: 0n,
        traceContext: parent ?? {
          traceIdHi: 0n,
          traceIdLo: 0n,
          originNodeId: BigInt(nodeId),
          originEventId: 0n,
          hlcNs: 0n,
          hlcLogical: 0,
          flags: TraceCtxFlag.SAMPLED | TraceCtxFlag.HAS_HLC,
        },
      };
    }
    const eventId = this._nextEventId++;
    const seqInActor = this._nextSeq++;
    const candidateNs = parent ? BigInt(parent.hlcNs) + 1000n : this._lastHlcNs + 1000n;
    this._lastHlcNs = candidateNs > this._lastHlcNs ? candidateNs : this._lastHlcNs + 1000n;
    const msgCtx = {
      traceIdHi: parent ? BigInt(parent.traceIdHi) : 0n,
      traceIdLo: parent ? BigInt(parent.traceIdLo) : eventId,
      originNodeId: BigInt(nodeId),
      originEventId: eventId,
      hlcNs: this._lastHlcNs,
      hlcLogical: 0,
      flags: TraceCtxFlag.SAMPLED | TraceCtxFlag.HAS_HLC,
    };
    this._events.push({
      eventId,
      actorId: 1n,
      seqInActor,
      kind: EventKind.SEND,
      op: String(op),
      causalDeps: [],
      inputBytes: toBytes(payload),
      outputBytes: new Uint8Array(0),
      stateSnapshotBytes: new Uint8Array(0),
    });
    this._traceContexts.push({ eventId, ctx: msgCtx });
    return { eventId, traceContext: msgCtx };
  }

  recv(op, rxCtx, payload = "{}") {
    if (this._closed) throw new ReplayFoldError("stopped", "Recorder is already closed");
    if (!this._ctx.active) return 0n;
    const eventId = this._nextEventId++;
    const seqInActor = this._nextSeq++;
    this._events.push({
      eventId,
      actorId: 1n,
      seqInActor,
      kind: EventKind.RECV,
      op: String(op),
      causalDeps: [],
      inputBytes: toBytes(payload),
      outputBytes: new Uint8Array(0),
      stateSnapshotBytes: new Uint8Array(0),
    });
    this._traceContexts.push({ eventId, ctx: { ...rxCtx } });
    return eventId;
  }

  span(op, parentDepId = 0n) {
    const deps = parentDepId > 0n ? [parentDepId] : [];
    const enterId = this.record(`${op}.enter`, { causalDeps: deps });
    return new Span(this, op, enterId);
  }

  runWithSpan(op, fn, parentDepId = 0n) {
    const sp = this.span(op, parentDepId);
    try {
      return fn(sp);
    } finally {
      sp.end();
    }
  }

  close() {
    if (this._closed) return;
    this._closed = true;
    if (!this._force && fs.existsSync(this.tracePath)) {
      throw new ReplayFoldError("io_error", `refusing to overwrite existing file: ${this.tracePath}`);
    }

    const optHasIndex = 0x00010000;
    const optHasSnapshots = 0x00020000;
    const optHasMeta = 0x00040000;
    const hasAnySnapshot = this._events.some((e) => e.stateSnapshotBytes && e.stateSnapshotBytes.length > 0);
    const hdr = new Uint8Array(64);
    const hv = new DataView(hdr.buffer);
    hdr.set([0x52, 0x46, 0x54, 0x42], 0); // "RFTB"
    hv.setUint16(4, 1, true);
    hv.setUint16(6, 0, true);
    hv.setUint16(8, 1, true);
    hv.setUint16(10, 0, true);
    hv.setUint16(12, 64, true);
    hv.setUint16(14, 0, true);
    hv.setUint32(16, optHasIndex | optHasMeta | (hasAnySnapshot ? optHasSnapshots : 0), true);
    hv.setUint16(20, 1, true); // CRC32C
    hv.setUint16(22, 0, true); // compression none
    hv.setBigUint64(24, this.traceId, true);
    hv.setBigUint64(32, this._seed, true);
    hv.setBigUint64(40, 0n, true);
    hv.setUint32(48, 262144, true);
    hv.setUint32(60, crc32c(hdr.subarray(0, 60)), true);

    const chunks = [];
    const indexEntries = [];
    let offset = 64n;

    const pushChunk = (cType, cFlags, rCount, buf, firstId = 0n, lastId = 0n) => {
      chunks.push(buf);
      indexEntries.push({
        off: offset,
        payloadLen: buf.length - 20,
        recordCount: rCount,
        cType,
        cFlags,
        firstId,
        lastId,
      });
      offset += BigInt(buf.length);
    };

    const metaChunk = encodeMetadataChunk([
      ["node_id", this.nodeId.toString()],
      ["service", this.serviceName],
    ]);
    pushChunk(0x0003, 0, 2, metaChunk);

    if (this._events.length > 0) {
      const maxChunkEvents = 256;
      const maxChunkBytes = 256 * 1024;
      let batch = [];
      let batchBytes = 0;
      let firstId = 0n;
      let lastId = 0n;
      const flushEvents = () => {
        if (batch.length === 0) return;
        const evChunk = packChunk(0x0001, 0, batch.length, concatBytes(batch));
        pushChunk(0x0001, 0, batch.length, evChunk, firstId, lastId);
        batch = [];
        batchBytes = 0;
      };
      for (const ev of this._events) {
        const recBytes = encodeEventRecord(ev);
        if (batch.length > 0 && (batch.length >= maxChunkEvents || batchBytes + recBytes.length > maxChunkBytes)) {
          flushEvents();
        }
        if (batch.length === 0) firstId = ev.eventId;
        lastId = ev.eventId;
        batch.push(recBytes);
        batchBytes += recBytes.length;
      }
      flushEvents();
    }

    if (this._traceContexts.length > 0) {
      const maxTcEntries = 200000;
      for (let off = 0; off < this._traceContexts.length; off += maxTcEntries) {
        const slice = this._traceContexts.slice(off, off + maxTcEntries);
        const tcChunk = encodeTraceContextChunk(slice);
        pushChunk(0x0005, 0x0001, slice.length, tcChunk);
      }
    }

    const totalChunks = BigInt(indexEntries.length);
    const offIndex = offset;
    const idxPayload = new Uint8Array(indexEntries.length * 40);
    const iv = new DataView(idxPayload.buffer);
    for (let i = 0; i < indexEntries.length; i++) {
      const e = indexEntries[i];
      const o = i * 40;
      iv.setBigUint64(o, e.off, true);
      iv.setUint32(o + 8, e.payloadLen, true);
      iv.setUint32(o + 12, e.recordCount, true);
      iv.setUint16(o + 16, e.cType, true);
      iv.setUint16(o + 18, e.cFlags, true);
      iv.setBigUint64(o + 20, e.firstId, true);
      iv.setBigUint64(o + 28, e.lastId, true);
      iv.setUint32(o + 36, 0, true);
    }
    const idxChunk = packChunk(0x0004, 0, indexEntries.length, idxPayload);
    chunks.push(idxChunk);
    const offTrailer = offIndex + BigInt(idxChunk.length);

    const trPayload = new Uint8Array(44);
    const tv = new DataView(trPayload.buffer);
    tv.setBigUint64(0, BigInt(this._events.length), true);
    tv.setBigUint64(8, 0n, true);
    tv.setBigUint64(16, totalChunks + 1n, true); // includes index chunk
    tv.setBigUint64(24, offIndex, true);
    tv.setBigUint64(32, offTrailer, true);
    trPayload.set([0x52, 0x46, 0x54, 0x45], 40); // "RFTE"
    chunks.push(packChunk(0xffff, 0, 0, trPayload));

    fs.mkdirSync(path.dirname(path.resolve(this.tracePath)), { recursive: true });
    fs.writeFileSync(this.tracePath, concatBytes([hdr, ...chunks]));
  }
}

if (typeof Symbol.dispose === "symbol") {
  Recorder.prototype[Symbol.dispose] = function () {
    this.close();
  };
}

export class Context {
  constructor(options = {}) {
    this.active = Boolean(options.startActive ?? true);
    this.cliPath = options.cliPath ?? defaultCliPath();
    this.nativeInfo = tryLoadNative(options.nativeLibPath);
  }

  setActive(active) {
    this.active = Boolean(active);
  }

  openRecorder(tracePath, options = {}) {
    return new Recorder(this, tracePath, options);
  }

  _runCli(args) {
    const res = spawnSync(this.cliPath, args, {
      encoding: "utf8",
      timeout: 30000,
    });
    if (res.error) {
      throw new ReplayFoldError("cli_spawn_failed", res.error.message);
    }
    let parsed = null;
    if (res.stdout && res.stdout.trim().startsWith("{")) {
      try {
        parsed = JSON.parse(res.stdout);
      } catch {
        parsed = null;
      }
    }
    return {
      exitCode: res.status ?? 1,
      stdout: res.stdout ?? "",
      stderr: res.stderr ?? "",
      json: parsed,
    };
  }

  verifyCpg(tracePath) {
    return this._runCli(["verify-cpg", tracePath]);
  }

  checkTraceFile(tracePath, specPath, options = {}) {
    const args = ["check-cpg", tracePath, "--spec", specPath];
    if (options.enforceCausalOrder) args.push("--enforce-causal-order");
    return this._runCli(args);
  }

  stitch(tracePaths, outPath, options = {}) {
    const args = ["stitch", ...tracePaths, "--out", outPath];
    if (options.force) args.push("--force");
    if (options.strictNoGaps) args.push("--strict-no-gaps");
    return this._runCli(args);
  }

  createBundle(options) {
    const args = [
      "bundle-create",
      options.tracePath,
      "--spec",
      options.specPath,
      "--out",
      options.outBundlePath,
    ];
    if (options.includeTla) args.push("--include-tla");
    if (options.includeSmt) args.push("--include-smt");
    if (options.minimized) args.push("--minimized");
    if (options.enforceCausalOrder) args.push("--enforce-causal-order");
    if (options.force) args.push("--force");
    return this._runCli(args);
  }

  verifyBundle(bundlePath, options = {}) {
    const args = ["bundle-verify", bundlePath];
    if (options.requireCausalOrder) args.push("--require-causal-order");
    if (options.expectedSpecHash) args.push("--expected-spec-hash", options.expectedSpecHash);
    if (options.expectedTraceRoot) args.push("--expected-root", options.expectedTraceRoot);
    return this._runCli(args);
  }

  close() {
    this.active = false;
  }
}

// Keep unused decoder check clean if extended later.
export const _internal = { decoder };
