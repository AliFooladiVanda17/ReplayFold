//! Safe idiomatic Rust binding over `replayfold_c` (C99 ABI v1.1).
//!
//! All child handles (`Recorder`, `ShmRing`, `Monitor`, `Replay`) retain an `Arc<ContextInner>`
//! so `rf_context_destroy` can never execute before every child handle is dropped.

use core::ffi::c_char;
use core::fmt;
use core::mem::{size_of, zeroed};
use core::ptr::{self, NonNull};
use std::ffi::{CStr, CString};
use std::sync::Arc;

pub use replayfold_sys as sys;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Error {
    pub status: sys::rf_status_t,
    pub message: String,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "ReplayFold error ({}): {}", self.status, self.message)
    }
}

impl std::error::Error for Error {}

pub type Result<T> = core::result::Result<T, Error>;

fn status_message(status: sys::rf_status_t, ctx: Option<*const sys::rf_context_t>) -> String {
    let name = unsafe {
        let p = sys::rf_status_string(status);
        if p.is_null() {
            "unknown"
        } else {
            CStr::from_ptr(p).to_str().unwrap_or("unknown")
        }
    };
    if let Some(c) = ctx {
        let mut buf = [0 as c_char; 512];
        let mut needed: usize = 0;
        let rc = unsafe { sys::rf_last_error_message(c, buf.as_mut_ptr(), buf.len(), &mut needed) };
        if rc == sys::RF_OK {
            if let Ok(detail) = unsafe { CStr::from_ptr(buf.as_ptr()) }.to_str() {
                if !detail.is_empty() {
                    return format!("{name}: {detail}");
                }
            }
        }
    }
    name.to_owned()
}

fn check(status: sys::rf_status_t, ctx: Option<*const sys::rf_context_t>) -> Result<()> {
    if status == sys::RF_OK {
        Ok(())
    } else {
        Err(Error {
            status,
            message: status_message(status, ctx),
        })
    }
}

