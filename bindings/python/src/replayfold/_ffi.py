"""Low-level ctypes definitions matching sdk/c/include/replayfold/replayfold_c.h (ABI v1.2)."""

from __future__ import annotations

import ctypes
import os
from pathlib import Path
import sys
from typing import Optional

RF_ABI_VERSION_MAJOR = 1
RF_ABI_VERSION_MINOR = 2
RF_ABI_VERSION = (RF_ABI_VERSION_MAJOR << 16) | RF_ABI_VERSION_MINOR

RF_WIRE_HEADER_BYTES = 32
RF_TRACEPARENT_LEN = 55

# Status codes (rf_status_t)
RF_OK = 0
RF_ERR_INVALID_ARG = 1
RF_ERR_ABI_MISMATCH = 2
RF_ERR_OOM = 3
RF_ERR_BUFFER_TOO_SMALL = 4
RF_ERR_IO = 5
RF_ERR_MALFORMED = 6
RF_ERR_VIOLATION = 7
RF_ERR_INCONCLUSIVE_GAP = 8
RF_ERR_RESOURCE_LIMIT = 9
RF_ERR_STOPPED = 10
RF_ERR_DROPPED_RING_FULL = 11
RF_ERR_DROPPED_OVERSIZE = 12
RF_ERR_NOT_FOUND = 13
RF_ERR_INTERNAL = 14

# Event kinds
RF_EVENT_OP = 1
RF_EVENT_SPAWN = 2
RF_EVENT_JOIN = 3
RF_EVENT_SYNC_SEND = 4
RF_EVENT_SYNC_RECV = 5
RF_EVENT_CHECKPOINT = 6
RF_EVENT_DISCONTINUITY_GAP = 7
RF_EVENT_THREAD_EXIT = 8
RF_EVENT_METADATA = 9
RF_EVENT_SEND = 10
RF_EVENT_RECV = 11
RF_EVENT_TRIGGER = 12

# Trace context flags
RF_TRACE_CTX_FLAG_SAMPLED = 0x01
RF_TRACE_CTX_FLAG_HAS_HLC = 0x02
RF_TRACE_CTX_FLAG_RETRANSMIT = 0x04

# SHM flags
RF_SHM_FLAG_MPSC = 0x01

# Backpressure / oversize
RF_BACKPRESSURE_BLOCK = 0
RF_BACKPRESSURE_DROP_WITH_MARKER = 1
RF_BACKPRESSURE_FLUSH_ASYNC = 2
RF_OVERSIZE_DROP_WITH_MARKER = 0
RF_OVERSIZE_TRUNCATE_WITH_FLAG = 1

# Monitor verdicts
RF_MONITOR_SATISFIED = 0
RF_MONITOR_VIOLATED = 1
RF_MONITOR_INCONCLUSIVE_GAP = 2

# Trace formats
RF_TRACE_FORMAT_RFTB = 1
RF_TRACE_FORMAT_RFTF = 2


# Callback types (RF_CALL is __cdecl on Windows, standard C calling convention elsewhere).
ALLOC_FN = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t)
FREE_FN = ctypes.CFUNCTYPE(
    None, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t
)
CLOCK_NOW_NS_FN = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_void_p)
ENTROPY_NEXT_U64_FN = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_void_p)
SCHEDULE_YIELD_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint32)
IO_HOOK_FN = ctypes.CFUNCTYPE(
    None,
    ctypes.c_void_p,
    ctypes.c_char_p,
    ctypes.c_uint64,
    ctypes.POINTER(ctypes.c_uint8),
    ctypes.c_size_t,
    ctypes.c_int32,
)
ENV_GET_FN = ctypes.CFUNCTYPE(
    ctypes.c_int32,
    ctypes.c_void_p,
    ctypes.c_char_p,
    ctypes.c_char_p,
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t),
)


class RfAllocator(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("user_data", ctypes.c_void_p),
        ("alloc_fn", ALLOC_FN),
        ("free_fn", FREE_FN),
    ]


class RfSeams(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("user_data", ctypes.c_void_p),
        ("clock_now_ns", CLOCK_NOW_NS_FN),
        ("entropy_next_u64", ENTROPY_NEXT_U64_FN),
        ("schedule_yield", SCHEDULE_YIELD_FN),
        ("io_hook", IO_HOOK_FN),
        ("env_get", ENV_GET_FN),
    ]


