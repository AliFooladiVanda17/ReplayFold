using System.Runtime.InteropServices;

namespace ReplayFold.Sdk;

internal static unsafe class NativeMethods
{
    internal const string LibraryName = "replayfold_c";
    internal const uint AbiVersionMajor = 1u;
    internal const uint AbiVersionMinor = 1u;
    internal const uint AbiVersion = (AbiVersionMajor << 16) | AbiVersionMinor;
    internal const int WireHeaderBytes = 32;

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfAllocator
    {
        public uint StructSize;
        public uint AbiVersion;
        public IntPtr UserData;
        public IntPtr AllocFn;
        public IntPtr FreeFn;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfSeams
    {
        public uint StructSize;
        public uint AbiVersion;
        public IntPtr UserData;
        public IntPtr ClockNowNs;
        public IntPtr EntropyNextU64;
        public IntPtr ScheduleYield;
        public IntPtr IoHook;
        public IntPtr EnvGet;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfContextOptions
    {
        public uint StructSize;
        public uint AbiVersion;
        public uint StartActive;
        public uint Reserved0;
        public RfAllocator Allocator;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfRecorderConfig
    {
        public uint StructSize;
        public uint AbiVersion;
        public uint RingCapacity;
        public uint HighWatermarkPercent;
        public uint BackpressurePolicy;
        public uint OversizePolicy;
        public uint FlushIntervalMs;
        public uint WriteIndex;
        public uint ForceOverwrite;
        public uint Reserved0;
        public ulong TraceId;
        public ulong Seed;
        public uint FeatureFlags;
        public uint MaxChunkEvents;
        public ulong MaxChunkBytes;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfRecorderStats
    {
        public uint StructSize;
        public uint AbiVersion;
        public ulong Produced;
        public ulong DeliveredEvents;
        public ulong DeliveredGapEvents;
        public ulong DroppedEvents;
        public ulong DroppedRingFull;
        public ulong DroppedOversize;
        public ulong ConsumerIoErrors;
        public ulong ChunksWritten;
        public ulong RegisteredThreads;
        public ulong ActiveThreads;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfEventDesc
    {
        public uint StructSize;
        public uint AbiVersion;
        public uint Kind;
        public uint HasStateSnapshot;
        public byte* OpDescriptor;
        public nuint OpDescriptorLen;
        public ulong* CausalDeps;
        public nuint CausalDepCount;
        public byte* InputBytes;
        public nuint InputLen;
        public byte* OutputBytes;
        public nuint OutputLen;
        public byte* StateSnapshotBytes;
        public nuint StateSnapshotLen;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfDecodedEvent
    {
        public uint StructSize;
        public uint AbiVersion;
        public ulong EventId;
        public ulong ActorId;
        public ulong SeqInActor;
        public uint Kind;
        public uint EventFlags;
        public nuint OpLen;
        public nuint DepCount;
        public nuint InputLen;
        public nuint OutputLen;
        public nuint StateSnapshotLen;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfMonitorOptions
    {
        public uint StructSize;
        public uint AbiVersion;
        public uint EnforceCausalOrder;
        public uint Reserved0;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfMonitorReport
    {
        public uint StructSize;
        public uint AbiVersion;
        public uint Status;
        public uint SawGap;
        public uint SawTruncation;
        public uint CausalOrderValid;
        public ulong TotalEvents;
        public ulong GapEvents;
        public ulong DroppedEvents;
        public ulong TruncatedEvents;
        public ulong FirstViolatingEventId;
        public ulong FirstViolatingStep;
        public fixed byte SpecHash[32];
        public fixed byte FirstViolatingRuleId[128];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfBundleCreateOptions
    {
        public uint StructSize;
        public uint AbiVersion;
        public IntPtr TracePath;
        public IntPtr SpecPath;
        public IntPtr OutBundlePath;
        public uint IncludeTla;
        public uint IncludeSmt;
        public uint Minimized;
        public uint EnforceCausalOrder;
        public uint ForceOverwrite;
        public uint HasOriginalRoot;
        public fixed byte OriginalMerkleRoot[32];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfBundleVerifyOptions
    {
        public uint StructSize;
        public uint AbiVersion;
        public IntPtr BundlePath;
        public uint RecheckMonitor;
        public uint RequireCausalOrderChecked;
        public uint HasExpectedSpecHash;
        public uint HasExpectedTraceRoot;
        public fixed byte ExpectedSpecHash[32];
        public fixed byte ExpectedTraceRoot[32];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfBundleSummary
    {
        public uint StructSize;
        public uint AbiVersion;
        public uint TraceFormat;
        public uint Verdict;
        public uint SawGap;
        public uint SawTruncation;
        public uint CausalOrderChecked;
        public uint Minimized;
        public uint HasTla;
        public uint HasSmt;
        public uint MonitorRechecked;
        public uint Reserved0;
        public ulong TraceId;
        public ulong TraceEventCount;
        public ulong FirstViolatingEventId;
        public fixed byte TraceMerkleRoot[32];
        public fixed byte SpecHash[32];
        public fixed byte BindingHash[32];
        public fixed byte FirstViolatingRuleId[128];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfTraceCtx
    {
        public uint StructSize;
        public uint AbiVersion;
        public ulong TraceIdHi;
        public ulong TraceIdLo;
        public ulong OriginNodeId;
        public ulong OriginEventId;
        public ulong HlcNs;
        public ushort HlcLogical;
        public ushort Reserved0;
        public uint Flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfShmConfig
    {
        public uint StructSize;
        public uint AbiVersion;
        public uint SlotCount;
        public uint SlotPayloadBytes;
        public ulong NodeId;
        public uint Flags;
        public uint Reserved0;
        public fixed byte ServiceName[64];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RfShmStats
    {
        public uint StructSize;
        public uint AbiVersion;
        public ulong Published;
        public ulong Consumed;
        public ulong DroppedFull;
        public ulong DroppedOversize;
        public ulong TornSkipped;
        public uint ProducerAlive;
        public uint ProducerState;
    }

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern uint rf_abi_version();

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern IntPtr rf_version_string();

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern IntPtr rf_status_string(int status);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_last_error_message(IntPtr ctx, byte* outBuf, nuint bufCap, nuint* outLen);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_context_create(RfContextOptions* opts, out IntPtr outCtx);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void rf_context_destroy(IntPtr ctx);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_context_set_active(IntPtr ctx, int active);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_context_is_active(IntPtr ctx);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void rf_global_set_active(int active);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_global_is_active();

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_context_set_seams(IntPtr ctx, RfSeams* seams);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_context_get_seams(IntPtr ctx, RfSeams* outSeams);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern ulong rf_seam_now_ns(IntPtr ctx);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern ulong rf_seam_next_u64(IntPtr ctx);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void rf_seam_yield(IntPtr ctx, uint siteId);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void rf_seam_io(IntPtr ctx, byte* opName, ulong handleId, byte* data, nuint len, int resultCode);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_seam_get_env(IntPtr ctx, byte* key, byte* outBuf, nuint bufCap, nuint* outLen);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_open_file(IntPtr ctx, byte* pathUtf8, RfRecorderConfig* config, out IntPtr outRec);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_close(IntPtr rec);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern ulong rf_recorder_actor_id(IntPtr rec);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_record_event(IntPtr rec, RfEventDesc* desc, ulong* outEventId);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_record_op(IntPtr rec, byte* opUtf8, byte* inputBytes, nuint inputLen, byte* outputBytes, nuint outputLen, ulong* outEventId);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_record_checkpoint(IntPtr rec, byte* opUtf8, byte* stateJson, nuint stateJsonLen, ulong* causalDeps, nuint depCount, ulong* outEventId);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_flush(IntPtr rec, int syncStorage);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_get_stats(IntPtr rec, RfRecorderStats* outStats);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_monitor_create_from_json(IntPtr ctx, byte* specJson, nuint specJsonLen, RfMonitorOptions* opts, out IntPtr outMon);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void rf_monitor_destroy(IntPtr mon);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_monitor_feed_event(IntPtr mon, ulong eventId, ulong actorId, ulong seqInActor, RfEventDesc* desc);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_monitor_finalize(IntPtr mon, RfMonitorReport* outReport);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_monitor_check_trace_file(IntPtr ctx, byte* tracePath, byte* specPath, RfMonitorOptions* opts, RfMonitorReport* outReport);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_replay_open_file(IntPtr ctx, byte* tracePath, out IntPtr outReplay);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void rf_replay_close(IntPtr replay);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_replay_event_count(IntPtr replay, ulong* outCount);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_replay_reset(IntPtr replay);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_replay_seek(IntPtr replay, ulong index);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_replay_next_event(IntPtr replay, RfDecodedEvent* outEvent, byte* opBuf, nuint opCap, byte* stateBuf, nuint stateCap);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_bundle_create_file(IntPtr ctx, RfBundleCreateOptions* opts, RfBundleSummary* outSummary);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_bundle_verify_file(IntPtr ctx, RfBundleVerifyOptions* opts, RfBundleSummary* outSummary);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_trace_ctx_init(RfTraceCtx* outCtx, ulong traceIdHi, ulong traceIdLo, ulong originNodeId, ulong originEventId, ulong hlcNs, ushort hlcLogical, uint flags);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_trace_ctx_encode_wire32(RfTraceCtx* ctx, byte* outBuf);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_trace_ctx_decode_wire32(byte* inBuf, RfTraceCtx* outCtx);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_trace_ctx_format_w3c(RfTraceCtx* ctx, byte* tpBuf, nuint tpCap, nuint* tpLen, byte* tsBuf, nuint tsCap, nuint* tsLen);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_trace_ctx_parse_w3c(byte* traceparent, nuint tpLen, byte* tracestate, nuint tsLen, RfTraceCtx* outCtx);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_record_send(IntPtr rec, byte* opUtf8, ulong nodeId, RfTraceCtx* parentCtx, byte* payload, nuint payloadLen, RfTraceCtx* outMsgCtx, ulong* outEventId);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_recorder_record_recv(IntPtr rec, byte* opUtf8, RfTraceCtx* rxCtx, byte* payload, nuint payloadLen, ulong* outEventId);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_shm_create(IntPtr ctx, byte* nameUtf8, RfShmConfig* cfg, out IntPtr outRing);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_shm_open(IntPtr ctx, byte* nameUtf8, out IntPtr outRing);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void rf_shm_close(IntPtr ring);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_shm_publish(IntPtr ring, RfEventDesc* desc, RfTraceCtx* traceCtx, ulong* outEventId);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_shm_mark_producer_exit(IntPtr ring);

    [DllImport(LibraryName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int rf_shm_get_stats(IntPtr ring, RfShmStats* outStats);
}