fn c_bytes_to_string(bytes: &[c_char]) -> String {
    let slice = unsafe { core::slice::from_raw_parts(bytes.as_ptr() as *const u8, bytes.len()) };
    let end = slice.iter().position(|&b| b == 0).unwrap_or(slice.len());
    String::from_utf8_lossy(&slice[..end]).into_owned()
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct TraceContext {
    pub trace_id_hi: u64,
    pub trace_id_lo: u64,
    pub origin_node_id: u64,
    pub origin_event_id: u64,
    pub hlc_ns: u64,
    pub hlc_logical: u16,
    pub flags: u32,
}

impl Default for TraceContext {
    fn default() -> Self {
        Self {
            trace_id_hi: 0,
            trace_id_lo: 0,
            origin_node_id: 0,
            origin_event_id: 0,
            hlc_ns: 0,
            hlc_logical: 0,
            flags: sys::RF_TRACE_CTX_FLAG_SAMPLED | sys::RF_TRACE_CTX_FLAG_HAS_HLC,
        }
    }
}

impl TraceContext {
    fn to_raw(self) -> sys::rf_trace_ctx_t {
        sys::rf_trace_ctx_t {
            struct_size: size_of::<sys::rf_trace_ctx_t>() as u32,
            abi_version: sys::RF_ABI_VERSION,
            trace_id_hi: self.trace_id_hi,
            trace_id_lo: self.trace_id_lo,
            origin_node_id: self.origin_node_id,
            origin_event_id: self.origin_event_id,
            hlc_ns: self.hlc_ns,
            hlc_logical: self.hlc_logical,
            reserved0: 0,
            flags: self.flags,
        }
    }

    fn from_raw(r: sys::rf_trace_ctx_t) -> Self {
        Self {
            trace_id_hi: r.trace_id_hi,
            trace_id_lo: r.trace_id_lo,
            origin_node_id: r.origin_node_id,
            origin_event_id: r.origin_event_id,
            hlc_ns: r.hlc_ns,
            hlc_logical: r.hlc_logical,
            flags: r.flags,
        }
    }
}

pub fn abi_version() -> u32 {
    unsafe { sys::rf_abi_version() }
}

pub fn encode_binary_header(ctx: TraceContext) -> Result<[u8; sys::RF_WIRE_HEADER_BYTES]> {
    let raw = ctx.to_raw();
    let mut out = [0u8; sys::RF_WIRE_HEADER_BYTES];
    check(unsafe { sys::rf_trace_ctx_encode_wire32(&raw, out.as_mut_ptr()) }, None)?;
    Ok(out)
}

pub fn decode_binary_header(header: &[u8; sys::RF_WIRE_HEADER_BYTES]) -> Result<TraceContext> {
    let mut out = sys::rf_trace_ctx_t::default();
    check(unsafe { sys::rf_trace_ctx_decode_wire32(header.as_ptr(), &mut out) }, None)?;
    Ok(TraceContext::from_raw(out))
}

pub fn format_w3c_headers(ctx: TraceContext) -> Result<(String, String)> {
    let raw = ctx.to_raw();
    let mut tp = [0 as c_char; 64];
    let mut ts = [0 as c_char; 64];
    let mut tp_len: usize = 0;
    let mut ts_len: usize = 0;
    check(
        unsafe {
            sys::rf_trace_ctx_format_w3c(
                &raw,
                tp.as_mut_ptr(),
                tp.len(),
                &mut tp_len,
                ts.as_mut_ptr(),
                ts.len(),
                &mut ts_len,
            )
        },
        None,
    )?;
    Ok((c_bytes_to_string(&tp[..tp_len]), c_bytes_to_string(&ts[..ts_len])))
}

pub fn parse_w3c_headers(traceparent: &str, tracestate: &str) -> Result<TraceContext> {
    let mut out = sys::rf_trace_ctx_t::default();
    let ts_ptr = if tracestate.is_empty() {
        ptr::null()
    } else {
        tracestate.as_ptr() as *const c_char
    };
    check(
        unsafe {
            sys::rf_trace_ctx_parse_w3c(
                traceparent.as_ptr() as *const c_char,
                traceparent.len(),
                ts_ptr,
                tracestate.len(),
                &mut out,
            )
        },
        None,
    )?;
    Ok(TraceContext::from_raw(out))
}

struct ContextInner {
    ptr: NonNull<sys::rf_context_t>,
}

// rf_context_t operations are documented thread-safe in replayfold_c.h.
unsafe impl Send for ContextInner {}
unsafe impl Sync for ContextInner {}

impl Drop for ContextInner {
    fn drop(&mut self) {
        unsafe { sys::rf_context_destroy(self.ptr.as_ptr()) };
    }
}

#[derive(Clone)]
pub struct Context {
    inner: Arc<ContextInner>,
}

impl Context {
    pub fn new(start_active: bool) -> Result<Self> {
        let mut opts: sys::rf_context_options_t = unsafe { zeroed() };
        opts.struct_size = size_of::<sys::rf_context_options_t>() as u32;
        opts.abi_version = sys::RF_ABI_VERSION;
        opts.start_active = if start_active { 1 } else { 0 };
        let mut ptr: *mut sys::rf_context_t = ptr::null_mut();
        check(unsafe { sys::rf_context_create(&opts, &mut ptr) }, None)?;
        let nn = NonNull::new(ptr).ok_or_else(|| Error {
            status: sys::RF_ERR_INTERNAL,
            message: "null context pointer".to_owned(),
        })?;
        Ok(Self {
            inner: Arc::new(ContextInner { ptr: nn }),
        })
    }

    pub fn set_active(&self, active: bool) -> Result<()> {
        let rc = unsafe { sys::rf_context_set_active(self.inner.ptr.as_ptr(), if active { 1 } else { 0 }) };
        check(rc, Some(self.inner.ptr.as_ptr()))
    }

    pub fn is_active(&self) -> bool {
        unsafe { sys::rf_context_is_active(self.inner.ptr.as_ptr()) != 0 }
    }

    pub fn open_recorder(&self, path: &str, trace_id: u64, force_overwrite: bool) -> Result<Recorder> {
        let c_path = CString::new(path).map_err(|_| Error {
            status: sys::RF_ERR_INVALID_ARG,
            message: "path contains NUL byte".to_owned(),
        })?;
        let mut cfg = sys::rf_recorder_config_t::default();
        cfg.struct_size = size_of::<sys::rf_recorder_config_t>() as u32;
        cfg.abi_version = sys::RF_ABI_VERSION;
        cfg.trace_id = trace_id;
        cfg.write_index = 1;
        cfg.force_overwrite = if force_overwrite { 1 } else { 0 };
        let mut rec_ptr: *mut sys::rf_recorder_t = ptr::null_mut();
        check(
            unsafe { sys::rf_recorder_open_file(self.inner.ptr.as_ptr(), c_path.as_ptr(), &cfg, &mut rec_ptr) },
            Some(self.inner.ptr.as_ptr()),
        )?;
        Ok(Recorder {
            ctx: Arc::clone(&self.inner),
            ptr: NonNull::new(rec_ptr).expect("non-null recorder"),
        })
    }

    pub fn create_shm_ring(
        &self,
        name: &str,
        node_id: u64,
        service_name: &str,
        slot_count: u32,
        slot_payload_bytes: u32,
        mpsc: bool,
    ) -> Result<ShmRing> {
        let c_name = CString::new(name).map_err(|_| Error {
            status: sys::RF_ERR_INVALID_ARG,
            message: "name contains NUL byte".to_owned(),
        })?;
        let sn = service_name.as_bytes();
        if sn.len() >= 64 {
            return Err(Error {
                status: sys::RF_ERR_INVALID_ARG,
                message: "service_name must be < 64 bytes".to_owned(),
            });
        }
        let mut cfg: sys::rf_shm_config_t = unsafe { zeroed() };
        cfg.struct_size = size_of::<sys::rf_shm_config_t>() as u32;
        cfg.abi_version = sys::RF_ABI_VERSION;
        cfg.slot_count = slot_count;
        cfg.slot_payload_bytes = slot_payload_bytes;
        cfg.node_id = node_id;
        cfg.flags = if mpsc { sys::RF_SHM_FLAG_MPSC } else { 0 };
        for (dst, &src) in cfg.service_name.iter_mut().zip(sn.iter()) {
            *dst = src as c_char;
        }
        let mut ptr: *mut sys::rf_shm_ring_t = ptr::null_mut();
        check(
            unsafe { sys::rf_shm_create(self.inner.ptr.as_ptr(), c_name.as_ptr(), &cfg, &mut ptr) },
            Some(self.inner.ptr.as_ptr()),
        )?;
        Ok(ShmRing {
            ctx: Arc::clone(&self.inner),
            ptr: NonNull::new(ptr).expect("non-null shm ring"),
        })
    }

    pub fn open_monitor(&self, spec_json: &str, enforce_causal_order: bool) -> Result<Monitor> {
        let opts = sys::rf_monitor_options_t {
            struct_size: size_of::<sys::rf_monitor_options_t>() as u32,
            abi_version: sys::RF_ABI_VERSION,
            enforce_causal_order: if enforce_causal_order { 1 } else { 0 },
            reserved0: 0,
        };
        let mut ptr: *mut sys::rf_monitor_t = ptr::null_mut();
        check(
            unsafe {
                sys::rf_monitor_create_from_json(
                    self.inner.ptr.as_ptr(),
                    spec_json.as_ptr() as *const c_char,
                    spec_json.len(),
                    &opts,
                    &mut ptr,
                )
            },
            Some(self.inner.ptr.as_ptr()),
        )?;
        Ok(Monitor {
            ctx: Arc::clone(&self.inner),
            ptr: NonNull::new(ptr).expect("non-null monitor"),
        })
    }

    pub fn open_replay(&self, trace_path: &str) -> Result<Replay> {
        let c_path = CString::new(trace_path).map_err(|_| Error {
            status: sys::RF_ERR_INVALID_ARG,
            message: "path contains NUL byte".to_owned(),
        })?;
        let mut ptr: *mut sys::rf_replay_t = ptr::null_mut();
        check(
            unsafe { sys::rf_replay_open_file(self.inner.ptr.as_ptr(), c_path.as_ptr(), &mut ptr) },
            Some(self.inner.ptr.as_ptr()),
        )?;
        Ok(Replay {
            ctx: Arc::clone(&self.inner),
            ptr: NonNull::new(ptr).expect("non-null replay"),
        })
    }

    pub fn verify_bundle(&self, bundle_path: &str, require_causal_order: bool) -> Result<sys::rf_bundle_summary_t> {
        let c_path = CString::new(bundle_path).map_err(|_| Error {
            status: sys::RF_ERR_INVALID_ARG,
            message: "path contains NUL byte".to_owned(),
        })?;
        let mut opts: sys::rf_bundle_verify_options_t = unsafe { zeroed() };
        opts.struct_size = size_of::<sys::rf_bundle_verify_options_t>() as u32;
        opts.abi_version = sys::RF_ABI_VERSION;
        opts.bundle_path = c_path.as_ptr();
        opts.recheck_monitor = 1;
        opts.require_causal_order_checked = if require_causal_order { 1 } else { 0 };
        let mut summary: sys::rf_bundle_summary_t = unsafe { zeroed() };
        summary.struct_size = size_of::<sys::rf_bundle_summary_t>() as u32;
        summary.abi_version = sys::RF_ABI_VERSION;
        check(
            unsafe { sys::rf_bundle_verify_file(self.inner.ptr.as_ptr(), &opts, &mut summary) },
            Some(self.inner.ptr.as_ptr()),
        )?;
        Ok(summary)
    }
}

pub struct Recorder {
    ctx: Arc<ContextInner>,
    ptr: NonNull<sys::rf_recorder_t>,
}

unsafe impl Send for Recorder {}
unsafe impl Sync for Recorder {}

impl Recorder {
    pub fn record(&self, op: &str, input: &[u8], output: &[u8]) -> Result<u64> {
        let c_op = CString::new(op).map_err(|_| Error {
            status: sys::RF_ERR_INVALID_ARG,
            message: "op contains NUL byte".to_owned(),
        })?;
        let mut ev_id: u64 = 0;
        check(
            unsafe {
                sys::rf_recorder_record_op(
                    self.ptr.as_ptr(),
                    c_op.as_ptr(),
                    if input.is_empty() { ptr::null() } else { input.as_ptr() },
                    input.len(),
                    if output.is_empty() { ptr::null() } else { output.as_ptr() },
                    output.len(),
                    &mut ev_id,
                )
            },
            Some(self.ctx.ptr.as_ptr()),
        )?;
        Ok(ev_id)
    }

    pub fn checkpoint(&self, op: &str, state_json: &[u8], deps: &[u64]) -> Result<u64> {
        let c_op = CString::new(op).map_err(|_| Error {
            status: sys::RF_ERR_INVALID_ARG,
            message: "op contains NUL byte".to_owned(),
        })?;
        let mut ev_id: u64 = 0;
        check(
            unsafe {
                sys::rf_recorder_record_checkpoint(
                    self.ptr.as_ptr(),
                    c_op.as_ptr(),
                    if state_json.is_empty() { ptr::null() } else { state_json.as_ptr() },
                    state_json.len(),
                    if deps.is_empty() { ptr::null() } else { deps.as_ptr() },
                    deps.len(),
                    &mut ev_id,
                )
            },
            Some(self.ctx.ptr.as_ptr()),
        )?;
        Ok(ev_id)
    }

    pub fn send(&self, op: &str, node_id: u64, payload: &[u8], parent: Option<TraceContext>) -> Result<(u64, TraceContext)> {
        let c_op = CString::new(op).map_err(|_| Error {
            status: sys::RF_ERR_INVALID_ARG,
            message: "op contains NUL byte".to_owned(),
        })?;
        let parent_raw = parent.map(TraceContext::to_raw);
        let mut out_ctx = sys::rf_trace_ctx_t::default();
        let mut ev_id: u64 = 0;
        check(
            unsafe {
                sys::rf_recorder_record_send(
                    self.ptr.as_ptr(),
                    c_op.as_ptr(),
                    node_id,
                    parent_raw.as_ref().map_or(ptr::null(), |p| p),
                    if payload.is_empty() { ptr::null() } else { payload.as_ptr() },
                    payload.len(),
                    &mut out_ctx,
                    &mut ev_id,
                )
            },
            Some(self.ctx.ptr.as_ptr()),
        )?;
        Ok((ev_id, TraceContext::from_raw(out_ctx)))
    }

    pub fn recv(&self, op: &str, rx_ctx: TraceContext, payload: &[u8]) -> Result<u64> {
        let c_op = CString::new(op).map_err(|_| Error {
            status: sys::RF_ERR_INVALID_ARG,
            message: "op contains NUL byte".to_owned(),
        })?;
        let raw = rx_ctx.to_raw();
        let mut ev_id: u64 = 0;
        check(
            unsafe {
                sys::rf_recorder_record_recv(
                    self.ptr.as_ptr(),
                    c_op.as_ptr(),
                    &raw,
                    if payload.is_empty() { ptr::null() } else { payload.as_ptr() },
                    payload.len(),
                    &mut ev_id,
                )
            },
            Some(self.ctx.ptr.as_ptr()),
        )?;
        Ok(ev_id)
    }

    pub fn span<'a>(&'a self, op: &str) -> Result<SpanGuard<'a>> {
        let enter_op = format!("{op}.enter");
        let exit_op = format!("{op}.exit");
        let enter_id = self.record(&enter_op, &[], &[])?;
        Ok(SpanGuard {
            rec: self,
            exit_op,
            enter_id,
        })
    }

    pub fn flush(&self, sync_storage: bool) -> Result<()> {
        check(
            unsafe { sys::rf_recorder_flush(self.ptr.as_ptr(), if sync_storage { 1 } else { 0 }) },
            Some(self.ctx.ptr.as_ptr()),
        )
    }
}