class RfContextOptions(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("start_active", ctypes.c_uint32),
        ("reserved0", ctypes.c_uint32),
        ("allocator", RfAllocator),
    ]


class RfRecorderConfig(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("ring_capacity", ctypes.c_uint32),
        ("high_watermark_percent", ctypes.c_uint32),
        ("backpressure_policy", ctypes.c_uint32),
        ("oversize_policy", ctypes.c_uint32),
        ("flush_interval_ms", ctypes.c_uint32),
        ("write_index", ctypes.c_uint32),
        ("force_overwrite", ctypes.c_uint32),
        ("reserved0", ctypes.c_uint32),
        ("trace_id", ctypes.c_uint64),
        ("seed", ctypes.c_uint64),
        ("feature_flags", ctypes.c_uint32),
        ("max_chunk_events", ctypes.c_uint32),
        ("max_chunk_bytes", ctypes.c_uint64),
    ]


class RfRecorderStats(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("produced", ctypes.c_uint64),
        ("delivered_events", ctypes.c_uint64),
        ("delivered_gap_events", ctypes.c_uint64),
        ("dropped_events", ctypes.c_uint64),
        ("dropped_ring_full", ctypes.c_uint64),
        ("dropped_oversize", ctypes.c_uint64),
        ("consumer_io_errors", ctypes.c_uint64),
        ("chunks_written", ctypes.c_uint64),
        ("registered_threads", ctypes.c_uint64),
        ("active_threads", ctypes.c_uint64),
    ]


class RfEventDesc(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("kind", ctypes.c_uint32),
        ("has_state_snapshot", ctypes.c_uint32),
        ("op_descriptor", ctypes.c_char_p),
        ("op_descriptor_len", ctypes.c_size_t),
        ("causal_deps", ctypes.POINTER(ctypes.c_uint64)),
        ("causal_dep_count", ctypes.c_size_t),
        ("input_bytes", ctypes.POINTER(ctypes.c_uint8)),
        ("input_len", ctypes.c_size_t),
        ("output_bytes", ctypes.POINTER(ctypes.c_uint8)),
        ("output_len", ctypes.c_size_t),
        ("state_snapshot_bytes", ctypes.POINTER(ctypes.c_uint8)),
        ("state_snapshot_len", ctypes.c_size_t),
    ]


class RfDecodedEvent(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("event_id", ctypes.c_uint64),
        ("actor_id", ctypes.c_uint64),
        ("seq_in_actor", ctypes.c_uint64),
        ("kind", ctypes.c_uint32),
        ("event_flags", ctypes.c_uint32),
        ("op_len", ctypes.c_size_t),
        ("dep_count", ctypes.c_size_t),
        ("input_len", ctypes.c_size_t),
        ("output_len", ctypes.c_size_t),
        ("state_snapshot_len", ctypes.c_size_t),
    ]


class RfMonitorOptions(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("enforce_causal_order", ctypes.c_uint32),
        ("reserved0", ctypes.c_uint32),
    ]


class RfMonitorReport(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("status", ctypes.c_uint32),
        ("saw_gap", ctypes.c_uint32),
        ("saw_truncation", ctypes.c_uint32),
        ("causal_order_valid", ctypes.c_uint32),
        ("total_events", ctypes.c_uint64),
        ("gap_events", ctypes.c_uint64),
        ("dropped_events", ctypes.c_uint64),
        ("truncated_events", ctypes.c_uint64),
        ("first_violating_event_id", ctypes.c_uint64),
        ("first_violating_step", ctypes.c_uint64),
        ("spec_hash", ctypes.c_uint8 * 32),
        ("first_violating_rule_id", ctypes.c_char * 128),
    ]


class RfBundleCreateOptions(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("trace_path", ctypes.c_char_p),
        ("spec_path", ctypes.c_char_p),
        ("out_bundle_path", ctypes.c_char_p),
        ("include_tla", ctypes.c_uint32),
        ("include_smt", ctypes.c_uint32),
        ("minimized", ctypes.c_uint32),
        ("enforce_causal_order", ctypes.c_uint32),
        ("force_overwrite", ctypes.c_uint32),
        ("has_original_root", ctypes.c_uint32),
        ("original_merkle_root", ctypes.c_uint8 * 32),
    ]


