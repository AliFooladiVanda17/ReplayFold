package replayfold

import (
	"context"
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
	span, err := rec.StartSpan("order")
	if err != nil {
		t.Fatalf("StartSpan failed: %v", err)
	}
	_, msgCtx, err := rec.Send("order.send", 4, []byte("{}"), nil)
	if err != nil {
		t.Fatalf("Send failed: %v", err)
	}
	if _, err := rec.Recv("order.recv", msgCtx, []byte("{}")); err != nil {
		t.Fatalf("Recv failed: %v", err)
	}
	span.End()
	if err := rec.Close(); err != nil {
		t.Fatalf("Close failed: %v", err)
	}
}