impl Drop for Recorder {
    fn drop(&mut self) {
        let _ = unsafe { sys::rf_recorder_close(self.ptr.as_ptr()) };
    }
}

pub struct SpanGuard<'a> {
    rec: &'a Recorder,
    exit_op: String,
    enter_id: u64,
}

impl<'a> SpanGuard<'a> {
    pub fn enter_event_id(&self) -> u64 {
        self.enter_id
    }
}

impl<'a> Drop for SpanGuard<'a> {
    fn drop(&mut self) {
        let deps = [self.enter_id];
        let desc = sys::rf_event_desc_t {
            struct_size: size_of::<sys::rf_event_desc_t>() as u32,
            abi_version: sys::RF_ABI_VERSION,
            kind: sys::RF_EVENT_OP,
            has_state_snapshot: 0,
            op_descriptor: self.exit_op.as_ptr() as *const c_char,
            op_descriptor_len: self.exit_op.len(),
            causal_deps: if self.enter_id != 0 { deps.as_ptr() } else { ptr::null() },
            causal_dep_count: if self.enter_id != 0 { 1 } else { 0 },
            input_bytes: ptr::null(),
            input_len: 0,
            output_bytes: ptr::null(),
            output_len: 0,
            state_snapshot_bytes: ptr::null(),
            state_snapshot_len: 0,
        };
        let _ = unsafe { sys::rf_recorder_record_event(self.rec.ptr.as_ptr(), &desc, ptr::null_mut()) };
    }
}

