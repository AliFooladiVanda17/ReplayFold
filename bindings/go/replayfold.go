// Package replayfold provides an idiomatic Go SDK over the ABI-stable C99
// replayfold_c v1.1 shared library via cgo.
package replayfold

/*
#cgo CFLAGS: -I${SRCDIR}/../../sdk/c/include
#cgo LDFLAGS: -lreplayfold_c
#include <stdlib.h>
#include "replayfold/replayfold_c.h"
*/
import "C"

import (
	"context"
	"errors"
	"fmt"
	"net/http"
	"sync"
	"unsafe"
)

// ABI & wire constants matching replayfold_c.h v1.1.
const (
	ABIVersionMajor  = uint32(C.RF_ABI_VERSION_MAJOR)
	ABIVersionMinor  = uint32(C.RF_ABI_VERSION_MINOR)
	ABIVersion       = uint32(C.RF_ABI_VERSION)
	WireHeaderBytes  = 32
	TraceparentLen   = 55
	EventOp          = uint32(C.RF_EVENT_OP)
	EventCheckpoint  = uint32(C.RF_EVENT_CHECKPOINT)
	EventSend        = uint32(C.RF_EVENT_SEND)
	EventRecv        = uint32(C.RF_EVENT_RECV)
	FlagSampled      = uint32(C.RF_TRACE_CTX_FLAG_SAMPLED)
	FlagHasHLC       = uint32(C.RF_TRACE_CTX_FLAG_HAS_HLC)
	FlagRetransmit   = uint32(C.RF_TRACE_CTX_FLAG_RETRANSMIT)
	ShmFlagMPSC      = uint32(C.RF_SHM_FLAG_MPSC)
	MonitorSatisfied = uint32(C.RF_MONITOR_SATISFIED)
	MonitorViolated  = uint32(C.RF_MONITOR_VIOLATED)
	MonitorGap       = uint32(C.RF_MONITOR_INCONCLUSIVE_GAP)
)

// Error represents a non-OK rf_status_t returned by replayfold_c.
type Error struct {
	Status  int32
	Message string
}

func (e *Error) Error() string {
	return fmt.Sprintf("replayfold error (%d): %s", e.Status, e.Message)
}

func statusErr(rc C.rf_status_t, ctx *C.rf_context_t) error {
	if rc == C.RF_OK {
		return nil
	}
	msg := C.GoString(C.rf_status_string(rc))
	if ctx != nil {
		var buf [512]C.char
		var needed C.size_t
		if C.rf_last_error_message(ctx, &buf[0], C.size_t(len(buf)), &needed) == C.RF_OK {
			detail := C.GoString(&buf[0])
			if detail != "" {
				msg = msg + ": " + detail
			}
		}
	}
	return &Error{Status: int32(rc), Message: msg}
}

// TraceContext holds distributed causal propagation fields (v1.1).
type TraceContext struct {
	TraceIDHi     uint64
	TraceIDLo     uint64
	OriginNodeID  uint64
	OriginEventID uint64
	HLCNs         uint64
	HLCLogical    uint16
	Flags         uint32
}

func (t TraceContext) toC() C.rf_trace_ctx_t {
	var c C.rf_trace_ctx_t
	c.struct_size = C.uint32_t(unsafe.Sizeof(c))
	c.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	c.trace_id_hi = C.uint64_t(t.TraceIDHi)
	c.trace_id_lo = C.uint64_t(t.TraceIDLo)
	c.origin_node_id = C.uint64_t(t.OriginNodeID)
	c.origin_event_id = C.uint64_t(t.OriginEventID)
	c.hlc_ns = C.uint64_t(t.HLCNs)
	c.hlc_logical = C.uint16_t(t.HLCLogical)
	c.reserved0 = 0
	c.flags = C.uint32_t(t.Flags)
	return c
}

func traceCtxFromC(c C.rf_trace_ctx_t) TraceContext {
	return TraceContext{
		TraceIDHi:     uint64(c.trace_id_hi),
		TraceIDLo:     uint64(c.trace_id_lo),
		OriginNodeID:  uint64(c.origin_node_id),
		OriginEventID: uint64(c.origin_event_id),
		HLCNs:         uint64(c.hlc_ns),
		HLCLogical:    uint16(c.hlc_logical),
		Flags:         uint32(c.flags),
	}
}

type traceCtxKey struct{}

// WithTraceContext attaches tc to a Go context.Context.
func WithTraceContext(ctx context.Context, tc TraceContext) context.Context {
	return context.WithValue(ctx, traceCtxKey{}, tc)
}