class RfBundleVerifyOptions(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("bundle_path", ctypes.c_char_p),
        ("recheck_monitor", ctypes.c_uint32),
        ("require_causal_order_checked", ctypes.c_uint32),
        ("has_expected_spec_hash", ctypes.c_uint32),
        ("has_expected_trace_root", ctypes.c_uint32),
        ("expected_spec_hash", ctypes.c_uint8 * 32),
        ("expected_trace_root", ctypes.c_uint8 * 32),
    ]


class RfBundleSummary(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("trace_format", ctypes.c_uint32),
        ("verdict", ctypes.c_uint32),
        ("saw_gap", ctypes.c_uint32),
        ("saw_truncation", ctypes.c_uint32),
        ("causal_order_checked", ctypes.c_uint32),
        ("minimized", ctypes.c_uint32),
        ("has_tla", ctypes.c_uint32),
        ("has_smt", ctypes.c_uint32),
        ("monitor_rechecked", ctypes.c_uint32),
        ("reserved0", ctypes.c_uint32),
        ("trace_id", ctypes.c_uint64),
        ("trace_event_count", ctypes.c_uint64),
        ("first_violating_event_id", ctypes.c_uint64),
        ("trace_merkle_root", ctypes.c_uint8 * 32),
        ("spec_hash", ctypes.c_uint8 * 32),
        ("binding_hash", ctypes.c_uint8 * 32),
        ("first_violating_rule_id", ctypes.c_char * 128),
    ]


class RfTraceCtx(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("trace_id_hi", ctypes.c_uint64),
        ("trace_id_lo", ctypes.c_uint64),
        ("origin_node_id", ctypes.c_uint64),
        ("origin_event_id", ctypes.c_uint64),
        ("hlc_ns", ctypes.c_uint64),
        ("hlc_logical", ctypes.c_uint16),
        ("reserved0", ctypes.c_uint16),
        ("flags", ctypes.c_uint32),
    ]


class RfShmConfig(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("slot_count", ctypes.c_uint32),
        ("slot_payload_bytes", ctypes.c_uint32),
        ("node_id", ctypes.c_uint64),
        ("flags", ctypes.c_uint32),
        ("reserved0", ctypes.c_uint32),
        ("service_name", ctypes.c_char * 64),
    ]


class RfShmStats(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("published", ctypes.c_uint64),
        ("consumed", ctypes.c_uint64),
        ("dropped_full", ctypes.c_uint64),
        ("dropped_oversize", ctypes.c_uint64),
        ("torn_skipped", ctypes.c_uint64),
        ("producer_alive", ctypes.c_uint32),
        ("producer_state", ctypes.c_uint32),
    ]


def init_struct(obj: ctypes.Structure) -> ctypes.Structure:
    ctypes.memset(ctypes.byref(obj), 0, ctypes.sizeof(obj))
    obj.struct_size = ctypes.sizeof(obj)
    obj.abi_version = RF_ABI_VERSION
    return obj


def _lib_filenames() -> tuple[str, ...]:
    if sys.platform == "win32":
        return ("replayfold_c.dll",)
    if sys.platform == "darwin":
        return ("libreplayfold_c.dylib",)
    return ("libreplayfold_c.so",)


def find_library_path(explicit_path: Optional[str | os.PathLike[str]] = None) -> Path:
    if explicit_path is not None:
        p = Path(explicit_path)
        if not p.is_file():
            raise FileNotFoundError(f"ReplayFold shared library not found: {p}")
        return p
    env = os.environ.get("REPLAYFOLD_LIB_PATH")
    if env:
        p = Path(env)
        if not p.is_file():
            raise FileNotFoundError(f"REPLAYFOLD_LIB_PATH does not point to a file: {p}")
        return p
    repo_root = Path(__file__).resolve().parents[4]
    names = _lib_filenames()
    search_dirs = [
        Path(__file__).resolve().parent,
        repo_root / "build" / "win-msvc-release",
        repo_root / "build" / "win-clang-release",
        repo_root / "build" / "win-msvc-debug",
        repo_root / "build" / "win-clang-debug",
        repo_root / "build" / "linux-gcc-release",
        repo_root / "build" / "linux-clang-release",
        repo_root / "build" / "macos-clang-release",
        repo_root / "build" / "install" / "bin",
        repo_root / "build" / "install" / "lib",
        Path("/usr/local/lib"),
        Path("/usr/lib"),
    ]
    for d in search_dirs:
        for name in names:
            cand = d / name
            if cand.is_file():
                return cand
    raise FileNotFoundError(
        "Unable to locate replayfold_c shared library. Set REPLAYFOLD_LIB_PATH or pass lib_path."
    )


