//! Raw FFI declarations strictly matching `sdk/c/include/replayfold/replayfold_c.h` (ABI v1.1).
#![allow(non_camel_case_types, non_snake_case, dead_code)]

use core::ffi::{c_char, c_void};
use core::mem::size_of;

pub const RF_ABI_VERSION_MAJOR: u32 = 1;
pub const RF_ABI_VERSION_MINOR: u32 = 1;
pub const RF_ABI_VERSION: u32 = (RF_ABI_VERSION_MAJOR << 16) | RF_ABI_VERSION_MINOR;

pub const RF_WIRE_HEADER_BYTES: usize = 32;
pub const RF_TRACEPARENT_LEN: usize = 55;

pub type rf_status_t = i32;
pub const RF_OK: rf_status_t = 0;
pub const RF_ERR_INVALID_ARG: rf_status_t = 1;
pub const RF_ERR_ABI_MISMATCH: rf_status_t = 2;
pub const RF_ERR_OOM: rf_status_t = 3;
pub const RF_ERR_BUFFER_TOO_SMALL: rf_status_t = 4;
pub const RF_ERR_IO: rf_status_t = 5;
pub const RF_ERR_MALFORMED: rf_status_t = 6;
pub const RF_ERR_VIOLATION: rf_status_t = 7;
pub const RF_ERR_INCONCLUSIVE_GAP: rf_status_t = 8;
pub const RF_ERR_RESOURCE_LIMIT: rf_status_t = 9;
pub const RF_ERR_STOPPED: rf_status_t = 10;
pub const RF_ERR_DROPPED_RING_FULL: rf_status_t = 11;
pub const RF_ERR_DROPPED_OVERSIZE: rf_status_t = 12;
pub const RF_ERR_NOT_FOUND: rf_status_t = 13;
pub const RF_ERR_INTERNAL: rf_status_t = 14;

pub const RF_EVENT_OP: u32 = 1;
pub const RF_EVENT_SPAWN: u32 = 2;
pub const RF_EVENT_JOIN: u32 = 3;
pub const RF_EVENT_SYNC_SEND: u32 = 4;
pub const RF_EVENT_SYNC_RECV: u32 = 5;
pub const RF_EVENT_CHECKPOINT: u32 = 6;
pub const RF_EVENT_DISCONTINUITY_GAP: u32 = 7;
pub const RF_EVENT_THREAD_EXIT: u32 = 8;
pub const RF_EVENT_METADATA: u32 = 9;
pub const RF_EVENT_SEND: u32 = 10;
pub const RF_EVENT_RECV: u32 = 11;

pub const RF_TRACE_CTX_FLAG_SAMPLED: u32 = 0x01;
pub const RF_TRACE_CTX_FLAG_HAS_HLC: u32 = 0x02;
pub const RF_TRACE_CTX_FLAG_RETRANSMIT: u32 = 0x04;
pub const RF_SHM_FLAG_MPSC: u32 = 0x01;

pub const RF_MONITOR_SATISFIED: u32 = 0;
pub const RF_MONITOR_VIOLATED: u32 = 1;
pub const RF_MONITOR_INCONCLUSIVE_GAP: u32 = 2;

pub const RF_TRACE_FORMAT_RFTB: u32 = 1;
pub const RF_TRACE_FORMAT_RFTF: u32 = 2;

// Opaque handle tags
#[repr(C)]
pub struct rf_context {
    _private: [u8; 0],
}
#[repr(C)]
pub struct rf_recorder {
    _private: [u8; 0],
}
#[repr(C)]
pub struct rf_monitor {
    _private: [u8; 0],
}
#[repr(C)]
pub struct rf_replay {
    _private: [u8; 0],
}
#[repr(C)]
pub struct rf_shm_ring {
    _private: [u8; 0],
}

pub type rf_context_t = rf_context;
pub type rf_recorder_t = rf_recorder;
pub type rf_monitor_t = rf_monitor;
pub type rf_replay_t = rf_replay;
pub type rf_shm_ring_t = rf_shm_ring;

