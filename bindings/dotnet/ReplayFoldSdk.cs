using System.Runtime.InteropServices;
using System.Text;

namespace ReplayFold.Sdk;

public sealed class ReplayFoldException : Exception
{
    public int Status { get; }
    public ReplayFoldException(int status, string message) : base($"ReplayFold error ({status}): {message}")
    {
        Status = status;
    }
}

public readonly record struct TraceContext(
    ulong TraceIdHi,
    ulong TraceIdLo,
    ulong OriginNodeId,
    ulong OriginEventId,
    ulong HlcNs = 0,
    ushort HlcLogical = 0,
    uint Flags = 0x03u)
{
    internal NativeMethods.RfTraceCtx ToNative() => new()
    {
        StructSize = (uint)Marshal.SizeOf<NativeMethods.RfTraceCtx>(),
        AbiVersion = NativeMethods.AbiVersion,
        TraceIdHi = TraceIdHi,
        TraceIdLo = TraceIdLo,
        OriginNodeId = OriginNodeId,
        OriginEventId = OriginEventId,
        HlcNs = HlcNs,
        HlcLogical = HlcLogical,
        Reserved0 = 0,
        Flags = Flags,
    };

    internal static TraceContext FromNative(NativeMethods.RfTraceCtx c) =>
        new(c.TraceIdHi, c.TraceIdLo, c.OriginNodeId, c.OriginEventId, c.HlcNs, c.HlcLogical, c.Flags);
}

internal sealed class ContextSafeHandle : SafeHandle
{
    private readonly object _lock = new();
    private int _children;
    private bool _closeRequested;

    internal ContextSafeHandle(IntPtr ptr) : base(IntPtr.Zero, ownsHandle: true) => SetHandle(ptr);
    public override bool IsInvalid
    {
        get { lock (_lock) { return handle == IntPtr.Zero; } }
    }

    internal IntPtr AcquireChild()
    {
        lock (_lock)
        {
            if (_closeRequested || handle == IntPtr.Zero)
                throw new ObjectDisposedException(nameof(ReplayFoldContext));
            _children++;
            return handle;
        }
    }

    internal void ReleaseChild()
    {
        IntPtr toDestroy = IntPtr.Zero;
        lock (_lock)
        {
            if (_children > 0) _children--;
            if (_closeRequested && _children == 0 && handle != IntPtr.Zero)
            {
                toDestroy = handle;
                handle = IntPtr.Zero;
                SetHandleAsInvalid();
            }
        }
        if (toDestroy != IntPtr.Zero) NativeMethods.rf_context_destroy(toDestroy);
    }

    internal void RequestClose()
    {
        IntPtr toDestroy = IntPtr.Zero;
        lock (_lock)
        {
            _closeRequested = true;
            if (_children == 0 && handle != IntPtr.Zero)
            {
                toDestroy = handle;
                handle = IntPtr.Zero;
                SetHandleAsInvalid();
            }
        }
        if (toDestroy != IntPtr.Zero) NativeMethods.rf_context_destroy(toDestroy);
    }

    protected override bool ReleaseHandle()
    {
        RequestClose();
        return true;
    }
}

public static unsafe class WireCodec
{
    public static byte[] EncodeBinaryHeader(TraceContext ctx)
    {
        var raw = ctx.ToNative();
        var buf = new byte[NativeMethods.WireHeaderBytes];
        fixed (byte* p = buf)
        {
            ReplayFoldContext.ThrowIfErr(NativeMethods.rf_trace_ctx_encode_wire32(&raw, p), IntPtr.Zero);
        }
        return buf;
    }

    public static TraceContext DecodeBinaryHeader(ReadOnlySpan<byte> header)
    {
        if (header.Length != NativeMethods.WireHeaderBytes)
            throw new ReplayFoldException(6, "wire32 header must be exactly 32 bytes");
        NativeMethods.RfTraceCtx outCtx = default;
        fixed (byte* p = header)
        {
            ReplayFoldContext.ThrowIfErr(NativeMethods.rf_trace_ctx_decode_wire32(p, &outCtx), IntPtr.Zero);
        }
        return TraceContext.FromNative(outCtx);
    }

