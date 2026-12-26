"""Idiomatic, type-annotated Python SDK backed by replayfold_c (C99 ABI v1.1)."""

from __future__ import annotations

import contextvars
import ctypes
from dataclasses import dataclass
from enum import IntEnum
import functools
import json
import os
from pathlib import Path
import threading
from typing import Any, Callable, Iterator, Optional, Sequence, TypeVar

from . import _ffi

F = TypeVar("F", bound=Callable[..., Any])

_CURRENT_TRACE_CTX: contextvars.ContextVar[Optional["TraceContext"]] = contextvars.ContextVar(
    "replayfold_current_trace_ctx", default=None
)


class Status(IntEnum):
    OK = _ffi.RF_OK
    INVALID_ARG = _ffi.RF_ERR_INVALID_ARG
    ABI_MISMATCH = _ffi.RF_ERR_ABI_MISMATCH
    OOM = _ffi.RF_ERR_OOM
    BUFFER_TOO_SMALL = _ffi.RF_ERR_BUFFER_TOO_SMALL
    IO = _ffi.RF_ERR_IO
    MALFORMED = _ffi.RF_ERR_MALFORMED
    VIOLATION = _ffi.RF_ERR_VIOLATION
    INCONCLUSIVE_GAP = _ffi.RF_ERR_INCONCLUSIVE_GAP
    RESOURCE_LIMIT = _ffi.RF_ERR_RESOURCE_LIMIT
    STOPPED = _ffi.RF_ERR_STOPPED
    DROPPED_RING_FULL = _ffi.RF_ERR_DROPPED_RING_FULL
    DROPPED_OVERSIZE = _ffi.RF_ERR_DROPPED_OVERSIZE
    NOT_FOUND = _ffi.RF_ERR_NOT_FOUND
    INTERNAL = _ffi.RF_ERR_INTERNAL


class EventKind(IntEnum):
    OP = _ffi.RF_EVENT_OP
    SPAWN = _ffi.RF_EVENT_SPAWN
    JOIN = _ffi.RF_EVENT_JOIN
    SYNC_SEND = _ffi.RF_EVENT_SYNC_SEND
    SYNC_RECV = _ffi.RF_EVENT_SYNC_RECV
    CHECKPOINT = _ffi.RF_EVENT_CHECKPOINT
    DISCONTINUITY_GAP = _ffi.RF_EVENT_DISCONTINUITY_GAP
    THREAD_EXIT = _ffi.RF_EVENT_THREAD_EXIT
    METADATA = _ffi.RF_EVENT_METADATA
    SEND = _ffi.RF_EVENT_SEND
    RECV = _ffi.RF_EVENT_RECV


class MonitorStatus(IntEnum):
    SATISFIED = _ffi.RF_MONITOR_SATISFIED
    VIOLATED = _ffi.RF_MONITOR_VIOLATED
    INCONCLUSIVE_GAP = _ffi.RF_MONITOR_INCONCLUSIVE_GAP


class ReplayFoldError(RuntimeError):
    """Error raised when a ReplayFold C ABI call returns a non-OK status."""

    def __init__(self, status: int, message: str = "") -> None:
        self.status = Status(status) if status in Status._value2member_map_ else status
        detail = message or f"status={int(status)}"
        super().__init__(f"ReplayFold error ({detail})")


def _status_msg(lib: ctypes.CDLL, rc: int, ctx_ptr: Optional[ctypes.c_void_p] = None) -> str:
    raw = lib.rf_status_string(rc)
    name = raw.decode("utf-8", errors="replace") if raw else f"code_{rc}"
    if ctx_ptr:
        buf = ctypes.create_string_buffer(512)
        needed = ctypes.c_size_t(0)
        erc = lib.rf_last_error_message(ctx_ptr, buf, len(buf), ctypes.byref(needed))
        if erc == _ffi.RF_OK and buf.value:
            return f"{name}: {buf.value.decode('utf-8', errors='replace')}"
    return name


def _check(lib: ctypes.CDLL, rc: int, ctx_ptr: Optional[ctypes.c_void_p] = None) -> None:
    if rc != _ffi.RF_OK:
        raise ReplayFoldError(rc, _status_msg(lib, rc, ctx_ptr))


def _u8_view(data: Optional[bytes | bytearray | memoryview]) -> tuple[Any, int, Any]:
    if not data:
        return None, 0, None
    b = bytes(data)
    arr = (ctypes.c_uint8 * len(b)).from_buffer_copy(b)
    return arr, len(b), arr


def _deps_view(deps: Optional[Sequence[int]]) -> tuple[Any, int, Any]:
    if not deps:
        return None, 0, None
    arr = (ctypes.c_uint64 * len(deps))(*deps)
    return arr, len(deps), arr


def _path_bytes(path: str | os.PathLike[str]) -> bytes:
    raw = os.fspath(path)
    b = raw.encode("utf-8") if isinstance(raw, str) else bytes(raw)
    if b"\x00" in b:
        raise ReplayFoldError(_ffi.RF_ERR_INVALID_ARG, "path must not contain NUL bytes")
    return b


def _cstr_bytes(value: str, label: str) -> bytes:
    b = value.encode("utf-8")
    if b"\x00" in b:
        raise ReplayFoldError(_ffi.RF_ERR_INVALID_ARG, f"{label} must not contain NUL bytes")
    return b