// Callback signatures match RF_CALL (__cdecl on Windows, standard C elsewhere).
pub type rf_alloc_fn = Option<unsafe extern "C" fn(user_data: *mut c_void, size: usize, alignment: usize) -> *mut c_void>;
pub type rf_free_fn = Option<unsafe extern "C" fn(user_data: *mut c_void, ptr: *mut c_void, size: usize, alignment: usize)>;
pub type rf_clock_now_ns_fn = Option<unsafe extern "C" fn(user_data: *mut c_void) -> u64>;
pub type rf_entropy_next_u64_fn = Option<unsafe extern "C" fn(user_data: *mut c_void) -> u64>;
pub type rf_schedule_yield_fn = Option<unsafe extern "C" fn(user_data: *mut c_void, site_id: u32)>;
pub type rf_io_hook_fn = Option<
    unsafe extern "C" fn(
        user_data: *mut c_void,
        op_name: *const c_char,
        handle_id: u64,
        data: *const u8,
        len: usize,
        result_code: i32,
    ),
>;
pub type rf_env_get_fn = Option<
    unsafe extern "C" fn(
        user_data: *mut c_void,
        key: *const c_char,
        out_buf: *mut c_char,
        buf_cap: usize,
        out_len: *mut usize,
    ) -> i32,
>;

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_allocator_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub user_data: *mut c_void,
    pub alloc_fn: rf_alloc_fn,
    pub free_fn: rf_free_fn,
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_seams_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub user_data: *mut c_void,
    pub clock_now_ns: rf_clock_now_ns_fn,
    pub entropy_next_u64: rf_entropy_next_u64_fn,
    pub schedule_yield: rf_schedule_yield_fn,
    pub io_hook: rf_io_hook_fn,
    pub env_get: rf_env_get_fn,
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_context_options_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub start_active: u32,
    pub reserved0: u32,
    pub allocator: rf_allocator_t,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct rf_recorder_config_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub ring_capacity: u32,
    pub high_watermark_percent: u32,
    pub backpressure_policy: u32,
    pub oversize_policy: u32,
    pub flush_interval_ms: u32,
    pub write_index: u32,
    pub force_overwrite: u32,
    pub reserved0: u32,
    pub trace_id: u64,
    pub seed: u64,
    pub feature_flags: u32,
    pub max_chunk_events: u32,
    pub max_chunk_bytes: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct rf_recorder_stats_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub produced: u64,
    pub delivered_events: u64,
    pub delivered_gap_events: u64,
    pub dropped_events: u64,
    pub dropped_ring_full: u64,
    pub dropped_oversize: u64,
    pub consumer_io_errors: u64,
    pub chunks_written: u64,
    pub registered_threads: u64,
    pub active_threads: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_event_desc_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub kind: u32,
    pub has_state_snapshot: u32,
    pub op_descriptor: *const c_char,
    pub op_descriptor_len: usize,
    pub causal_deps: *const u64,
    pub causal_dep_count: usize,
    pub input_bytes: *const u8,
    pub input_len: usize,
    pub output_bytes: *const u8,
    pub output_len: usize,
    pub state_snapshot_bytes: *const u8,
    pub state_snapshot_len: usize,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct rf_decoded_event_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub event_id: u64,
    pub actor_id: u64,
    pub seq_in_actor: u64,
    pub kind: u32,
    pub event_flags: u32,
    pub op_len: usize,
    pub dep_count: usize,
    pub input_len: usize,
    pub output_len: usize,
    pub state_snapshot_len: usize,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct rf_monitor_options_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub enforce_causal_order: u32,
    pub reserved0: u32,
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_monitor_report_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub status: u32,
    pub saw_gap: u32,
    pub saw_truncation: u32,
    pub causal_order_valid: u32,
    pub total_events: u64,
    pub gap_events: u64,
    pub dropped_events: u64,
    pub truncated_events: u64,
    pub first_violating_event_id: u64,
    pub first_violating_step: u64,
    pub spec_hash: [u8; 32],
    pub first_violating_rule_id: [c_char; 128],
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_bundle_create_options_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub trace_path: *const c_char,
    pub spec_path: *const c_char,
    pub out_bundle_path: *const c_char,
    pub include_tla: u32,
    pub include_smt: u32,
    pub minimized: u32,
    pub enforce_causal_order: u32,
    pub force_overwrite: u32,
    pub has_original_root: u32,
    pub original_merkle_root: [u8; 32],
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_bundle_verify_options_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub bundle_path: *const c_char,
    pub recheck_monitor: u32,
    pub require_causal_order_checked: u32,
    pub has_expected_spec_hash: u32,
    pub has_expected_trace_root: u32,
    pub expected_spec_hash: [u8; 32],
    pub expected_trace_root: [u8; 32],
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_bundle_summary_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub trace_format: u32,
    pub verdict: u32,
    pub saw_gap: u32,
    pub saw_truncation: u32,
    pub causal_order_checked: u32,
    pub minimized: u32,
    pub has_tla: u32,
    pub has_smt: u32,
    pub monitor_rechecked: u32,
    pub reserved0: u32,
    pub trace_id: u64,
    pub trace_event_count: u64,
    pub first_violating_event_id: u64,
    pub trace_merkle_root: [u8; 32],
    pub spec_hash: [u8; 32],
    pub binding_hash: [u8; 32],
    pub first_violating_rule_id: [c_char; 128],
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, Eq, PartialEq)]
pub struct rf_trace_ctx_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub trace_id_hi: u64,
    pub trace_id_lo: u64,
    pub origin_node_id: u64,
    pub origin_event_id: u64,
    pub hlc_ns: u64,
    pub hlc_logical: u16,
    pub reserved0: u16,
    pub flags: u32,
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct rf_shm_config_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub slot_count: u32,
    pub slot_payload_bytes: u32,
    pub node_id: u64,
    pub flags: u32,
    pub reserved0: u32,
    pub service_name: [c_char; 64],
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct rf_shm_stats_t {
    pub struct_size: u32,
    pub abi_version: u32,
    pub published: u64,
    pub consumed: u64,
    pub dropped_full: u64,
    pub dropped_oversize: u64,
    pub torn_skipped: u64,
    pub producer_alive: u32,
    pub producer_state: u32,
}