    public static (string Traceparent, string Tracestate) FormatW3cHeaders(TraceContext ctx)
    {
        var raw = ctx.ToNative();
        byte* tp = stackalloc byte[64];
        byte* ts = stackalloc byte[64];
        nuint tpLen = 0, tsLen = 0;
        ReplayFoldContext.ThrowIfErr(
            NativeMethods.rf_trace_ctx_format_w3c(&raw, tp, 64, &tpLen, ts, 64, &tsLen), IntPtr.Zero);
        return (Encoding.ASCII.GetString(tp, (int)tpLen), Encoding.ASCII.GetString(ts, (int)tsLen));
    }

    public static TraceContext ParseW3cHeaders(string traceparent, string tracestate = "")
    {
        var tpBytes = Encoding.ASCII.GetBytes(traceparent);
        var tsBytes = Encoding.ASCII.GetBytes(tracestate);
        NativeMethods.RfTraceCtx outCtx = default;
        fixed (byte* pTp = tpBytes)
        fixed (byte* pTs = tsBytes)
        {
            ReplayFoldContext.ThrowIfErr(
                NativeMethods.rf_trace_ctx_parse_w3c(pTp, (nuint)tpBytes.Length, tsBytes.Length > 0 ? pTs : null, (nuint)tsBytes.Length, &outCtx),
                IntPtr.Zero);
        }
        return TraceContext.FromNative(outCtx);
    }
}

public sealed unsafe class ReplayFoldContext : IDisposable
{
    private readonly ContextSafeHandle _handle;

    public ReplayFoldContext(bool startActive = true)
    {
        var opts = new NativeMethods.RfContextOptions
        {
            StructSize = (uint)Marshal.SizeOf<NativeMethods.RfContextOptions>(),
            AbiVersion = NativeMethods.AbiVersion,
            StartActive = startActive ? 1u : 0u,
        };
        ThrowIfErr(NativeMethods.rf_context_create(&opts, out var ptr), IntPtr.Zero);
        _handle = new ContextSafeHandle(ptr);
    }

    internal ContextSafeHandle Handle => _handle;

    public bool Active
    {
        get
        {
            try
            {
                var ptr = _handle.AcquireChild();
                try { return NativeMethods.rf_context_is_active(ptr) != 0; }
                finally { _handle.ReleaseChild(); }
            }
            catch (ObjectDisposedException)
            {
                return false;
            }
        }
    }

    public void SetActive(bool active)
    {
        var ptr = _handle.AcquireChild();
        try { ThrowIfErr(NativeMethods.rf_context_set_active(ptr, active ? 1 : 0), ptr); }
        finally { _handle.ReleaseChild(); }
    }

    public Recorder OpenRecorder(string tracePath, ulong traceId = 1, bool forceOverwrite = false) =>
        new(this, tracePath, traceId, forceOverwrite);

    public ShmRing CreateShmRing(string name, ulong nodeId = 1, string serviceName = "", uint slotCount = 4096, uint slotPayloadBytes = 512, bool mpsc = false) =>
        new(this, name, nodeId, serviceName, slotCount, slotPayloadBytes, mpsc);

    public Monitor OpenMonitor(string specJson, bool enforceCausalOrder = true) =>
        new(this, specJson, enforceCausalOrder);

    public Replay OpenReplay(string tracePath) =>
        new(this, tracePath);

    public ulong VerifyBundle(string bundlePath, bool requireCausalOrderChecked = false)
    {
        var ctxPtr = _handle.AcquireChild();
        try
        {
            var pathBytes = ToNullTerminatedUtf8(bundlePath);
            var summary = new NativeMethods.RfBundleSummary
            {
                StructSize = (uint)Marshal.SizeOf<NativeMethods.RfBundleSummary>(),
                AbiVersion = NativeMethods.AbiVersion,
            };
            fixed (byte* pPath = pathBytes)
            {
                var opts = new NativeMethods.RfBundleVerifyOptions
                {
                    StructSize = (uint)Marshal.SizeOf<NativeMethods.RfBundleVerifyOptions>(),
                    AbiVersion = NativeMethods.AbiVersion,
                    BundlePath = (IntPtr)pPath,
                    RecheckMonitor = 1u,
                    RequireCausalOrderChecked = requireCausalOrderChecked ? 1u : 0u,
                };
                ThrowIfErr(NativeMethods.rf_bundle_verify_file(ctxPtr, &opts, &summary), ctxPtr);
            }
            return summary.TraceEventCount;
        }
        finally
        {
            _handle.ReleaseChild();
        }
    }