class _HandleGate:
    """Thread-safe in-flight gate preventing GIL-released ctypes UAF and double-free."""

    def __init__(self, ptr: ctypes.c_void_p) -> None:
        self._cond = threading.Condition()
        self._ptr: Optional[ctypes.c_void_p] = ptr
        self._inflight = 0
        self._closing = False

    def enter(self, name: str) -> ctypes.c_void_p:
        with self._cond:
            if self._closing or self._ptr is None:
                raise ReplayFoldError(_ffi.RF_ERR_STOPPED, f"{name} is already closed")
            self._inflight += 1
            return self._ptr

    def exit(self) -> None:
        with self._cond:
            self._inflight -= 1
            if self._inflight == 0 and self._closing:
                self._cond.notify_all()

    def begin_close(self) -> Optional[ctypes.c_void_p]:
        with self._cond:
            if self._closing:
                return None
            self._closing = True
            while self._inflight > 0:
                self._cond.wait()
            ptr, self._ptr = self._ptr, None
            return ptr


@dataclass(frozen=True)
class TraceContext:
    trace_id_hi: int = 0
    trace_id_lo: int = 0
    origin_node_id: int = 0
    origin_event_id: int = 0
    hlc_ns: int = 0
    hlc_logical: int = 0
    flags: int = _ffi.RF_TRACE_CTX_FLAG_SAMPLED | _ffi.RF_TRACE_CTX_FLAG_HAS_HLC

    def _to_c(self) -> _ffi.RfTraceCtx:
        c = _ffi.RfTraceCtx()
        _ffi.init_struct(c)
        c.trace_id_hi = self.trace_id_hi
        c.trace_id_lo = self.trace_id_lo
        c.origin_node_id = self.origin_node_id
        c.origin_event_id = self.origin_event_id
        c.hlc_ns = self.hlc_ns
        c.hlc_logical = self.hlc_logical
        c.reserved0 = 0
        c.flags = self.flags
        return c

    @classmethod
    def _from_c(cls, c: _ffi.RfTraceCtx) -> "TraceContext":
        return cls(
            trace_id_hi=int(c.trace_id_hi),
            trace_id_lo=int(c.trace_id_lo),
            origin_node_id=int(c.origin_node_id),
            origin_event_id=int(c.origin_event_id),
            hlc_ns=int(c.hlc_ns),
            hlc_logical=int(c.hlc_logical),
            flags=int(c.flags),
        )


@dataclass(frozen=True)
class RecorderStats:
    produced: int
    delivered_events: int
    delivered_gap_events: int
    dropped_events: int
    dropped_ring_full: int
    dropped_oversize: int
    consumer_io_errors: int
    chunks_written: int
    registered_threads: int
    active_threads: int


@dataclass(frozen=True)
class ShmStats:
    published: int
    consumed: int
    dropped_full: int
    dropped_oversize: int
    torn_skipped: int
    producer_alive: bool
    producer_state: int


@dataclass(frozen=True)
class MonitorReport:
    status: MonitorStatus
    saw_gap: bool
    saw_truncation: bool
    causal_order_valid: bool
    total_events: int
    gap_events: int
    dropped_events: int
    truncated_events: int
    first_violating_event_id: int
    first_violating_step: int
    spec_hash_hex: str
    first_violating_rule_id: str


@dataclass(frozen=True)
class BundleSummary:
    trace_format: int
    verdict: MonitorStatus
    saw_gap: bool
    saw_truncation: bool
    causal_order_checked: bool
    minimized: bool
    has_tla: bool
    has_smt: bool
    monitor_rechecked: bool
    trace_id: int
    trace_event_count: int
    first_violating_event_id: int
    trace_merkle_root_hex: str
    spec_hash_hex: str
    binding_hash_hex: str
    first_violating_rule_id: str


@dataclass(frozen=True)
class DecodedEvent:
    event_id: int
    actor_id: int
    seq_in_actor: int
    kind: EventKind
    event_flags: int
    op: str
    dep_count: int
    input_len: int
    output_len: int
    state_snapshot: bytes


def _report_from_c(c: _ffi.RfMonitorReport) -> MonitorReport:
    return MonitorReport(
        status=MonitorStatus(c.status),
        saw_gap=bool(c.saw_gap),
        saw_truncation=bool(c.saw_truncation),
        causal_order_valid=bool(c.causal_order_valid),
        total_events=int(c.total_events),
        gap_events=int(c.gap_events),
        dropped_events=int(c.dropped_events),
        truncated_events=int(c.truncated_events),
        first_violating_event_id=int(c.first_violating_event_id),
        first_violating_step=int(c.first_violating_step),
        spec_hash_hex=bytes(c.spec_hash).hex(),
        first_violating_rule_id=bytes(c.first_violating_rule_id).split(b"\0", 1)[0].decode(
            "utf-8", errors="replace"
        ),
    )


def _bundle_from_c(c: _ffi.RfBundleSummary) -> BundleSummary:
    return BundleSummary(
        trace_format=int(c.trace_format),
        verdict=MonitorStatus(c.verdict),
        saw_gap=bool(c.saw_gap),
        saw_truncation=bool(c.saw_truncation),
        causal_order_checked=bool(c.causal_order_checked),
        minimized=bool(c.minimized),
        has_tla=bool(c.has_tla),
        has_smt=bool(c.has_smt),
        monitor_rechecked=bool(c.monitor_rechecked),
        trace_id=int(c.trace_id),
        trace_event_count=int(c.trace_event_count),
        first_violating_event_id=int(c.first_violating_event_id),
        trace_merkle_root_hex=bytes(c.trace_merkle_root).hex(),
        spec_hash_hex=bytes(c.spec_hash).hex(),
        binding_hash_hex=bytes(c.binding_hash).hex(),
        first_violating_rule_id=bytes(c.first_violating_rule_id).split(b"\0", 1)[0].decode(
            "utf-8", errors="replace"
        ),
    )


def abi_version(lib_path: Optional[str | os.PathLike[str]] = None) -> int:
    return int(_ffi.load_library(lib_path).rf_abi_version())