// TraceContextFromContext retrieves a TraceContext attached by WithTraceContext.
func TraceContextFromContext(ctx context.Context) (TraceContext, bool) {
	if ctx == nil {
		return TraceContext{}, false
	}
	tc, ok := ctx.Value(traceCtxKey{}).(TraceContext)
	return tc, ok
}

// EncodeBinaryHeader encodes tc into the compact 32-byte checksummed wire header.
func EncodeBinaryHeader(tc TraceContext) ([WireHeaderBytes]byte, error) {
	c := tc.toC()
	var out [WireHeaderBytes]byte
	rc := C.rf_trace_ctx_encode_wire32(&c, (*C.uint8_t)(unsafe.Pointer(&out[0])))
	if err := statusErr(rc, nil); err != nil {
		return out, err
	}
	return out, nil
}

// DecodeBinaryHeader decodes and verifies a 32-byte wire header.
func DecodeBinaryHeader(header [WireHeaderBytes]byte) (TraceContext, error) {
	var out C.rf_trace_ctx_t
	rc := C.rf_trace_ctx_decode_wire32((*C.uint8_t)(unsafe.Pointer(&header[0])), &out)
	if err := statusErr(rc, nil); err != nil {
		return TraceContext{}, err
	}
	return traceCtxFromC(out), nil
}

// FormatW3CHeaders formats W3C traceparent and tracestate headers.
func FormatW3CHeaders(tc TraceContext) (string, string, error) {
	c := tc.toC()
	var tp [64]C.char
	var ts [64]C.char
	var tpLen, tsLen C.size_t
	rc := C.rf_trace_ctx_format_w3c(&c, &tp[0], C.size_t(len(tp)), &tpLen, &ts[0], C.size_t(len(ts)), &tsLen)
	if err := statusErr(rc, nil); err != nil {
		return "", "", err
	}
	return C.GoStringN(&tp[0], C.int(tpLen)), C.GoStringN(&ts[0], C.int(tsLen)), nil
}

// ParseW3CHeaders strictly parses W3C traceparent and optional tracestate headers.
func ParseW3CHeaders(traceparent, tracestate string) (TraceContext, error) {
	ctp := C.CString(traceparent)
	defer C.free(unsafe.Pointer(ctp))
	var cts *C.char
	if tracestate != "" {
		cts = C.CString(tracestate)
		defer C.free(unsafe.Pointer(cts))
	}
	var out C.rf_trace_ctx_t
	rc := C.rf_trace_ctx_parse_w3c(ctp, C.size_t(len(traceparent)), cts, C.size_t(len(tracestate)), &out)
	if err := statusErr(rc, nil); err != nil {
		return TraceContext{}, err
	}
	return traceCtxFromC(out), nil
}

// Context manages a ReplayFold runtime context with refcounted child lifetime safety.
type Context struct {
	mu             sync.Mutex
	ptr            *C.rf_context_t
	openChildren   int
	closeRequested bool
}

// NewContext creates a ReplayFold context handle.
func NewContext(startActive bool) (*Context, error) {
	var opts C.rf_context_options_t
	opts.struct_size = C.uint32_t(unsafe.Sizeof(opts))
	opts.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	if startActive {
		opts.start_active = 1
	}
	var ptr *C.rf_context_t
	if err := statusErr(C.rf_context_create(&opts, &ptr), nil); err != nil {
		return nil, err
	}
	return &Context{ptr: ptr}, nil
}

func (c *Context) acquireChild() (*C.rf_context_t, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.ptr == nil || c.closeRequested {
		return nil, errors.New("replayfold: context is closed")
	}
	c.openChildren++
	return c.ptr, nil
}

func (c *Context) releaseChild() {
	c.mu.Lock()
	if c.openChildren > 0 {
		c.openChildren--
	}
	var toDestroy *C.rf_context_t
	if c.closeRequested && c.openChildren == 0 && c.ptr != nil {
		toDestroy = c.ptr
		c.ptr = nil
	}
	c.mu.Unlock()
	if toDestroy != nil {
		C.rf_context_destroy(toDestroy)
	}
}

// SetActive flips the per-context runtime hot-toggle.
func (c *Context) SetActive(active bool) error {
	ptr, err := c.acquireChild()
	if err != nil {
		return err
	}
	defer c.releaseChild()
	v := C.int32_t(0)
	if active {
		v = 1
	}
	return statusErr(C.rf_context_set_active(ptr, v), ptr)
}

