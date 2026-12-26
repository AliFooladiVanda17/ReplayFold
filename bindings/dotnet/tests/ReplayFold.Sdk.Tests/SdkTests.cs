using ReplayFold.Sdk;

static void Assert(bool cond, string msg)
{
    if (!cond) throw new Exception("ASSERT FAILED: " + msg);
}

var tx = new TraceContext(0, 5001, 1001, 7, 1798000000123000, 9, 0x03u);
var wire = WireCodec.EncodeBinaryHeader(tx);
Assert(wire.Length == 32, "wire32 length");
Assert(WireCodec.DecodeBinaryHeader(wire) == tx, "wire32 round-trip");

var (tp, ts) = WireCodec.FormatW3cHeaders(tx);
Assert(tp.Length == 55, "traceparent length");
Assert(WireCodec.ParseW3cHeaders(tp, ts) == tx, "W3C round-trip");

bool threw = false;
try { WireCodec.FormatW3cHeaders(new TraceContext(0, 1, 1, 0)); }
catch (ReplayFoldException) { threw = true; }
Assert(threw, "FormatW3cHeaders must reject origin_event_id == 0");

var tmp = Path.Combine(Path.GetTempPath(), $"rf_dotnet_{Environment.ProcessId}.rftb");
using (var ctx = new ReplayFoldContext(startActive: true))
using (var rec = ctx.OpenRecorder(tmp, traceId: 1, forceOverwrite: true))
using (rec.BeginSpan("order"))
{
    var (_, msgCtx) = rec.Send("order.send", 5, "{}"u8);
    rec.Recv("order.recv", msgCtx, "{}"u8);
}
if (File.Exists(tmp)) File.Delete(tmp);
Console.WriteLine("ReplayFold.Sdk.Tests: OK");