    internal static void ThrowIfErr(int rc, IntPtr ctx)
    {
        if (rc == 0) return;
        var name = Marshal.PtrToStringUTF8(NativeMethods.rf_status_string(rc)) ?? $"status_{rc}";
        if (ctx != IntPtr.Zero)
        {
            byte* buf = stackalloc byte[512];
            nuint needed = 0;
            if (NativeMethods.rf_last_error_message(ctx, buf, 512, &needed) == 0)
            {
                var detail = Marshal.PtrToStringUTF8((IntPtr)buf);
                if (!string.IsNullOrEmpty(detail)) name = $"{name}: {detail}";
            }
        }
        throw new ReplayFoldException(rc, name);
    }

    internal static byte[] ToNullTerminatedUtf8(string s)
    {
        var count = Encoding.UTF8.GetByteCount(s);
        var buf = new byte[count + 1];
        Encoding.UTF8.GetBytes(s, buf);
        return buf;
    }

    public void Dispose() => _handle.Dispose();
}

public sealed unsafe class Recorder : IDisposable
{
    private readonly ReplayFoldContext _ctx;
    private readonly IntPtr _ctxPtr;
    private readonly ReaderWriterLockSlim _rw = new();
    private IntPtr _recPtr;

    internal Recorder(ReplayFoldContext ctx, string tracePath, ulong traceId, bool forceOverwrite)
    {
        _ctx = ctx;
        _ctxPtr = ctx.Handle.AcquireChild();
        try
        {
            var pathBytes = ReplayFoldContext.ToNullTerminatedUtf8(tracePath);
            var cfg = new NativeMethods.RfRecorderConfig
            {
                StructSize = (uint)Marshal.SizeOf<NativeMethods.RfRecorderConfig>(),
                AbiVersion = NativeMethods.AbiVersion,
                TraceId = traceId,
                WriteIndex = 1,
                ForceOverwrite = forceOverwrite ? 1u : 0u,
            };
            fixed (byte* pPath = pathBytes)
            {
                ReplayFoldContext.ThrowIfErr(NativeMethods.rf_recorder_open_file(_ctxPtr, pPath, &cfg, out _recPtr), _ctxPtr);
            }
        }
        catch
        {
            _ctx.Handle.ReleaseChild();
            throw;
        }
    }

    public ulong Record(string op, ReadOnlySpan<byte> input = default, ReadOnlySpan<byte> output = default)
    {
        var opBytes = ReplayFoldContext.ToNullTerminatedUtf8(op);
        ulong evId = 0;
        _rw.EnterReadLock();
        try
        {
            if (_recPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(Recorder));
            fixed (byte* pOp = opBytes)
            fixed (byte* pIn = input)
            fixed (byte* pOut = output)
            {
                ReplayFoldContext.ThrowIfErr(
                    NativeMethods.rf_recorder_record_op(_recPtr, pOp, input.IsEmpty ? null : pIn, (nuint)input.Length, output.IsEmpty ? null : pOut, (nuint)output.Length, &evId),
                    _ctxPtr);
            }
            return evId;
        }
        finally
        {
            _rw.ExitReadLock();
        }
    }