pub struct ShmRing {
    ctx: Arc<ContextInner>,
    ptr: NonNull<sys::rf_shm_ring_t>,
}

// Single-producer handle by default: Send is safe, Sync intentionally omitted.
unsafe impl Send for ShmRing {}

impl ShmRing {
    pub fn publish(&self, kind: u32, op: &str, payload: &[u8], ctx: Option<TraceContext>) -> Result<u64> {
        let raw_ctx = ctx.map(TraceContext::to_raw);
        let desc = sys::rf_event_desc_t {
            struct_size: size_of::<sys::rf_event_desc_t>() as u32,
            abi_version: sys::RF_ABI_VERSION,
            kind,
            has_state_snapshot: 0,
            op_descriptor: op.as_ptr() as *const c_char,
            op_descriptor_len: op.len(),
            causal_deps: ptr::null(),
            causal_dep_count: 0,
            input_bytes: if payload.is_empty() { ptr::null() } else { payload.as_ptr() },
            input_len: payload.len(),
            output_bytes: ptr::null(),
            output_len: 0,
            state_snapshot_bytes: ptr::null(),
            state_snapshot_len: 0,
        };
        let mut ev_id: u64 = 0;
        check(
            unsafe {
                sys::rf_shm_publish(
                    self.ptr.as_ptr(),
                    &desc,
                    raw_ctx.as_ref().map_or(ptr::null(), |c| c),
                    &mut ev_id,
                )
            },
            Some(self.ctx.ptr.as_ptr()),
        )?;
        Ok(ev_id)
    }

