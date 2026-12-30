package replayfold

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

func TestWire32AndW3CRoundTrip(t *testing.T) {
	tx := TraceContext{
		TraceIDHi:     0,
		TraceIDLo:     5001,
		OriginNodeID:  1001,
		OriginEventID: 7,
		HLCNs:         1798000000123000,
		HLCLogical:    9,
		Flags:         0x03,
	}
	wire, err := EncodeBinaryHeader(tx)
	if err != nil {
		t.Fatalf("EncodeBinaryHeader failed: %v", err)
	}
	got, err := DecodeBinaryHeader(wire)
	if err != nil || got != tx {
		t.Fatalf("DecodeBinaryHeader mismatch: got=%+v err=%v", got, err)
	}

	tp, ts, err := FormatW3CHeaders(tx)
	if err != nil {
		t.Fatalf("FormatW3CHeaders failed: %v", err)
	}
	wgot, err := ParseW3CHeaders(tp, ts)
	if err != nil || wgot != tx {
		t.Fatalf("ParseW3CHeaders mismatch: got=%+v err=%v", wgot, err)
	}
	if _, _, err := FormatW3CHeaders(TraceContext{TraceIDLo: 1, OriginEventID: 0}); err == nil {
		t.Fatal("expected FormatW3CHeaders to reject origin_event_id == 0")
	}

	gctx := WithTraceContext(context.Background(), tx)
	if out, ok := TraceContextFromContext(gctx); !ok || out != tx {
		t.Fatalf("context propagation failed: ok=%v out=%+v", ok, out)
	}
}

func TestRecordSendRecvSpan(t *testing.T) {
	ctx, err := NewContext(true)
	if err != nil {
		t.Fatalf("NewContext failed: %v", err)
	}
	defer ctx.Close()

	tracePath := filepath.Join(t.TempDir(), "go_sdk.rftb")
	rec, err := ctx.OpenRecorder(tracePath, 42, true)
	if err != nil {
		t.Fatalf("OpenRecorder failed: %v", err)
	}
	idEmpty, err := rec.Record("op.empty", nil, []byte{})
	if err != nil {
		t.Fatalf("Record(empty) failed: %v", err)
	}
	idData, err := rec.Record("op.data", []byte("in"), []byte("out"))
	if err != nil {
		t.Fatalf("Record(data) failed: %v", err)
	}
	span, err := rec.StartSpan("order")
	if err != nil {
		t.Fatalf("StartSpan failed: %v", err)
	}
	sendID, msgCtx, err := rec.Send("order.send.empty", 4, nil, nil)
	if err != nil {
		t.Fatalf("Send(empty) failed: %v", err)
	}
	_, msgCtx2, err := rec.Send("order.send", 4, []byte("{}"), &msgCtx)
	if err != nil {
		t.Fatalf("Send(data) failed: %v", err)
	}
	if _, err := rec.Recv("order.recv.empty", msgCtx, nil); err != nil {
		t.Fatalf("Recv(empty) failed: %v", err)
	}
	if _, err := rec.Recv("order.recv", msgCtx2, []byte("{}")); err != nil {
		t.Fatalf("Recv(data) failed: %v", err)
	}
	if _, err := rec.Checkpoint("cp.empty", nil, nil); err != nil {
		t.Fatalf("Checkpoint(empty) failed: %v", err)
	}
	if _, err := rec.Checkpoint("cp.deps", []byte(`{"ok":true}`), []uint64{idEmpty, idData, sendID}); err != nil {
		t.Fatalf("Checkpoint(deps) failed: %v", err)
	}
	span.End()
	span.End() // Idempotent via sync.Once.
	if err := rec.Close(); err != nil {
		t.Fatalf("Close failed: %v", err)
	}

	rep, err := ctx.OpenReplay(tracePath)
	if err != nil {
		t.Fatalf("OpenReplay failed: %v", err)
	}
	defer rep.Close()
	count, err := rep.EventCount()
	if err != nil {
		t.Fatalf("EventCount failed: %v", err)
	}
	if count < 10 {
		t.Fatalf("expected at least 10 recorded events, got %d", count)
	}
}

func TestShmRingPublish(t *testing.T) {
	ctx, err := NewContext(true)
	if err != nil {
		t.Fatalf("NewContext failed: %v", err)
	}
	defer ctx.Close()

	ringName := fmt.Sprintf("go_sdk_test_%d", os.Getpid())
	ring, err := ctx.CreateShmRing(ringName, 1, "go_test", 16, 128, false)
	if err != nil {
		t.Fatalf("CreateShmRing failed: %v", err)
	}
	defer ring.Close()

	if _, err := ring.Publish(EventOp, "shm.empty", nil, nil); err != nil {
		t.Fatalf("Publish(empty) failed: %v", err)
	}
	tx := TraceContext{
		TraceIDLo:     77,
		OriginNodeID:  1,
		OriginEventID: 1,
		Flags:         FlagSampled,
	}
	if _, err := ring.Publish(EventSend, "shm.payload", []byte(`{"k":"v"}`), &tx); err != nil {
		t.Fatalf("Publish(payload) failed: %v", err)
	}
	if err := ring.MarkProducerExit(); err != nil {
		t.Fatalf("MarkProducerExit failed: %v", err)
	}
}
