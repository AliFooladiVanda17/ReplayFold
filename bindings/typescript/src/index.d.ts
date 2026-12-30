export declare const RF_ABI_VERSION_MAJOR: 1;
export declare const RF_ABI_VERSION_MINOR: 2;
export declare const RF_ABI_VERSION: number;
export declare const RF_WIRE_HEADER_BYTES: 32;
export declare const RF_TRACEPARENT_LEN: 55;

export declare const EventKind: Readonly<{
  readonly OP: 1;
  readonly SPAWN: 2;
  readonly JOIN: 3;
  readonly SYNC_SEND: 4;
  readonly SYNC_RECV: 5;
  readonly CHECKPOINT: 6;
  readonly DISCONTINUITY_GAP: 7;
  readonly THREAD_EXIT: 8;
  readonly METADATA: 9;
  readonly SEND: 10;
  readonly RECV: 11;
  readonly TRIGGER: 12;
}>;
export type EventKindValue = (typeof EventKind)[keyof typeof EventKind];

export declare const TraceCtxFlag: Readonly<{
  readonly SAMPLED: 0x01;
  readonly HAS_HLC: 0x02;
  readonly RETRANSMIT: 0x04;
}>;

export interface TraceContext {
  traceIdHi: bigint;
  traceIdLo: bigint;
  originNodeId: bigint;
  originEventId: bigint;
  hlcNs: bigint;
  hlcLogical: number;
  flags: number;
}

export interface W3cHeaders {
  traceparent: string;
  tracestate: string;
}

export interface NativeBindingInfo {
  loaded: boolean;
  path?: string;
  reason?: string;
  abiVersion?: number;
}

export interface RecordOptions {
  kind?: EventKindValue;
  input?: Uint8Array | string;
  output?: Uint8Array | string;
  stateSnapshot?: Uint8Array | string | Record<string, unknown>;
  causalDeps?: readonly bigint[];
}

export interface SendResult {
  eventId: bigint;
  traceContext: TraceContext;
}

export interface BundleCreateOptions {
  tracePath: string;
  specPath: string;
  outBundlePath: string;
  includeTla?: boolean;
  includeSmt?: boolean;
  minimized?: boolean;
  enforceCausalOrder?: boolean;
  force?: boolean;
}

export interface BundleVerifyOptions {
  requireCausalOrder?: boolean;
  expectedSpecHash?: string;
  expectedTraceRoot?: string;
}

export interface CliResult {
  exitCode: number;
  stdout: string;
  stderr: string;
  json: unknown;
}

export class ReplayFoldError extends Error {
  readonly code: string;
  constructor(code: string, message: string);
}

export function crc32c(bytes: Uint8Array): number;
export function encodeBinaryHeader(ctx: TraceContext): Uint8Array;
export function decodeBinaryHeader(header: Uint8Array): TraceContext;
export function formatW3cHeaders(ctx: TraceContext): W3cHeaders;
export function parseW3cHeaders(traceparent: string, tracestate?: string): TraceContext;

export function currentTraceContext(): TraceContext | undefined;
export function withTraceContext<T>(ctx: TraceContext, fn: () => T): T;

export function tryLoadNative(explicitPath?: string): NativeBindingInfo;

export class Span {
  readonly enterEventId: bigint;
  readonly exitEventId: bigint;
  end(output?: Uint8Array | string): bigint;
  [Symbol.dispose](): void;
}

export class Context {
  constructor(options?: { startActive?: boolean; cliPath?: string; nativeLibPath?: string });
  readonly active: boolean;
  readonly cliPath: string;
  readonly nativeInfo: NativeBindingInfo;
  setActive(active: boolean): void;
  openRecorder(
    tracePath: string,
    options?: {
      traceId?: bigint;
      nodeId?: bigint;
      serviceName?: string;
      seed?: bigint;
      forceOverwrite?: boolean;
    }
  ): Recorder;
  verifyCpg(tracePath: string): CliResult;
  checkTraceFile(tracePath: string, specPath: string, options?: { enforceCausalOrder?: boolean }): CliResult;
  stitch(tracePaths: readonly string[], outPath: string, options?: { force?: boolean; strictNoGaps?: boolean }): CliResult;
  createBundle(options: BundleCreateOptions): CliResult;
  verifyBundle(bundlePath: string, options?: BundleVerifyOptions): CliResult;
  close(): void;
}

export class Recorder {
  readonly tracePath: string;
  readonly nodeId: bigint;
  readonly serviceName: string;
  actorId(): bigint;
  record(op: string, options?: RecordOptions): bigint;
  checkpoint(op: string, state: Uint8Array | string | Record<string, unknown>, causalDeps?: readonly bigint[]): bigint;
  send(op: string, nodeId: bigint, payload?: Uint8Array | string, parentCtx?: TraceContext): SendResult;
  recv(op: string, rxCtx: TraceContext, payload?: Uint8Array | string): bigint;
  span(op: string, parentDepId?: bigint): Span;
  runWithSpan<T>(op: string, fn: (span: Span) => T, parentDepId?: bigint): T;
  close(): void;
  [Symbol.dispose](): void;
}