    public (ulong EventId, TraceContext Context) Send(string op, ulong nodeId, ReadOnlySpan<byte> payload = default, TraceContext? parent = null)
    {
        var opBytes = ReplayFoldContext.ToNullTerminatedUtf8(op);
        NativeMethods.RfTraceCtx pRaw = parent?.ToNative() ?? default;
        NativeMethods.RfTraceCtx outRaw = default;
        ulong evId = 0;
        _rw.EnterReadLock();
        try
        {
            if (_recPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(Recorder));
            fixed (byte* pOp = opBytes)
            fixed (byte* pData = payload)
            {
                ReplayFoldContext.ThrowIfErr(
                    NativeMethods.rf_recorder_record_send(
                        _recPtr, pOp, nodeId, parent.HasValue ? &pRaw : null,
                        payload.IsEmpty ? null : pData, (nuint)payload.Length, &outRaw, &evId),
                    _ctxPtr);
            }
            return (evId, TraceContext.FromNative(outRaw));
        }
        finally
        {
            _rw.ExitReadLock();
        }
    }

    public ulong Recv(string op, TraceContext rxCtx, ReadOnlySpan<byte> payload = default)
    {
        var opBytes = ReplayFoldContext.ToNullTerminatedUtf8(op);
        var raw = rxCtx.ToNative();
        ulong evId = 0;
        _rw.EnterReadLock();
        try
        {
            if (_recPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(Recorder));
            fixed (byte* pOp = opBytes)
            fixed (byte* pData = payload)
            {
                ReplayFoldContext.ThrowIfErr(
                    NativeMethods.rf_recorder_record_recv(_recPtr, pOp, &raw, payload.IsEmpty ? null : pData, (nuint)payload.Length, &evId),
                    _ctxPtr);
            }
            return evId;
        }
        finally
        {
            _rw.ExitReadLock();
        }
    }

    public ulong RecordEvent(string op, uint kind, ReadOnlySpan<ulong> causalDeps = default, ReadOnlySpan<byte> input = default, ReadOnlySpan<byte> output = default, ReadOnlySpan<byte> stateSnapshot = default)
    {
        var opBytes = Encoding.UTF8.GetBytes(op);
        ulong evId = 0;
        _rw.EnterReadLock();
        try
        {
            if (_recPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(Recorder));
            fixed (byte* pOp = opBytes)
            fixed (ulong* pDeps = causalDeps)
            fixed (byte* pIn = input)
            fixed (byte* pOut = output)
            fixed (byte* pSnap = stateSnapshot)
            {
                var desc = new NativeMethods.RfEventDesc
                {
                    StructSize = (uint)Marshal.SizeOf<NativeMethods.RfEventDesc>(),
                    AbiVersion = NativeMethods.AbiVersion,
                    Kind = kind,
                    HasStateSnapshot = stateSnapshot.IsEmpty ? 0u : 1u,
                    OpDescriptor = opBytes.Length == 0 ? null : pOp,
                    OpDescriptorLen = (nuint)opBytes.Length,
                    CausalDeps = causalDeps.IsEmpty ? null : pDeps,
                    CausalDepCount = (nuint)causalDeps.Length,
                    InputBytes = input.IsEmpty ? null : pIn,
                    InputLen = (nuint)input.Length,
                    OutputBytes = output.IsEmpty ? null : pOut,
                    OutputLen = (nuint)output.Length,
                    StateSnapshotBytes = stateSnapshot.IsEmpty ? null : pSnap,
                    StateSnapshotLen = (nuint)stateSnapshot.Length,
                };
                ReplayFoldContext.ThrowIfErr(NativeMethods.rf_recorder_record_event(_recPtr, &desc, &evId), _ctxPtr);
            }
            return evId;
        }
        finally
        {
            _rw.ExitReadLock();
        }
    }

    public ulong Checkpoint(string op, ReadOnlySpan<byte> stateJson, ReadOnlySpan<ulong> causalDeps = default) =>
        RecordEvent(op, 6u, causalDeps, default, default, stateJson);

    public Span BeginSpan(string op) => new(this, op, Record(op + ".enter"));

    public void Dispose()
    {
        IntPtr ptr;
        _rw.EnterWriteLock();
        try
        {
            ptr = _recPtr;
            _recPtr = IntPtr.Zero;
        }
        finally
        {
            _rw.ExitWriteLock();
        }
        if (ptr != IntPtr.Zero)
        {
            try
            {
                ReplayFoldContext.ThrowIfErr(NativeMethods.rf_recorder_close(ptr), _ctxPtr);
            }
            finally
            {
                _ctx.Handle.ReleaseChild();
            }
        }
    }
}