// Close schedules destruction once all child handles have been closed.
func (c *Context) Close() {
	c.mu.Lock()
	c.closeRequested = true
	var toDestroy *C.rf_context_t
	if c.openChildren == 0 && c.ptr != nil {
		toDestroy = c.ptr
		c.ptr = nil
	}
	c.mu.Unlock()
	if toDestroy != nil {
		C.rf_context_destroy(toDestroy)
	}
}

// Recorder is a thread-safe RFTB v1 file recorder.
type Recorder struct {
	ctx    *Context
	ctxPtr *C.rf_context_t
	mu     sync.RWMutex
	ptr    *C.rf_recorder_t
}

// OpenRecorder opens a file-backed RFTB v1 recorder under c.
func (c *Context) OpenRecorder(tracePath string, traceID uint64, forceOverwrite bool) (*Recorder, error) {
	ctxPtr, err := c.acquireChild()
	if err != nil {
		return nil, err
	}
	cpath := C.CString(tracePath)
	defer C.free(unsafe.Pointer(cpath))
	var cfg C.rf_recorder_config_t
	cfg.struct_size = C.uint32_t(unsafe.Sizeof(cfg))
	cfg.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	cfg.trace_id = C.uint64_t(traceID)
	cfg.write_index = 1
	if forceOverwrite {
		cfg.force_overwrite = 1
	}
	var ptr *C.rf_recorder_t
	if err := statusErr(C.rf_recorder_open_file(ctxPtr, cpath, &cfg, &ptr), ctxPtr); err != nil {
		c.releaseChild()
		return nil, err
	}
	return &Recorder{ctx: c, ctxPtr: ctxPtr, ptr: ptr}, nil
}

// Close flushes, writes the EOF trailer, and frees the recorder after waiting
// for all in-flight calls to finish.
func (r *Recorder) Close() error {
	r.mu.Lock()
	ptr := r.ptr
	r.ptr = nil
	if ptr == nil {
		r.mu.Unlock()
		return nil
	}
	defer r.mu.Unlock()
	defer r.ctx.releaseChild()
	return statusErr(C.rf_recorder_close(ptr), r.ctxPtr)
}

// cBytes copies b into C heap memory so pointers stored in C structs passed to
// cgo never reference Go memory (satisfying cgocheck). Returns (nil, 0) for
// empty slices. Callers must pass any non-nil returned pointer to C.free.
func cBytes(b []byte) (*C.uint8_t, C.size_t) {
	if len(b) == 0 {
		return nil, 0
	}
	return (*C.uint8_t)(C.CBytes(b)), C.size_t(len(b))
}

// cUint64s copies vals into C heap memory so pointers stored in C structs
// passed to cgo never reference Go memory. Returns (nil, 0, nil) for empty
// slices. Callers must pass any non-nil returned pointer to C.free.
func cUint64s(vals []uint64) (*C.uint64_t, C.size_t, error) {
	if len(vals) == 0 {
		return nil, 0, nil
	}
	const elemSize = unsafe.Sizeof(C.uint64_t(0))
	if uintptr(len(vals)) > ^uintptr(0)/elemSize {
		return nil, 0, errors.New("replayfold: uint64 slice length overflows size_t")
	}
	raw := C.malloc(C.size_t(uintptr(len(vals)) * elemSize))
	if raw == nil {
		return nil, 0, errors.New("replayfold: out of memory allocating uint64 buffer")
	}
	dst := unsafe.Slice((*C.uint64_t)(raw), len(vals))
	for i, v := range vals {
		dst[i] = C.uint64_t(v)
	}
	return (*C.uint64_t)(raw), C.size_t(len(vals)), nil
}

// Record records a generic operation event.
func (r *Recorder) Record(op string, input, output []byte) (uint64, error) {
	r.mu.RLock()
	defer r.mu.RUnlock()
	if r.ptr == nil {
		return 0, errors.New("replayfold: recorder is closed")
	}
	cop := C.CString(op)
	defer C.free(unsafe.Pointer(cop))
	inP, inN := cBytes(input)
	if inP != nil {
		defer C.free(unsafe.Pointer(inP))
	}
	outP, outN := cBytes(output)
	if outP != nil {
		defer C.free(unsafe.Pointer(outP))
	}
	var evID C.uint64_t
	if err := statusErr(C.rf_recorder_record_op(r.ptr, cop, inP, inN, outP, outN, &evID), r.ctxPtr); err != nil {
		return 0, err
	}
	return uint64(evID), nil
}