def version_string(lib_path: Optional[str | os.PathLike[str]] = None) -> str:
    raw = _ffi.load_library(lib_path).rf_version_string()
    return raw.decode("utf-8", errors="replace") if raw else ""


def global_set_active(active: bool, lib_path: Optional[str | os.PathLike[str]] = None) -> None:
    _ffi.load_library(lib_path).rf_global_set_active(1 if active else 0)


def global_is_active(lib_path: Optional[str | os.PathLike[str]] = None) -> bool:
    return bool(_ffi.load_library(lib_path).rf_global_is_active())


def encode_binary_header(
    ctx: TraceContext, lib_path: Optional[str | os.PathLike[str]] = None
) -> bytes:
    lib = _ffi.load_library(lib_path)
    c_ctx = ctx._to_c()
    buf = (ctypes.c_uint8 * _ffi.RF_WIRE_HEADER_BYTES)()
    _check(lib, lib.rf_trace_ctx_encode_wire32(ctypes.byref(c_ctx), buf))
    return bytes(buf)


def decode_binary_header(
    header: bytes | bytearray | memoryview,
    lib_path: Optional[str | os.PathLike[str]] = None,
) -> TraceContext:
    b = bytes(header)
    if len(b) != _ffi.RF_WIRE_HEADER_BYTES:
        raise ReplayFoldError(_ffi.RF_ERR_MALFORMED, "wire32 header must be exactly 32 bytes")
    lib = _ffi.load_library(lib_path)
    buf = (ctypes.c_uint8 * _ffi.RF_WIRE_HEADER_BYTES).from_buffer_copy(b)
    out = _ffi.RfTraceCtx()
    _check(lib, lib.rf_trace_ctx_decode_wire32(buf, ctypes.byref(out)))
    return TraceContext._from_c(out)


def format_w3c_headers(
    ctx: TraceContext, lib_path: Optional[str | os.PathLike[str]] = None
) -> tuple[str, str]:
    lib = _ffi.load_library(lib_path)
    c_ctx = ctx._to_c()
    tp = ctypes.create_string_buffer(64)
    ts = ctypes.create_string_buffer(64)
    tp_len = ctypes.c_size_t(0)
    ts_len = ctypes.c_size_t(0)
    _check(
        lib,
        lib.rf_trace_ctx_format_w3c(
            ctypes.byref(c_ctx),
            tp,
            len(tp),
            ctypes.byref(tp_len),
            ts,
            len(ts),
            ctypes.byref(ts_len),
        ),
    )
    return tp.raw[: tp_len.value].decode("ascii"), ts.raw[: ts_len.value].decode("ascii")


def parse_w3c_headers(
    traceparent: str,
    tracestate: str = "",
    lib_path: Optional[str | os.PathLike[str]] = None,
) -> TraceContext:
    lib = _ffi.load_library(lib_path)
    try:
        tp_b = traceparent.encode("ascii")
        ts_b = tracestate.encode("ascii")
    except UnicodeEncodeError as exc:
        raise ReplayFoldError(_ffi.RF_ERR_MALFORMED, f"W3C headers must be ASCII: {exc}") from exc
    if b"\x00" in tp_b or b"\x00" in ts_b:
        raise ReplayFoldError(_ffi.RF_ERR_MALFORMED, "W3C headers must not contain NUL bytes")
    out = _ffi.RfTraceCtx()
    _check(
        lib,
        lib.rf_trace_ctx_parse_w3c(
            tp_b, len(tp_b), ts_b if ts_b else None, len(ts_b), ctypes.byref(out)
        ),
    )
    return TraceContext._from_c(out)


def current_trace_context() -> Optional[TraceContext]:
    return _CURRENT_TRACE_CTX.get()