    pub fn mark_producer_exit(&self) -> Result<()> {
        check(unsafe { sys::rf_shm_mark_producer_exit(self.ptr.as_ptr()) }, Some(self.ctx.ptr.as_ptr()))
    }
}

impl Drop for ShmRing {
    fn drop(&mut self) {
        unsafe { sys::rf_shm_close(self.ptr.as_ptr()) };
    }
}

pub struct Monitor {
    ctx: Arc<ContextInner>,
    ptr: NonNull<sys::rf_monitor_t>,
}

// Single-threaded monitor handle: Send is safe, Sync intentionally omitted.
unsafe impl Send for Monitor {}

impl Monitor {
    pub fn finalize(&self) -> Result<sys::rf_monitor_report_t> {
        let mut rep: sys::rf_monitor_report_t = unsafe { zeroed() };
        rep.struct_size = size_of::<sys::rf_monitor_report_t>() as u32;
        rep.abi_version = sys::RF_ABI_VERSION;
        let rc = unsafe { sys::rf_monitor_finalize(self.ptr.as_ptr(), &mut rep) };
        if rc == sys::RF_OK || rc == sys::RF_ERR_VIOLATION || rc == sys::RF_ERR_INCONCLUSIVE_GAP {
            Ok(rep)
        } else {
            Err(Error {
                status: rc,
                message: status_message(rc, Some(self.ctx.ptr.as_ptr())),
            })
        }
    }
}