// Send records an RF_EVENT_SEND event and returns the child TraceContext for propagation.
func (r *Recorder) Send(op string, nodeID uint64, payload []byte, parent *TraceContext) (uint64, TraceContext, error) {
	r.mu.RLock()
	defer r.mu.RUnlock()
	if r.ptr == nil {
		return 0, TraceContext{}, errors.New("replayfold: recorder is closed")
	}
	cop := C.CString(op)
	defer C.free(unsafe.Pointer(cop))
	var pParent *C.rf_trace_ctx_t
	var parentC C.rf_trace_ctx_t
	if parent != nil {
		parentC = parent.toC()
		pParent = &parentC
	}
	pIn, pN := cBytes(payload)
	if pIn != nil {
		defer C.free(unsafe.Pointer(pIn))
	}
	var outC C.rf_trace_ctx_t
	var evID C.uint64_t
	rc := C.rf_recorder_record_send(r.ptr, cop, C.uint64_t(nodeID), pParent, pIn, pN, &outC, &evID)
	if err := statusErr(rc, r.ctxPtr); err != nil {
		return 0, TraceContext{}, err
	}
	return uint64(evID), traceCtxFromC(outC), nil
}

// Recv records an RF_EVENT_RECV event causally linked to rxCtx.
func (r *Recorder) Recv(op string, rxCtx TraceContext, payload []byte) (uint64, error) {
	r.mu.RLock()
	defer r.mu.RUnlock()
	if r.ptr == nil {
		return 0, errors.New("replayfold: recorder is closed")
	}
	cop := C.CString(op)
	defer C.free(unsafe.Pointer(cop))
	cRx := rxCtx.toC()
	pIn, pN := cBytes(payload)
	if pIn != nil {
		defer C.free(unsafe.Pointer(pIn))
	}
	var evID C.uint64_t
	rc := C.rf_recorder_record_recv(r.ptr, cop, &cRx, pIn, pN, &evID)
	if err := statusErr(rc, r.ctxPtr); err != nil {
		return 0, err
	}
	return uint64(evID), nil
}

// Checkpoint records a state checkpoint event with JSON payload.
func (r *Recorder) Checkpoint(op string, stateJSON []byte, deps []uint64) (uint64, error) {
	r.mu.RLock()
	defer r.mu.RUnlock()
	if r.ptr == nil {
		return 0, errors.New("replayfold: recorder is closed")
	}
	cop := C.CString(op)
	defer C.free(unsafe.Pointer(cop))
	sP, sN := cBytes(stateJSON)
	if sP != nil {
		defer C.free(unsafe.Pointer(sP))
	}
	dP, dN, err := cUint64s(deps)
	if err != nil {
		return 0, err
	}
	if dP != nil {
		defer C.free(unsafe.Pointer(dP))
	}
	var evID C.uint64_t
	rc := C.rf_recorder_record_checkpoint(r.ptr, cop, sP, sN, dP, dN, &evID)
	if err := statusErr(rc, r.ctxPtr); err != nil {
		return 0, err
	}
	return uint64(evID), nil
}

// Span tracks a scoped enter/exit operation pair. Always call defer span.End().
type Span struct {
	rec     *Recorder
	exitOp  string
	enterID uint64
	once    sync.Once
}

// StartSpan emits `<op>.enter` and returns a Span whose End() emits `<op>.exit`.
func (r *Recorder) StartSpan(op string) (*Span, error) {
	id, err := r.Record(op+".enter", nil, nil)
	if err != nil {
		return nil, err
	}
	return &Span{rec: r, exitOp: op + ".exit", enterID: id}, nil
}

// End emits the matching exit event causally linked to the enter event.
func (s *Span) End() {
	s.once.Do(func() {
		s.rec.mu.RLock()
		defer s.rec.mu.RUnlock()
		if s.rec.ptr == nil {
			return
		}
		cop := C.CString(s.exitOp)
		defer C.free(unsafe.Pointer(cop))
		var desc C.rf_event_desc_t
		desc.struct_size = C.uint32_t(unsafe.Sizeof(desc))
		desc.abi_version = C.uint32_t(C.RF_ABI_VERSION)
		desc.kind = C.RF_EVENT_OP
		desc.op_descriptor = cop
		desc.op_descriptor_len = C.size_t(len(s.exitOp))
		if s.enterID != 0 {
			depPtr, depCount, err := cUint64s([]uint64{s.enterID})
			if err != nil {
				return
			}
			defer C.free(unsafe.Pointer(depPtr))
			desc.causal_deps = depPtr
			desc.causal_dep_count = depCount
		}
		_ = C.rf_recorder_record_event(s.rec.ptr, &desc, nil)
	})
}