def _bind_functions(lib: ctypes.CDLL) -> ctypes.CDLL:
    c_vp = ctypes.c_void_p
    c_i32 = ctypes.c_int32
    c_u16 = ctypes.c_uint16
    c_u32 = ctypes.c_uint32
    c_u64 = ctypes.c_uint64
    c_sz = ctypes.c_size_t
    c_cp = ctypes.c_char_p
    c_mcp = ctypes.POINTER(ctypes.c_char)
    c_u8p = ctypes.POINTER(ctypes.c_uint8)
    c_u64p = ctypes.POINTER(ctypes.c_uint64)
    c_szp = ctypes.POINTER(ctypes.c_size_t)
    c_vpp = ctypes.POINTER(c_vp)

    specs: list[tuple[str, list[object], object]] = [
        ("rf_abi_version", [], c_u32),
        ("rf_version_string", [], c_cp),
        ("rf_status_string", [c_i32], c_cp),
        ("rf_last_error_message", [c_vp, c_mcp, c_sz, c_szp], c_i32),
        ("rf_context_create", [ctypes.POINTER(RfContextOptions), c_vpp], c_i32),
        ("rf_context_destroy", [c_vp], None),
        ("rf_context_set_active", [c_vp, c_i32], c_i32),
        ("rf_context_is_active", [c_vp], c_i32),
        ("rf_global_set_active", [c_i32], None),
        ("rf_global_is_active", [], c_i32),
        ("rf_context_set_seams", [c_vp, ctypes.POINTER(RfSeams)], c_i32),
        ("rf_context_get_seams", [c_vp, ctypes.POINTER(RfSeams)], c_i32),
        ("rf_seam_now_ns", [c_vp], c_u64),
        ("rf_seam_next_u64", [c_vp], c_u64),
        ("rf_seam_yield", [c_vp, c_u32], None),
        ("rf_seam_io", [c_vp, c_cp, c_u64, c_u8p, c_sz, c_i32], None),
        ("rf_seam_get_env", [c_vp, c_cp, c_mcp, c_sz, c_szp], c_i32),
        ("rf_recorder_open_file", [c_vp, c_cp, ctypes.POINTER(RfRecorderConfig), c_vpp], c_i32),
        ("rf_recorder_close", [c_vp], c_i32),
        ("rf_recorder_actor_id", [c_vp], c_u64),
        ("rf_recorder_record_event", [c_vp, ctypes.POINTER(RfEventDesc), c_u64p], c_i32),
        ("rf_recorder_record_op", [c_vp, c_cp, c_u8p, c_sz, c_u8p, c_sz, c_u64p], c_i32),
        (
            "rf_recorder_record_checkpoint",
            [c_vp, c_cp, c_u8p, c_sz, c_u64p, c_sz, c_u64p],
            c_i32,
        ),
        ("rf_recorder_flush", [c_vp, c_i32], c_i32),
        ("rf_recorder_get_stats", [c_vp, ctypes.POINTER(RfRecorderStats)], c_i32),
        (
            "rf_monitor_create_from_json",
            [c_vp, c_cp, c_sz, ctypes.POINTER(RfMonitorOptions), c_vpp],
            c_i32,
        ),
        ("rf_monitor_destroy", [c_vp], None),
        ("rf_monitor_feed_event", [c_vp, c_u64, c_u64, c_u64, ctypes.POINTER(RfEventDesc)], c_i32),
        ("rf_monitor_finalize", [c_vp, ctypes.POINTER(RfMonitorReport)], c_i32),
        (
            "rf_monitor_check_trace_file",
            [c_vp, c_cp, c_cp, ctypes.POINTER(RfMonitorOptions), ctypes.POINTER(RfMonitorReport)],
            c_i32,
        ),
        ("rf_replay_open_file", [c_vp, c_cp, c_vpp], c_i32),
        ("rf_replay_close", [c_vp], None),
        ("rf_replay_event_count", [c_vp, c_u64p], c_i32),
        ("rf_replay_reset", [c_vp], c_i32),
        ("rf_replay_seek", [c_vp, c_u64], c_i32),
        (
            "rf_replay_next_event",
            [c_vp, ctypes.POINTER(RfDecodedEvent), c_mcp, c_sz, c_u8p, c_sz],
            c_i32,
        ),
        (
            "rf_bundle_create_file",
            [c_vp, ctypes.POINTER(RfBundleCreateOptions), ctypes.POINTER(RfBundleSummary)],
            c_i32,
        ),
        (
            "rf_bundle_verify_file",
            [c_vp, ctypes.POINTER(RfBundleVerifyOptions), ctypes.POINTER(RfBundleSummary)],
            c_i32,
        ),
        (
            "rf_trace_ctx_init",
            [ctypes.POINTER(RfTraceCtx), c_u64, c_u64, c_u64, c_u64, c_u64, c_u16, c_u32],
            c_i32,
        ),
        ("rf_trace_ctx_encode_wire32", [ctypes.POINTER(RfTraceCtx), ctypes.c_uint8 * 32], c_i32),
        (
            "rf_trace_ctx_decode_wire32",
            [ctypes.c_uint8 * 32, ctypes.POINTER(RfTraceCtx)],
            c_i32,
        ),
        (
            "rf_trace_ctx_format_w3c",
            [ctypes.POINTER(RfTraceCtx), c_mcp, c_sz, c_szp, c_mcp, c_sz, c_szp],
            c_i32,
        ),
        ("rf_trace_ctx_parse_w3c", [c_cp, c_sz, c_cp, c_sz, ctypes.POINTER(RfTraceCtx)], c_i32),
        (
            "rf_recorder_record_send",
            [
                c_vp,
                c_cp,
                c_u64,
                ctypes.POINTER(RfTraceCtx),
                c_u8p,
                c_sz,
                ctypes.POINTER(RfTraceCtx),
                c_u64p,
            ],
            c_i32,
        ),
        (
            "rf_recorder_record_recv",
            [c_vp, c_cp, ctypes.POINTER(RfTraceCtx), c_u8p, c_sz, c_u64p],
            c_i32,
        ),
        ("rf_shm_create", [c_vp, c_cp, ctypes.POINTER(RfShmConfig), c_vpp], c_i32),
        ("rf_shm_open", [c_vp, c_cp, c_vpp], c_i32),
        ("rf_shm_close", [c_vp], None),
        (
            "rf_shm_publish",
            [c_vp, ctypes.POINTER(RfEventDesc), ctypes.POINTER(RfTraceCtx), c_u64p],
            c_i32,
        ),
        ("rf_shm_mark_producer_exit", [c_vp], c_i32),
        ("rf_shm_get_stats", [c_vp, ctypes.POINTER(RfShmStats)], c_i32),
    ]
    for name, argtypes, restype in specs:
        fn = getattr(lib, name)
        fn.argtypes = argtypes
        fn.restype = restype
    return lib


_LOADED_LIBS: dict[Path, ctypes.CDLL] = {}


def load_library(explicit_path: Optional[str | os.PathLike[str]] = None) -> ctypes.CDLL:
    path = find_library_path(explicit_path).resolve()
    cached = _LOADED_LIBS.get(path)
    if cached is not None:
        return cached
    lib = _bind_functions(ctypes.CDLL(str(path)))
    abi = int(lib.rf_abi_version())
    major = abi >> 16
    minor = abi & 0xFFFF
    if major != RF_ABI_VERSION_MAJOR or minor < RF_ABI_VERSION_MINOR:
        raise RuntimeError(
            f"Incompatible ReplayFold ABI version {major}.{minor} in {path}; "
            f"expected >= {RF_ABI_VERSION_MAJOR}.{RF_ABI_VERSION_MINOR}"
        )
    _LOADED_LIBS[path] = lib
    return lib