#[cfg(target_pointer_width = "64")]
const _: () = {
    assert!(size_of::<rf_allocator_t>() == 32);
    assert!(size_of::<rf_seams_t>() == 56);
    assert!(size_of::<rf_context_options_t>() == 48);
    assert!(size_of::<rf_recorder_config_t>() == 72);
    assert!(size_of::<rf_recorder_stats_t>() == 88);
    assert!(size_of::<rf_event_desc_t>() == 96);
    assert!(size_of::<rf_decoded_event_t>() == 80);
    assert!(size_of::<rf_monitor_options_t>() == 16);
    assert!(size_of::<rf_monitor_report_t>() == 232);
    assert!(size_of::<rf_bundle_create_options_t>() == 88);
    assert!(size_of::<rf_bundle_verify_options_t>() == 96);
    assert!(size_of::<rf_bundle_summary_t>() == 296);
    assert!(size_of::<rf_trace_ctx_t>() == 56);
    assert!(size_of::<rf_shm_config_t>() == 96);
    assert!(size_of::<rf_shm_stats_t>() == 56);
};

extern "C" {
    pub fn rf_abi_version() -> u32;
    pub fn rf_version_string() -> *const c_char;
    pub fn rf_status_string(status: rf_status_t) -> *const c_char;
    pub fn rf_last_error_message(
        ctx: *const rf_context_t,
        out_buf: *mut c_char,
        buf_cap: usize,
        out_len: *mut usize,
    ) -> rf_status_t;

    pub fn rf_context_create(opts: *const rf_context_options_t, out_ctx: *mut *mut rf_context_t) -> rf_status_t;
    pub fn rf_context_destroy(ctx: *mut rf_context_t);
    pub fn rf_context_set_active(ctx: *mut rf_context_t, active: i32) -> rf_status_t;
    pub fn rf_context_is_active(ctx: *const rf_context_t) -> i32;
    pub fn rf_global_set_active(active: i32);
    pub fn rf_global_is_active() -> i32;

    pub fn rf_context_set_seams(ctx: *mut rf_context_t, seams: *const rf_seams_t) -> rf_status_t;
    pub fn rf_context_get_seams(ctx: *const rf_context_t, out_seams: *mut rf_seams_t) -> rf_status_t;
    pub fn rf_seam_now_ns(ctx: *const rf_context_t) -> u64;
    pub fn rf_seam_next_u64(ctx: *const rf_context_t) -> u64;
    pub fn rf_seam_yield(ctx: *const rf_context_t, site_id: u32);
    pub fn rf_seam_io(
        ctx: *const rf_context_t,
        op_name: *const c_char,
        handle_id: u64,
        data: *const u8,
        len: usize,
        result_code: i32,
    );
    pub fn rf_seam_get_env(
        ctx: *const rf_context_t,
        key: *const c_char,
        out_buf: *mut c_char,
        buf_cap: usize,
        out_len: *mut usize,
    ) -> rf_status_t;

    pub fn rf_recorder_open_file(
        ctx: *mut rf_context_t,
        path_utf8: *const c_char,
        config: *const rf_recorder_config_t,
        out_rec: *mut *mut rf_recorder_t,
    ) -> rf_status_t;
    pub fn rf_recorder_close(rec: *mut rf_recorder_t) -> rf_status_t;
    pub fn rf_recorder_actor_id(rec: *mut rf_recorder_t) -> u64;
    pub fn rf_recorder_record_event(
        rec: *mut rf_recorder_t,
        desc: *const rf_event_desc_t,
        out_event_id: *mut u64,
    ) -> rf_status_t;
    pub fn rf_recorder_record_op(
        rec: *mut rf_recorder_t,
        op_utf8: *const c_char,
        input_bytes: *const u8,
        input_len: usize,
        output_bytes: *const u8,
        output_len: usize,
        out_event_id: *mut u64,
    ) -> rf_status_t;
    pub fn rf_recorder_record_checkpoint(
        rec: *mut rf_recorder_t,
        op_utf8: *const c_char,
        state_json: *const u8,
        state_json_len: usize,
        causal_deps: *const u64,
        dep_count: usize,
        out_event_id: *mut u64,
    ) -> rf_status_t;
    pub fn rf_recorder_flush(rec: *mut rf_recorder_t, sync_storage: i32) -> rf_status_t;
    pub fn rf_recorder_get_stats(
        rec: *const rf_recorder_t,
        out_stats: *mut rf_recorder_stats_t,
    ) -> rf_status_t;

    pub fn rf_monitor_create_from_json(
        ctx: *mut rf_context_t,
        spec_json: *const c_char,
        spec_json_len: usize,
        opts: *const rf_monitor_options_t,
        out_mon: *mut *mut rf_monitor_t,
    ) -> rf_status_t;
    pub fn rf_monitor_destroy(mon: *mut rf_monitor_t);
    pub fn rf_monitor_feed_event(
        mon: *mut rf_monitor_t,
        event_id: u64,
        actor_id: u64,
        seq_in_actor: u64,
        desc: *const rf_event_desc_t,
    ) -> rf_status_t;
    pub fn rf_monitor_finalize(mon: *mut rf_monitor_t, out_report: *mut rf_monitor_report_t) -> rf_status_t;
    pub fn rf_monitor_check_trace_file(
        ctx: *mut rf_context_t,
        trace_path: *const c_char,
        spec_path: *const c_char,
        opts: *const rf_monitor_options_t,
        out_report: *mut rf_monitor_report_t,
    ) -> rf_status_t;

    pub fn rf_replay_open_file(
        ctx: *mut rf_context_t,
        trace_path: *const c_char,
        out_replay: *mut *mut rf_replay_t,
    ) -> rf_status_t;
    pub fn rf_replay_close(replay: *mut rf_replay_t);
    pub fn rf_replay_event_count(replay: *const rf_replay_t, out_count: *mut u64) -> rf_status_t;
    pub fn rf_replay_reset(replay: *mut rf_replay_t) -> rf_status_t;
    pub fn rf_replay_seek(replay: *mut rf_replay_t, index: u64) -> rf_status_t;
    pub fn rf_replay_next_event(
        replay: *mut rf_replay_t,
        out_event: *mut rf_decoded_event_t,
        op_buf: *mut c_char,
        op_cap: usize,
        state_buf: *mut u8,
        state_cap: usize,
    ) -> rf_status_t;

    pub fn rf_bundle_create_file(
        ctx: *mut rf_context_t,
        opts: *const rf_bundle_create_options_t,
        out_summary: *mut rf_bundle_summary_t,
    ) -> rf_status_t;
    pub fn rf_bundle_verify_file(
        ctx: *mut rf_context_t,
        opts: *const rf_bundle_verify_options_t,
        out_summary: *mut rf_bundle_summary_t,
    ) -> rf_status_t;

    pub fn rf_trace_ctx_init(
        out_ctx: *mut rf_trace_ctx_t,
        trace_id_hi: u64,
        trace_id_lo: u64,
        origin_node_id: u64,
        origin_event_id: u64,
        hlc_ns: u64,
        hlc_logical: u16,
        flags: u32,
    ) -> rf_status_t;
    pub fn rf_trace_ctx_encode_wire32(
        ctx: *const rf_trace_ctx_t,
        out_buf: *mut u8,
    ) -> rf_status_t;
    pub fn rf_trace_ctx_decode_wire32(
        in_buf: *const u8,
        out_ctx: *mut rf_trace_ctx_t,
    ) -> rf_status_t;
    pub fn rf_trace_ctx_format_w3c(
        ctx: *const rf_trace_ctx_t,
        tp_buf: *mut c_char,
        tp_cap: usize,
        tp_len: *mut usize,
        ts_buf: *mut c_char,
        ts_cap: usize,
        ts_len: *mut usize,
    ) -> rf_status_t;
    pub fn rf_trace_ctx_parse_w3c(
        traceparent: *const c_char,
        tp_len: usize,
        tracestate: *const c_char,
        ts_len: usize,
        out_ctx: *mut rf_trace_ctx_t,
    ) -> rf_status_t;

    pub fn rf_recorder_record_send(
        rec: *mut rf_recorder_t,
        op_utf8: *const c_char,
        node_id: u64,
        parent_ctx: *const rf_trace_ctx_t,
        payload: *const u8,
        payload_len: usize,
        out_msg_ctx: *mut rf_trace_ctx_t,
        out_event_id: *mut u64,
    ) -> rf_status_t;
    pub fn rf_recorder_record_recv(
        rec: *mut rf_recorder_t,
        op_utf8: *const c_char,
        rx_ctx: *const rf_trace_ctx_t,
        payload: *const u8,
        payload_len: usize,
        out_event_id: *mut u64,
    ) -> rf_status_t;

    pub fn rf_shm_create(
        ctx: *mut rf_context_t,
        name_utf8: *const c_char,
        cfg: *const rf_shm_config_t,
        out_ring: *mut *mut rf_shm_ring_t,
    ) -> rf_status_t;
    pub fn rf_shm_open(
        ctx: *mut rf_context_t,
        name_utf8: *const c_char,
        out_ring: *mut *mut rf_shm_ring_t,
    ) -> rf_status_t;
    pub fn rf_shm_close(ring: *mut rf_shm_ring_t);
    pub fn rf_shm_publish(
        ring: *mut rf_shm_ring_t,
        desc: *const rf_event_desc_t,
        trace_ctx: *const rf_trace_ctx_t,
        out_event_id: *mut u64,
    ) -> rf_status_t;
    pub fn rf_shm_mark_producer_exit(ring: *mut rf_shm_ring_t) -> rf_status_t;
    pub fn rf_shm_get_stats(
        ring: *const rf_shm_ring_t,
        out_stats: *mut rf_shm_stats_t,
    ) -> rf_status_t;
}