// HTTPMiddleware extracts W3C trace headers, records an inbound RECV, and attaches
// the parsed TraceContext to r.Context() for downstream handlers.
func HTTPMiddleware(rec *Recorder, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, req *http.Request) {
		ctx := req.Context()
		if tp := req.Header.Get("traceparent"); tp != "" {
			if tc, err := ParseW3CHeaders(tp, req.Header.Get("tracestate")); err == nil {
				_, _ = rec.Recv("http.recv", tc, []byte("{}"))
				ctx = WithTraceContext(ctx, tc)
			}
		}
		span, _ := rec.StartSpan("http." + req.Method)
		if span != nil {
			defer span.End()
		}
		next.ServeHTTP(w, req.WithContext(ctx))
	})
}

// ShmRing is a zero-stall shared-memory sidecar ring producer handle.
type ShmRing struct {
	ctx    *Context
	ctxPtr *C.rf_context_t
	mu     sync.RWMutex
	ptr    *C.rf_shm_ring_t
}

// CreateShmRing creates a named local SHM ring under c.
func (c *Context) CreateShmRing(name string, nodeID uint64, serviceName string, slotCount, slotPayloadBytes uint32, mpsc bool) (*ShmRing, error) {
	if len(serviceName) >= 64 {
		return nil, errors.New("replayfold: serviceName must be < 64 bytes")
	}
	ctxPtr, err := c.acquireChild()
	if err != nil {
		return nil, err
	}
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	var cfg C.rf_shm_config_t
	cfg.struct_size = C.uint32_t(unsafe.Sizeof(cfg))
	cfg.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	cfg.slot_count = C.uint32_t(slotCount)
	cfg.slot_payload_bytes = C.uint32_t(slotPayloadBytes)
	cfg.node_id = C.uint64_t(nodeID)
	if mpsc {
		cfg.flags = C.uint32_t(C.RF_SHM_FLAG_MPSC)
	}
	for i := 0; i < len(serviceName); i++ {
		cfg.service_name[i] = C.char(serviceName[i])
	}
	var ptr *C.rf_shm_ring_t
	if err := statusErr(C.rf_shm_create(ctxPtr, cname, &cfg, &ptr), ctxPtr); err != nil {
		c.releaseChild()
		return nil, err
	}
	return &ShmRing{ctx: c, ctxPtr: ctxPtr, ptr: ptr}, nil
}

// Publish writes an event directly to shared RAM without disk I/O or mutexes.
func (s *ShmRing) Publish(kind uint32, op string, payload []byte, tc *TraceContext) (uint64, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.ptr == nil {
		return 0, errors.New("replayfold: shm ring is closed")
	}
	cop := C.CString(op)
	defer C.free(unsafe.Pointer(cop))
	inP, inN := cBytes(payload)
	if inP != nil {
		defer C.free(unsafe.Pointer(inP))
	}
	var desc C.rf_event_desc_t
	desc.struct_size = C.uint32_t(unsafe.Sizeof(desc))
	desc.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	desc.kind = C.uint32_t(kind)
	desc.op_descriptor = cop
	desc.op_descriptor_len = C.size_t(len(op))
	desc.input_bytes = inP
	desc.input_len = inN
	var pCtx *C.rf_trace_ctx_t
	var rawCtx C.rf_trace_ctx_t
	if tc != nil {
		rawCtx = tc.toC()
		pCtx = &rawCtx
	}
	var evID C.uint64_t
	if err := statusErr(C.rf_shm_publish(s.ptr, &desc, pCtx, &evID), s.ctxPtr); err != nil {
		return 0, err
	}
	return uint64(evID), nil
}

// MarkProducerExit signals clean producer shutdown to replayfold-agent.
func (s *ShmRing) MarkProducerExit() error {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.ptr == nil {
		return errors.New("replayfold: shm ring is closed")
	}
	return statusErr(C.rf_shm_mark_producer_exit(s.ptr), s.ctxPtr)
}

// Close unmaps and releases the SHM ring handle.
func (s *ShmRing) Close() {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ptr != nil {
		C.rf_shm_close(s.ptr)
		s.ptr = nil
		s.ctx.releaseChild()
	}
}

// Monitor is a single-threaded streaming invariant monitor handle.
type Monitor struct {
	ctx    *Context
	ctxPtr *C.rf_context_t
	mu     sync.Mutex
	ptr    *C.rf_monitor_t
}