public sealed class Span : IDisposable
{
    private readonly Recorder _rec;
    private readonly string _exitOp;
    private int _ended;
    public ulong EnterEventId { get; }

    internal Span(Recorder rec, string op, ulong enterEventId)
    {
        _rec = rec;
        _exitOp = op + ".exit";
        EnterEventId = enterEventId;
    }

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _ended, 1) == 0)
        {
            ReadOnlySpan<ulong> deps = EnterEventId != 0 ? new[] { EnterEventId } : ReadOnlySpan<ulong>.Empty;
            _rec.RecordEvent(_exitOp, 1u, deps);
        }
    }
}

public sealed unsafe class ShmRing : IDisposable
{
    private readonly ReplayFoldContext _ctx;
    private readonly IntPtr _ctxPtr;
    private readonly object _mu = new();
    private IntPtr _ringPtr;

    internal ShmRing(ReplayFoldContext ctx, string name, ulong nodeId, string serviceName, uint slotCount, uint slotPayloadBytes, bool mpsc)
    {
        _ctx = ctx;
        _ctxPtr = ctx.Handle.AcquireChild();
        try
        {
            var nameBytes = ReplayFoldContext.ToNullTerminatedUtf8(name);
            var svcBytes = Encoding.UTF8.GetBytes(serviceName);
            if (svcBytes.Length >= 64)
                throw new ArgumentException("serviceName must be < 64 UTF-8 bytes", nameof(serviceName));
            var cfg = new NativeMethods.RfShmConfig
            {
                StructSize = (uint)Marshal.SizeOf<NativeMethods.RfShmConfig>(),
                AbiVersion = NativeMethods.AbiVersion,
                SlotCount = slotCount,
                SlotPayloadBytes = slotPayloadBytes,
                NodeId = nodeId,
                Flags = mpsc ? 1u : 0u,
                Reserved0 = 0u,
            };
            for (int i = 0; i < svcBytes.Length; i++) cfg.ServiceName[i] = svcBytes[i];
            fixed (byte* pName = nameBytes)
            {
                ReplayFoldContext.ThrowIfErr(NativeMethods.rf_shm_create(_ctxPtr, pName, &cfg, out _ringPtr), _ctxPtr);
            }
        }
        catch
        {
            _ctx.Handle.ReleaseChild();
            throw;
        }
    }

    public ulong Publish(uint kind, string op, ReadOnlySpan<byte> payload = default, TraceContext? traceCtx = null)
    {
        var opBytes = Encoding.UTF8.GetBytes(op);
        NativeMethods.RfTraceCtx rawCtx = traceCtx?.ToNative() ?? default;
        ulong evId = 0;
        lock (_mu)
        {
            if (_ringPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(ShmRing));
            fixed (byte* pOp = opBytes)
            fixed (byte* pData = payload)
            {
                var desc = new NativeMethods.RfEventDesc
                {
                    StructSize = (uint)Marshal.SizeOf<NativeMethods.RfEventDesc>(),
                    AbiVersion = NativeMethods.AbiVersion,
                    Kind = kind,
                    OpDescriptor = opBytes.Length == 0 ? null : pOp,
                    OpDescriptorLen = (nuint)opBytes.Length,
                    InputBytes = payload.IsEmpty ? null : pData,
                    InputLen = (nuint)payload.Length,
                };
                ReplayFoldContext.ThrowIfErr(
                    NativeMethods.rf_shm_publish(_ringPtr, &desc, traceCtx.HasValue ? &rawCtx : null, &evId),
                    _ctxPtr);
            }
            return evId;
        }
    }

    public void MarkProducerExit()
    {
        lock (_mu)
        {
            if (_ringPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(ShmRing));
            ReplayFoldContext.ThrowIfErr(NativeMethods.rf_shm_mark_producer_exit(_ringPtr), _ctxPtr);
        }
    }

    public void Dispose()
    {
        IntPtr ptr;
        lock (_mu)
        {
            ptr = _ringPtr;
            _ringPtr = IntPtr.Zero;
        }
        if (ptr != IntPtr.Zero)
        {
            try { NativeMethods.rf_shm_close(ptr); }
            finally { _ctx.Handle.ReleaseChild(); }
        }
    }
}