impl Drop for Monitor {
    fn drop(&mut self) {
        unsafe { sys::rf_monitor_destroy(self.ptr.as_ptr()) };
    }
}

pub struct Replay {
    ctx: Arc<ContextInner>,
    ptr: NonNull<sys::rf_replay_t>,
}

// Single-threaded replay handle: Send is safe, Sync intentionally omitted.
unsafe impl Send for Replay {}

impl Replay {
    pub fn event_count(&self) -> Result<u64> {
        let mut count: u64 = 0;
        check(
            unsafe { sys::rf_replay_event_count(self.ptr.as_ptr(), &mut count) },
            Some(self.ctx.ptr.as_ptr()),
        )?;
        Ok(count)
    }

    pub fn reset(&self) -> Result<()> {
        check(unsafe { sys::rf_replay_reset(self.ptr.as_ptr()) }, Some(self.ctx.ptr.as_ptr()))
    }
}

impl Drop for Replay {
    fn drop(&mut self) {
        unsafe { sys::rf_replay_close(self.ptr.as_ptr()) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wire32_and_w3c_round_trip() {
        let ctx = TraceContext {
            trace_id_hi: 0,
            trace_id_lo: 5001,
            origin_node_id: 1001,
            origin_event_id: 7,
            hlc_ns: 1_798_000_000_123_000,
            hlc_logical: 9,
            flags: 0x03,
        };
        let wire = encode_binary_header(ctx).expect("encode wire32");
        assert_eq!(decode_binary_header(&wire).expect("decode wire32"), ctx);
        let (tp, ts) = format_w3c_headers(ctx).expect("format w3c");
        assert_eq!(parse_w3c_headers(&tp, &ts).expect("parse w3c"), ctx);
        assert!(format_w3c_headers(TraceContext { trace_id_lo: 1, origin_event_id: 0, ..Default::default() }).is_err());
    }
}