// OpenMonitor compiles a MonitorSpec v1 JSON string into a streaming monitor.
func (c *Context) OpenMonitor(specJSON string, enforceCausalOrder bool) (*Monitor, error) {
	ctxPtr, err := c.acquireChild()
	if err != nil {
		return nil, err
	}
	cspec := C.CString(specJSON)
	defer C.free(unsafe.Pointer(cspec))
	var opts C.rf_monitor_options_t
	opts.struct_size = C.uint32_t(unsafe.Sizeof(opts))
	opts.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	if enforceCausalOrder {
		opts.enforce_causal_order = 1
	}
	var ptr *C.rf_monitor_t
	if err := statusErr(C.rf_monitor_create_from_json(ctxPtr, cspec, C.size_t(len(specJSON)), &opts, &ptr), ctxPtr); err != nil {
		c.releaseChild()
		return nil, err
	}
	return &Monitor{ctx: c, ctxPtr: ctxPtr, ptr: ptr}, nil
}

// Finalize evaluates end-of-trace invariants and returns the monitor status code.
func (m *Monitor) Finalize() (uint32, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.ptr == nil {
		return 0, errors.New("replayfold: monitor is closed")
	}
	var rep C.rf_monitor_report_t
	rep.struct_size = C.uint32_t(unsafe.Sizeof(rep))
	rep.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	rc := C.rf_monitor_finalize(m.ptr, &rep)
	if rc != C.RF_OK && rc != C.RF_ERR_VIOLATION && rc != C.RF_ERR_INCONCLUSIVE_GAP {
		return 0, statusErr(rc, m.ctxPtr)
	}
	return uint32(rep.status), nil
}

// Close destroys the monitor handle.
func (m *Monitor) Close() {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.ptr != nil {
		C.rf_monitor_destroy(m.ptr)
		m.ptr = nil
		m.ctx.releaseChild()
	}
}

// Replay is a single-threaded deterministic trace replay cursor.
type Replay struct {
	ctx    *Context
	ctxPtr *C.rf_context_t
	mu     sync.Mutex
	ptr    *C.rf_replay_t
}

// OpenReplay opens an RFTB/RFTF trace file for replay.
func (c *Context) OpenReplay(tracePath string) (*Replay, error) {
	ctxPtr, err := c.acquireChild()
	if err != nil {
		return nil, err
	}
	cpath := C.CString(tracePath)
	defer C.free(unsafe.Pointer(cpath))
	var ptr *C.rf_replay_t
	if err := statusErr(C.rf_replay_open_file(ctxPtr, cpath, &ptr), ctxPtr); err != nil {
		c.releaseChild()
		return nil, err
	}
	return &Replay{ctx: c, ctxPtr: ctxPtr, ptr: ptr}, nil
}

// EventCount returns the total event count in the replay trace.
func (r *Replay) EventCount() (uint64, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.ptr == nil {
		return 0, errors.New("replayfold: replay is closed")
	}
	var count C.uint64_t
	if err := statusErr(C.rf_replay_event_count(r.ptr, &count), r.ctxPtr); err != nil {
		return 0, err
	}
	return uint64(count), nil
}

// Close destroys the replay cursor.
func (r *Replay) Close() {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.ptr != nil {
		C.rf_replay_close(r.ptr)
		r.ptr = nil
		r.ctx.releaseChild()
	}
}

// VerifyBundle verifies a tamper-evident .rfbundle v1 proof file.
func (c *Context) VerifyBundle(bundlePath string, requireCausalOrder bool) (uint32, uint64, error) {
	ptr, err := c.acquireChild()
	if err != nil {
		return 0, 0, err
	}
	defer c.releaseChild()
	cpath := C.CString(bundlePath)
	defer C.free(unsafe.Pointer(cpath))
	var opts C.rf_bundle_verify_options_t
	opts.struct_size = C.uint32_t(unsafe.Sizeof(opts))
	opts.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	opts.bundle_path = cpath
	opts.recheck_monitor = 1
	if requireCausalOrder {
		opts.require_causal_order_checked = 1
	}
	var sum C.rf_bundle_summary_t
	sum.struct_size = C.uint32_t(unsafe.Sizeof(sum))
	sum.abi_version = C.uint32_t(C.RF_ABI_VERSION)
	if err := statusErr(C.rf_bundle_verify_file(ptr, &opts, &sum), ptr); err != nil {
		return 0, 0, err
	}
	return uint32(sum.verdict), uint64(sum.trace_event_count), nil
}