public sealed unsafe class Monitor : IDisposable
{
    private readonly ReplayFoldContext _ctx;
    private readonly IntPtr _ctxPtr;
    private readonly object _mu = new();
    private IntPtr _monPtr;

    internal Monitor(ReplayFoldContext ctx, string specJson, bool enforceCausalOrder)
    {
        _ctx = ctx;
        _ctxPtr = ctx.Handle.AcquireChild();
        try
        {
            var jsonBytes = Encoding.UTF8.GetBytes(specJson);
            var opts = new NativeMethods.RfMonitorOptions
            {
                StructSize = (uint)Marshal.SizeOf<NativeMethods.RfMonitorOptions>(),
                AbiVersion = NativeMethods.AbiVersion,
                EnforceCausalOrder = enforceCausalOrder ? 1u : 0u,
            };
            fixed (byte* pJson = jsonBytes)
            {
                ReplayFoldContext.ThrowIfErr(
                    NativeMethods.rf_monitor_create_from_json(_ctxPtr, pJson, (nuint)jsonBytes.Length, &opts, out _monPtr),
                    _ctxPtr);
            }
        }
        catch
        {
            _ctx.Handle.ReleaseChild();
            throw;
        }
    }

    public uint FinalizeStatus()
    {
        lock (_mu)
        {
            if (_monPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(Monitor));
            var rep = new NativeMethods.RfMonitorReport
            {
                StructSize = (uint)Marshal.SizeOf<NativeMethods.RfMonitorReport>(),
                AbiVersion = NativeMethods.AbiVersion,
            };
            var rc = NativeMethods.rf_monitor_finalize(_monPtr, &rep);
            if (rc != 0 && rc != 7 && rc != 8) ReplayFoldContext.ThrowIfErr(rc, _ctxPtr);
            return rep.Status;
        }
    }

    public void Dispose()
    {
        IntPtr ptr;
        lock (_mu)
        {
            ptr = _monPtr;
            _monPtr = IntPtr.Zero;
        }
        if (ptr != IntPtr.Zero)
        {
            try { NativeMethods.rf_monitor_destroy(ptr); }
            finally { _ctx.Handle.ReleaseChild(); }
        }
    }
}

public sealed unsafe class Replay : IDisposable
{
    private readonly ReplayFoldContext _ctx;
    private readonly IntPtr _ctxPtr;
    private readonly object _mu = new();
    private IntPtr _replayPtr;

    internal Replay(ReplayFoldContext ctx, string tracePath)
    {
        _ctx = ctx;
        _ctxPtr = ctx.Handle.AcquireChild();
        try
        {
            var pathBytes = ReplayFoldContext.ToNullTerminatedUtf8(tracePath);
            fixed (byte* pPath = pathBytes)
            {
                ReplayFoldContext.ThrowIfErr(NativeMethods.rf_replay_open_file(_ctxPtr, pPath, out _replayPtr), _ctxPtr);
            }
        }
        catch
        {
            _ctx.Handle.ReleaseChild();
            throw;
        }
    }

    public ulong EventCount()
    {
        lock (_mu)
        {
            if (_replayPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(Replay));
            ulong count = 0;
            ReplayFoldContext.ThrowIfErr(NativeMethods.rf_replay_event_count(_replayPtr, &count), _ctxPtr);
            return count;
        }
    }

    public void Reset()
    {
        lock (_mu)
        {
            if (_replayPtr == IntPtr.Zero) throw new ObjectDisposedException(nameof(Replay));
            ReplayFoldContext.ThrowIfErr(NativeMethods.rf_replay_reset(_replayPtr), _ctxPtr);
        }
    }

    public void Dispose()
    {
        IntPtr ptr;
        lock (_mu)
        {
            ptr = _replayPtr;
            _replayPtr = IntPtr.Zero;
        }
        if (ptr != IntPtr.Zero)
        {
            try { NativeMethods.rf_replay_close(ptr); }
            finally { _ctx.Handle.ReleaseChild(); }
        }
    }
}