class Context:
    """ReplayFold runtime context with reference-counted child lifetime safety."""

    def __init__(
        self,
        *,
        start_active: bool = True,
        lib_path: Optional[str | os.PathLike[str]] = None,
    ) -> None:
        self._lib = _ffi.load_library(lib_path)
        opts = _ffi.RfContextOptions()
        _ffi.init_struct(opts)
        opts.start_active = 1 if start_active else 0
        ptr = ctypes.c_void_p()
        _check(self._lib, self._lib.rf_context_create(ctypes.byref(opts), ctypes.byref(ptr)))
        self._lock = threading.Lock()
        self._ptr: Optional[ctypes.c_void_p] = ptr
        self._children = 0
        self._close_requested = False

    def _acquire_child(self) -> ctypes.c_void_p:
        with self._lock:
            if self._ptr is None or self._close_requested:
                raise ReplayFoldError(_ffi.RF_ERR_STOPPED, "Context is already closed")
            self._children += 1
            return self._ptr

    def _release_child(self) -> None:
        to_destroy: Optional[ctypes.c_void_p] = None
        with self._lock:
            if self._children > 0:
                self._children -= 1
            if self._close_requested and self._children == 0 and self._ptr is not None:
                to_destroy, self._ptr = self._ptr, None
        if to_destroy is not None:
            self._lib.rf_context_destroy(to_destroy)

    @property
    def active(self) -> bool:
        try:
            ptr = self._acquire_child()
        except ReplayFoldError:
            return False
        try:
            return bool(self._lib.rf_context_is_active(ptr))
        finally:
            self._release_child()

    def set_active(self, active: bool) -> None:
        ptr = self._acquire_child()
        try:
            _check(self._lib, self._lib.rf_context_set_active(ptr, 1 if active else 0), ptr)
        finally:
            self._release_child()

    def open_recorder(
        self,
        trace_path: str | os.PathLike[str],
        *,
        trace_id: int = 1,
        seed: int = 0,
        ring_capacity: int = 4096,
        force_overwrite: bool = False,
        write_index: bool = True,
    ) -> "Recorder":
        return Recorder(
            self,
            trace_path,
            trace_id=trace_id,
            seed=seed,
            ring_capacity=ring_capacity,
            force_overwrite=force_overwrite,
            write_index=write_index,
        )

    def create_shm_ring(
        self,
        name: str,
        *,
        node_id: int = 1,
        service_name: str = "",
        slot_count: int = 4096,
        slot_payload_bytes: int = 512,
        mpsc: bool = False,
    ) -> "ShmRing":
        return ShmRing.create(
            self,
            name,
            node_id=node_id,
            service_name=service_name,
            slot_count=slot_count,
            slot_payload_bytes=slot_payload_bytes,
            mpsc=mpsc,
        )

    def open_shm_ring(self, name: str) -> "ShmRing":
        return ShmRing.open(self, name)

    def open_monitor(
        self, spec_json: str | dict[str, Any], *, enforce_causal_order: bool = True
    ) -> "Monitor":
        return Monitor(self, spec_json, enforce_causal_order=enforce_causal_order)

    def check_trace_file(
        self,
        trace_path: str | os.PathLike[str],
        spec_path: str | os.PathLike[str],
        *,
        enforce_causal_order: bool = True,
    ) -> MonitorReport:
        ptr = self._acquire_child()
        try:
            opts = _ffi.RfMonitorOptions()
            _ffi.init_struct(opts)
            opts.enforce_causal_order = 1 if enforce_causal_order else 0
            rep = _ffi.RfMonitorReport()
            _ffi.init_struct(rep)
            rc = self._lib.rf_monitor_check_trace_file(
                ptr,
                _path_bytes(trace_path),
                _path_bytes(spec_path),
                ctypes.byref(opts),
                ctypes.byref(rep),
            )
            if rc not in (_ffi.RF_OK, _ffi.RF_ERR_VIOLATION, _ffi.RF_ERR_INCONCLUSIVE_GAP):
                _check(self._lib, rc, ptr)
            return _report_from_c(rep)
        finally:
            self._release_child()

    def open_replay(self, trace_path: str | os.PathLike[str]) -> "Replay":
        return Replay(self, trace_path)

    def create_bundle(
        self,
        trace_path: str | os.PathLike[str],
        spec_path: str | os.PathLike[str],
        out_bundle_path: str | os.PathLike[str],
        *,
        include_tla: bool = True,
        include_smt: bool = True,
        minimized: bool = False,
        enforce_causal_order: bool = True,
        force_overwrite: bool = False,
    ) -> BundleSummary:
        ptr = self._acquire_child()
        try:
            opts = _ffi.RfBundleCreateOptions()
            _ffi.init_struct(opts)
            opts.trace_path = _path_bytes(trace_path)
            opts.spec_path = _path_bytes(spec_path)
            opts.out_bundle_path = _path_bytes(out_bundle_path)
            opts.include_tla = 1 if include_tla else 0
            opts.include_smt = 1 if include_smt else 0
            opts.minimized = 1 if minimized else 0
            opts.enforce_causal_order = 1 if enforce_causal_order else 0
            opts.force_overwrite = 1 if force_overwrite else 0
            out = _ffi.RfBundleSummary()
            _ffi.init_struct(out)
            _check(
                self._lib,
                self._lib.rf_bundle_create_file(ptr, ctypes.byref(opts), ctypes.byref(out)),
                ptr,
            )
            return _bundle_from_c(out)
        finally:
            self._release_child()

    def verify_bundle(
        self,
        bundle_path: str | os.PathLike[str],
        *,
        recheck_monitor: bool = True,
        require_causal_order_checked: bool = False,
        expected_spec_hash: Optional[bytes] = None,
        expected_trace_root: Optional[bytes] = None,
    ) -> BundleSummary:
        ptr = self._acquire_child()
        try:
            opts = _ffi.RfBundleVerifyOptions()
            _ffi.init_struct(opts)
            opts.bundle_path = _path_bytes(bundle_path)
            opts.recheck_monitor = 1 if recheck_monitor else 0
            opts.require_causal_order_checked = 1 if require_causal_order_checked else 0
            if expected_spec_hash is not None:
                if len(expected_spec_hash) != 32:
                    raise ValueError("expected_spec_hash must be 32 bytes")
                opts.has_expected_spec_hash = 1
                ctypes.memmove(opts.expected_spec_hash, expected_spec_hash, 32)
            if expected_trace_root is not None:
                if len(expected_trace_root) != 32:
                    raise ValueError("expected_trace_root must be 32 bytes")
                opts.has_expected_trace_root = 1
                ctypes.memmove(opts.expected_trace_root, expected_trace_root, 32)
            out = _ffi.RfBundleSummary()
            _ffi.init_struct(out)
            _check(
                self._lib,
                self._lib.rf_bundle_verify_file(ptr, ctypes.byref(opts), ctypes.byref(out)),
                ptr,
            )
            return _bundle_from_c(out)
        finally:
            self._release_child()

    def close(self) -> None:
        to_destroy: Optional[ctypes.c_void_p] = None
        with self._lock:
            self._close_requested = True
            if self._children == 0 and self._ptr is not None:
                to_destroy, self._ptr = self._ptr, None
        if to_destroy is not None:
            self._lib.rf_context_destroy(to_destroy)

    def __enter__(self) -> "Context":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass


class Span:
    """Scoped causal span emitting paired entry and exit events."""

    def __init__(self, recorder: "Recorder", op: str, dep_id: int = 0) -> None:
        self._rec = recorder
        self._op = op
        self._parent_dep = dep_id
        self.enter_event_id = 0
        self.exit_event_id = 0
        self._closed = False

    def __enter__(self) -> "Span":
        deps = [self._parent_dep] if self._parent_dep else None
        self.enter_event_id = self._rec.record(f"{self._op}.enter", causal_deps=deps)
        return self

    def __exit__(self, exc_type: object, exc: object, *_: object) -> None:
        if not self._closed:
            self._closed = True
            out = (
                json.dumps({"error": str(exc)}, separators=(",", ":")).encode("utf-8")
                if exc_type is not None
                else None
            )
            deps = [self.enter_event_id] if self.enter_event_id else None
            self.exit_event_id = self._rec.record(
                f"{self._op}.exit", output=out, causal_deps=deps
            )


class Recorder:
    """Thread-safe lock-free RFTB v1 file recorder."""

    def __init__(
        self,
        ctx: Context,
        trace_path: str | os.PathLike[str],
        *,
        trace_id: int = 1,
        seed: int = 0,
        ring_capacity: int = 4096,
        force_overwrite: bool = False,
        write_index: bool = True,
    ) -> None:
        self._ctx = ctx
        self._lib = ctx._lib
        self._ctx_ptr = ctx._acquire_child()
        self._gate: Optional[_HandleGate] = None
        try:
            cfg = _ffi.RfRecorderConfig()
            _ffi.init_struct(cfg)
            cfg.ring_capacity = ring_capacity
            cfg.trace_id = trace_id
            cfg.seed = seed
            cfg.write_index = 1 if write_index else 0
            cfg.force_overwrite = 1 if force_overwrite else 0
            rec_ptr = ctypes.c_void_p()
            _check(
                self._lib,
                self._lib.rf_recorder_open_file(
                    self._ctx_ptr, _path_bytes(trace_path), ctypes.byref(cfg), ctypes.byref(rec_ptr)
                ),
                self._ctx_ptr,
            )
            self._gate = _HandleGate(rec_ptr)
        except Exception:
            self._ctx._release_child()
            raise

    def _enter(self) -> ctypes.c_void_p:
        if self._gate is None:
            raise ReplayFoldError(_ffi.RF_ERR_STOPPED, "Recorder is already closed")
        return self._gate.enter("Recorder")

    def _exit(self) -> None:
        if self._gate is not None:
            self._gate.exit()

    def actor_id(self) -> int:
        ptr = self._enter()
        try:
            return int(self._lib.rf_recorder_actor_id(ptr))
        finally:
            self._exit()

    def record(
        self,
        op: str,
        *,
        kind: EventKind = EventKind.OP,
        input: Optional[bytes | bytearray] = None,
        output: Optional[bytes | bytearray] = None,
        state_snapshot: Optional[bytes | bytearray | dict[str, Any]] = None,
        causal_deps: Optional[Sequence[int]] = None,
    ) -> int:
        ptr = self._enter()
        try:
            if not self._ctx.active:
                return 0
            op_b = op.encode("utf-8")
            in_p, in_n, _in_keep = _u8_view(input)
            out_p, out_n, _out_keep = _u8_view(output)
            snap_raw: Optional[bytes] = None
            if isinstance(state_snapshot, dict):
                snap_raw = json.dumps(state_snapshot, separators=(",", ":"), sort_keys=True).encode(
                    "utf-8"
                )
            elif state_snapshot is not None:
                snap_raw = bytes(state_snapshot)
            sn_p, sn_n, _sn_keep = _u8_view(snap_raw)
            dep_p, dep_n, _dep_keep = _deps_view(causal_deps)

            ev = _ffi.RfEventDesc()
            _ffi.init_struct(ev)
            ev.kind = int(kind)
            ev.op_descriptor = op_b
            ev.op_descriptor_len = len(op_b)
            ev.causal_deps = dep_p
            ev.causal_dep_count = dep_n
            ev.input_bytes = in_p
            ev.input_len = in_n
            ev.output_bytes = out_p
            ev.output_len = out_n
            ev.has_state_snapshot = 1 if sn_n > 0 else 0
            ev.state_snapshot_bytes = sn_p
            ev.state_snapshot_len = sn_n
            ev_id = ctypes.c_uint64(0)
            _check(
                self._lib,
                self._lib.rf_recorder_record_event(ptr, ctypes.byref(ev), ctypes.byref(ev_id)),
                self._ctx_ptr,
            )
            return int(ev_id.value)
        finally:
            self._exit()

    def checkpoint(
        self,
        op: str,
        state: bytes | str | dict[str, Any],
        *,
        causal_deps: Optional[Sequence[int]] = None,
    ) -> int:
        ptr = self._enter()
        try:
            if not self._ctx.active:
                return 0
            op_b = _cstr_bytes(op, "op")
            if isinstance(state, dict):
                state_b = json.dumps(state, separators=(",", ":"), sort_keys=True).encode("utf-8")
            elif isinstance(state, str):
                state_b = state.encode("utf-8")
            else:
                state_b = bytes(state)
            sn_p, sn_n, _sn_keep = _u8_view(state_b)
            dep_p, dep_n, _dep_keep = _deps_view(causal_deps)
            ev_id = ctypes.c_uint64(0)
            _check(
                self._lib,
                self._lib.rf_recorder_record_checkpoint(
                    ptr, op_b, sn_p, sn_n, dep_p, dep_n, ctypes.byref(ev_id)
                ),
                self._ctx_ptr,
            )
            return int(ev_id.value)
        finally:
            self._exit()

    def send(
        self,
        op: str,
        node_id: int,
        payload: Optional[bytes | bytearray] = None,
        parent_ctx: Optional[TraceContext] = None,
    ) -> tuple[int, TraceContext]:
        ptr = self._enter()
        try:
            eff_parent = parent_ctx if parent_ctx is not None else _CURRENT_TRACE_CTX.get()
            if not self._ctx.active:
                return 0, eff_parent if eff_parent is not None else TraceContext()
            op_b = _cstr_bytes(op, "op")
            p_in, p_n, _p_keep = _u8_view(payload)
            c_parent = eff_parent._to_c() if eff_parent is not None else None
            out_ctx = _ffi.RfTraceCtx()
            ev_id = ctypes.c_uint64(0)
            _check(
                self._lib,
                self._lib.rf_recorder_record_send(
                    ptr,
                    op_b,
                    node_id,
                    ctypes.byref(c_parent) if c_parent is not None else None,
                    p_in,
                    p_n,
                    ctypes.byref(out_ctx),
                    ctypes.byref(ev_id),
                ),
                self._ctx_ptr,
            )
            return int(ev_id.value), TraceContext._from_c(out_ctx)
        finally:
            self._exit()

    def recv(
        self,
        op: str,
        rx_ctx: TraceContext,
        payload: Optional[bytes | bytearray] = None,
    ) -> int:
        ptr = self._enter()
        try:
            if not self._ctx.active:
                return 0
            op_b = _cstr_bytes(op, "op")
            p_in, p_n, _p_keep = _u8_view(payload)
            c_rx = rx_ctx._to_c()
            ev_id = ctypes.c_uint64(0)
            _check(
                self._lib,
                self._lib.rf_recorder_record_recv(
                    ptr, op_b, ctypes.byref(c_rx), p_in, p_n, ctypes.byref(ev_id)
                ),
                self._ctx_ptr,
            )
            return int(ev_id.value)
        finally:
            self._exit()

    def span(self, op: str, *, dep_id: int = 0) -> Span:
        return Span(self, op, dep_id=dep_id)

    def flush(self, *, sync_storage: bool = False) -> None:
        ptr = self._enter()
        try:
            _check(self._lib, self._lib.rf_recorder_flush(ptr, 1 if sync_storage else 0), self._ctx_ptr)
        finally:
            self._exit()

    def stats(self) -> RecorderStats:
        ptr = self._enter()
        try:
            st = _ffi.RfRecorderStats()
            _ffi.init_struct(st)
            _check(self._lib, self._lib.rf_recorder_get_stats(ptr, ctypes.byref(st)), self._ctx_ptr)
            return RecorderStats(
                produced=int(st.produced),
                delivered_events=int(st.delivered_events),
                delivered_gap_events=int(st.delivered_gap_events),
                dropped_events=int(st.dropped_events),
                dropped_ring_full=int(st.dropped_ring_full),
                dropped_oversize=int(st.dropped_oversize),
                consumer_io_errors=int(st.consumer_io_errors),
                chunks_written=int(st.chunks_written),
                registered_threads=int(st.registered_threads),
                active_threads=int(st.active_threads),
            )
        finally:
            self._exit()

    def close(self) -> None:
        gate = self._gate
        if gate is None:
            return
        ptr = gate.begin_close()
        if ptr is not None:
            try:
                _check(self._lib, self._lib.rf_recorder_close(ptr), self._ctx_ptr)
            finally:
                self._ctx._release_child()

    def __enter__(self) -> "Recorder":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass


def trace(recorder: Recorder, op: Optional[str] = None) -> Callable[[F], F]:
    """Decorator wrapping a callable inside `with recorder.span(op):`."""

    def decorator(fn: F) -> F:
        span_op = op or fn.__name__

        @functools.wraps(fn)
        def wrapped(*args: Any, **kwargs: Any) -> Any:
            with recorder.span(span_op):
                return fn(*args, **kwargs)

        return wrapped  # type: ignore[return-value]

    return decorator


class ShmRing:
    """Zero-stall shared-memory sidecar ring producer/handle."""

    def __init__(self, ctx: Context, ptr: ctypes.c_void_p, ctx_ptr: ctypes.c_void_p) -> None:
        self._ctx = ctx
        self._lib = ctx._lib
        self._ctx_ptr = ctx_ptr
        self._gate = _HandleGate(ptr)

    @classmethod
    def create(
        cls,
        ctx: Context,
        name: str,
        *,
        node_id: int = 1,
        service_name: str = "",
        slot_count: int = 4096,
        slot_payload_bytes: int = 512,
        mpsc: bool = False,
    ) -> "ShmRing":
        name_b = _cstr_bytes(name, "name")
        sn = _cstr_bytes(service_name, "service_name")
        if len(sn) >= 64:
            raise ValueError("service_name must be < 64 UTF-8 bytes")
        ctx_ptr = ctx._acquire_child()
        try:
            cfg = _ffi.RfShmConfig()
            _ffi.init_struct(cfg)
            cfg.slot_count = slot_count
            cfg.slot_payload_bytes = slot_payload_bytes
            cfg.node_id = node_id
            cfg.flags = _ffi.RF_SHM_FLAG_MPSC if mpsc else 0
            cfg.reserved0 = 0
            if sn:
                ctypes.memmove(cfg.service_name, sn, len(sn))
            ptr = ctypes.c_void_p()
            _check(
                ctx._lib,
                ctx._lib.rf_shm_create(ctx_ptr, name_b, ctypes.byref(cfg), ctypes.byref(ptr)),
                ctx_ptr,
            )
            return cls(ctx, ptr, ctx_ptr)
        except Exception:
            ctx._release_child()
            raise

    @classmethod
    def open(cls, ctx: Context, name: str) -> "ShmRing":
        name_b = _cstr_bytes(name, "name")
        ctx_ptr = ctx._acquire_child()
        try:
            ptr = ctypes.c_void_p()
            _check(
                ctx._lib,
                ctx._lib.rf_shm_open(ctx_ptr, name_b, ctypes.byref(ptr)),
                ctx_ptr,
            )
            return cls(ctx, ptr, ctx_ptr)
        except Exception:
            ctx._release_child()
            raise

    def publish(
        self,
        op: str,
        *,
        kind: EventKind = EventKind.OP,
        input: Optional[bytes | bytearray] = None,
        output: Optional[bytes | bytearray] = None,
        state_snapshot: Optional[bytes | bytearray | dict[str, Any]] = None,
        causal_deps: Optional[Sequence[int]] = None,
        trace_ctx: Optional[TraceContext] = None,
    ) -> int:
        ptr = self._gate.enter("ShmRing")
        try:
            if not self._ctx.active:
                return 0
            op_b = op.encode("utf-8")
            in_p, in_n, _in_k = _u8_view(input)
            out_p, out_n, _out_k = _u8_view(output)
            snap_b: Optional[bytes] = None
            if isinstance(state_snapshot, dict):
                snap_b = json.dumps(state_snapshot, separators=(",", ":"), sort_keys=True).encode("utf-8")
            elif state_snapshot is not None:
                snap_b = bytes(state_snapshot)
            sn_p, sn_n, _sn_k = _u8_view(snap_b)
            dep_p, dep_n, _dep_k = _deps_view(causal_deps)

            ev = _ffi.RfEventDesc()
            _ffi.init_struct(ev)
            ev.kind = int(kind)
            ev.op_descriptor = op_b
            ev.op_descriptor_len = len(op_b)
            ev.causal_deps = dep_p
            ev.causal_dep_count = dep_n
            ev.input_bytes = in_p
            ev.input_len = in_n
            ev.output_bytes = out_p
            ev.output_len = out_n
            ev.has_state_snapshot = 1 if sn_n > 0 else 0
            ev.state_snapshot_bytes = sn_p
            ev.state_snapshot_len = sn_n
            c_tc = trace_ctx._to_c() if trace_ctx is not None else None
            ev_id = ctypes.c_uint64(0)
            _check(
                self._lib,
                self._lib.rf_shm_publish(
                    ptr,
                    ctypes.byref(ev),
                    ctypes.byref(c_tc) if c_tc is not None else None,
                    ctypes.byref(ev_id),
                ),
                self._ctx_ptr,
            )
            return int(ev_id.value)
        finally:
            self._gate.exit()

    def mark_producer_exit(self) -> None:
        ptr = self._gate.enter("ShmRing")
        try:
            _check(self._lib, self._lib.rf_shm_mark_producer_exit(ptr), self._ctx_ptr)
        finally:
            self._gate.exit()

    def stats(self) -> ShmStats:
        ptr = self._gate.enter("ShmRing")
        try:
            st = _ffi.RfShmStats()
            _ffi.init_struct(st)
            _check(self._lib, self._lib.rf_shm_get_stats(ptr, ctypes.byref(st)), self._ctx_ptr)
            return ShmStats(
                published=int(st.published),
                consumed=int(st.consumed),
                dropped_full=int(st.dropped_full),
                dropped_oversize=int(st.dropped_oversize),
                torn_skipped=int(st.torn_skipped),
                producer_alive=bool(st.producer_alive),
                producer_state=int(st.producer_state),
            )
        finally:
            self._gate.exit()

    def close(self) -> None:
        ptr = self._gate.begin_close()
        if ptr is not None:
            try:
                self._lib.rf_shm_close(ptr)
            finally:
                self._ctx._release_child()

    def __enter__(self) -> "ShmRing":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass


class Monitor:
    """Streaming online invariant monitor handle."""

    def __init__(
        self, ctx: Context, spec_json: str | dict[str, Any], *, enforce_causal_order: bool = True
    ) -> None:
        self._ctx = ctx
        self._lib = ctx._lib
        self._ctx_ptr = ctx._acquire_child()
        self._gate: Optional[_HandleGate] = None
        try:
            raw = (
                json.dumps(spec_json, separators=(",", ":")).encode("utf-8")
                if isinstance(spec_json, dict)
                else spec_json.encode("utf-8")
            )
            opts = _ffi.RfMonitorOptions()
            _ffi.init_struct(opts)
            opts.enforce_causal_order = 1 if enforce_causal_order else 0
            ptr = ctypes.c_void_p()
            _check(
                self._lib,
                self._lib.rf_monitor_create_from_json(
                    self._ctx_ptr, raw, len(raw), ctypes.byref(opts), ctypes.byref(ptr)
                ),
                self._ctx_ptr,
            )
            self._gate = _HandleGate(ptr)
        except Exception:
            self._ctx._release_child()
            raise

    def feed(
        self,
        event_id: int,
        actor_id: int,
        seq_in_actor: int,
        op: str,
        *,
        kind: EventKind = EventKind.OP,
        input: Optional[bytes | bytearray] = None,
        state_snapshot: Optional[bytes | bytearray | dict[str, Any]] = None,
        causal_deps: Optional[Sequence[int]] = None,
    ) -> None:
        if self._gate is None:
            raise ReplayFoldError(_ffi.RF_ERR_STOPPED, "Monitor is already closed")
        ptr = self._gate.enter("Monitor")
        try:
            op_b = op.encode("utf-8")
            in_p, in_n, _ik = _u8_view(input)
            snap_b: Optional[bytes] = None
            if isinstance(state_snapshot, dict):
                snap_b = json.dumps(state_snapshot, separators=(",", ":"), sort_keys=True).encode("utf-8")
            elif state_snapshot is not None:
                snap_b = bytes(state_snapshot)
            sn_p, sn_n, _sk = _u8_view(snap_b)
            dep_p, dep_n, _dk = _deps_view(causal_deps)

            ev = _ffi.RfEventDesc()
            _ffi.init_struct(ev)
            ev.kind = int(kind)
            ev.op_descriptor = op_b
            ev.op_descriptor_len = len(op_b)
            ev.causal_deps = dep_p
            ev.causal_dep_count = dep_n
            ev.input_bytes = in_p
            ev.input_len = in_n
            ev.has_state_snapshot = 1 if sn_n > 0 else 0
            ev.state_snapshot_bytes = sn_p
            ev.state_snapshot_len = sn_n
            _check(
                self._lib,
                self._lib.rf_monitor_feed_event(
                    ptr, event_id, actor_id, seq_in_actor, ctypes.byref(ev)
                ),
                self._ctx_ptr,
            )
        finally:
            self._gate.exit()

    def finalize(self) -> MonitorReport:
        if self._gate is None:
            raise ReplayFoldError(_ffi.RF_ERR_STOPPED, "Monitor is already closed")
        ptr = self._gate.enter("Monitor")
        try:
            rep = _ffi.RfMonitorReport()
            _ffi.init_struct(rep)
            rc = self._lib.rf_monitor_finalize(ptr, ctypes.byref(rep))
            if rc not in (_ffi.RF_OK, _ffi.RF_ERR_VIOLATION, _ffi.RF_ERR_INCONCLUSIVE_GAP):
                _check(self._lib, rc, self._ctx_ptr)
            return _report_from_c(rep)
        finally:
            self._gate.exit()

    def close(self) -> None:
        gate = self._gate
        if gate is None:
            return
        ptr = gate.begin_close()
        if ptr is not None:
            try:
                self._lib.rf_monitor_destroy(ptr)
            finally:
                self._ctx._release_child()

    def __enter__(self) -> "Monitor":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass


class Replay:
    """Deterministic single-threaded RFTB/RFTF trace replay cursor."""

    def __init__(self, ctx: Context, trace_path: str | os.PathLike[str]) -> None:
        self._ctx = ctx
        self._lib = ctx._lib
        self._ctx_ptr = ctx._acquire_child()
        self._gate: Optional[_HandleGate] = None
        try:
            ptr = ctypes.c_void_p()
            _check(
                self._lib,
                self._lib.rf_replay_open_file(self._ctx_ptr, _path_bytes(trace_path), ctypes.byref(ptr)),
                self._ctx_ptr,
            )
            self._gate = _HandleGate(ptr)
        except Exception:
            self._ctx._release_child()
            raise

    def __len__(self) -> int:
        if self._gate is None:
            return 0
        try:
            ptr = self._gate.enter("Replay")
        except ReplayFoldError:
            return 0
        try:
            count = ctypes.c_uint64(0)
            _check(self._lib, self._lib.rf_replay_event_count(ptr, ctypes.byref(count)), self._ctx_ptr)
            return int(count.value)
        finally:
            self._gate.exit()

    def reset(self) -> None:
        if self._gate is None:
            raise ReplayFoldError(_ffi.RF_ERR_STOPPED, "Replay is already closed")
        ptr = self._gate.enter("Replay")
        try:
            _check(self._lib, self._lib.rf_replay_reset(ptr), self._ctx_ptr)
        finally:
            self._gate.exit()

    def seek(self, index: int) -> None:
        if self._gate is None:
            raise ReplayFoldError(_ffi.RF_ERR_STOPPED, "Replay is already closed")
        ptr = self._gate.enter("Replay")
        try:
            _check(self._lib, self._lib.rf_replay_seek(ptr, index), self._ctx_ptr)
        finally:
            self._gate.exit()

    def next_event(self) -> Optional[DecodedEvent]:
        if self._gate is None:
            raise ReplayFoldError(_ffi.RF_ERR_STOPPED, "Replay is already closed")
        ptr = self._gate.enter("Replay")
        try:
            dec = _ffi.RfDecodedEvent()
            _ffi.init_struct(dec)
            op_buf = ctypes.create_string_buffer(512)
            state_buf = (ctypes.c_uint8 * 4096)()
            rc = self._lib.rf_replay_next_event(
                ptr, ctypes.byref(dec), op_buf, len(op_buf), state_buf, len(state_buf)
            )
            if rc == _ffi.RF_ERR_STOPPED:
                return None
            if rc == _ffi.RF_ERR_BUFFER_TOO_SMALL:
                op_cap = max(512, int(dec.op_len) + 1)
                st_cap = max(4096, int(dec.state_snapshot_len))
                op_buf = ctypes.create_string_buffer(op_cap)
                state_buf = (ctypes.c_uint8 * st_cap)()
                _ffi.init_struct(dec)
                rc = self._lib.rf_replay_next_event(
                    ptr, ctypes.byref(dec), op_buf, op_cap, state_buf, st_cap
                )
            _check(self._lib, rc, self._ctx_ptr)
            return DecodedEvent(
                event_id=int(dec.event_id),
                actor_id=int(dec.actor_id),
                seq_in_actor=int(dec.seq_in_actor),
                kind=EventKind(dec.kind),
                event_flags=int(dec.event_flags),
                op=op_buf.raw[: int(dec.op_len)].decode("utf-8", errors="replace"),
                dep_count=int(dec.dep_count),
                input_len=int(dec.input_len),
                output_len=int(dec.output_len),
                state_snapshot=bytes(state_buf[: int(dec.state_snapshot_len)]),
            )
        finally:
            self._gate.exit()

    def __iter__(self) -> Iterator[DecodedEvent]:
        while True:
            ev = self.next_event()
            if ev is None:
                break
            yield ev

    def close(self) -> None:
        gate = self._gate
        if gate is None:
            return
        ptr = gate.begin_close()
        if ptr is not None:
            try:
                self._lib.rf_replay_close(ptr)
            finally:
                self._ctx._release_child()

    def __enter__(self) -> "Replay":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass
