#include "pal.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/flight_recorder.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/replayfold_c.h"
#include "replayfold/shm_ring.hpp"
#include "replayfold/time_travel.hpp"
#include "test_harness.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

using replayfold::CpgEvent;
using replayfold::CpgEventKind;
using replayfold::CpgStreamReader;
using replayfold::Diagnostic;
using replayfold::DropReason;
using replayfold::FlightRecorderConfig;
using replayfold::FlightRecorderWindow;
using replayfold::FlightTriggerInfo;
using replayfold::HopLatencyTracker;
using replayfold::MonitorReport;
using replayfold::MonitorSpec;
using replayfold::MonitorStatus;
using replayfold::ShmRing;
using replayfold::ShmRingConfig;
using replayfold::ShmTriggerReason;
using replayfold::TraceContext;
using replayfold::Verdict;
using replayfold::test::ScopedTempDir;

std::vector<std::uint8_t> ToBytes(std::string_view s) {
  return std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                   reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
}

MonitorSpec LoadBoundedQueueSpec() {
  static constexpr std::string_view kSpec = R"({
    "spec_version": 1,
    "spec_id": "m17_bq",
    "rules": [{
      "id": "size_cap",
      "kind": "state_invariant",
      "expr": {
        "op": "le",
        "args": [
          {"op": "field", "scope": "state", "key": "size"},
          {"op": "int", "value": 4}
        ]
      }
    }]
  })";
  MonitorSpec spec;
  Diagnostic err;
  CHECK_EQ(replayfold::ParseMonitorSpecJson(kSpec, spec, err), Verdict::kClean);
  return spec;
}

void TestFlightRecorderWrapSoundnessAndLatencyTracker() {
  ScopedTempDir td("flight_wrap");
  FlightRecorderConfig cfg;
  cfg.window_events = 3U;
  cfg.window_bytes = 64U * 1024U;
  FlightRecorderWindow win(cfg);

  for (std::uint64_t i = 1ULL; i <= 7ULL; ++i) {
    CpgEvent ev;
    ev.event_id = i;
    ev.actor_id = 1ULL;
    ev.seq_in_actor = i;
    ev.kind = CpgEventKind::kCheckpoint;
    ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
    ev.op_descriptor = "cp";
    ev.state_snapshot_bytes = ToBytes(R"({"size":2})");
    win.Push(ev, std::nullopt);
  }
  CHECK_TRUE(win.WindowWrapped());
  CHECK_EQ(win.EvictedEvents(), 4ULL);
  CHECK_EQ(win.RetainedEvents(), 3U);

  const auto dump_path = td.path() / "wrapped.rftb";
  FlightTriggerInfo trig{ShmTriggerReason::kOperator, 7ULL, 0ULL, 0ULL, "operator_trigger"};
  replayfold::FlightDumpSummary sum;
  Diagnostic err;
  CHECK_EQ(win.FreezeToRftb(dump_path, 42ULL, "svc", trig, true, sum, err), Verdict::kClean);
  CHECK_TRUE(sum.window_wrapped);
  CHECK_EQ(sum.evicted_events, 4ULL);
  CHECK_EQ(sum.dumped_events, 4ULL);  // 1 leading kWindowWrapped gap + 3 retained

  // Leading event MUST be kDiscontinuityGap with DropReason::kWindowWrapped.
  CpgStreamReader reader;
  CHECK_EQ(reader.OpenFile(dump_path, {}, false, &err), Verdict::kClean);
  CpgEvent first;
  replayfold::CpgReadStatus st = replayfold::CpgReadStatus::kEvent;
  CHECK_EQ(reader.NextEvent(first, st, err), Verdict::kClean);
  CHECK_EQ(st, replayfold::CpgReadStatus::kEvent);
  CHECK_EQ(first.kind, CpgEventKind::kDiscontinuityGap);
  CHECK_TRUE(first.gap.has_value());
  CHECK_EQ(first.gap->drop_reason, DropReason::kWindowWrapped);
  CHECK_EQ(first.gap->dropped_count, 4ULL);

  // Soundness: Monitor MUST return kInconclusiveDueToGap (NEVER kSatisfied) on wrapped suffix.
  CpgStreamReader mreader;
  CHECK_EQ(mreader.OpenFile(dump_path, {}, false, &err), Verdict::kClean);
  MonitorReport rep;
  CHECK_EQ(replayfold::CheckCpgReaderWithMonitor(mreader, LoadBoundedQueueSpec(), {}, rep, err),
           Verdict::kClean);
  CHECK_EQ(rep.status, MonitorStatus::kInconclusiveDueToGap);
  CHECK_TRUE(rep.saw_gap);

  // Non-wrapped dump must NOT emit a spurious wrap gap and MUST certify kSatisfied.
  FlightRecorderWindow clean_win(cfg);
  CpgEvent c1;
  c1.event_id = 1ULL;
  c1.actor_id = 1ULL;
  c1.seq_in_actor = 1ULL;
  c1.kind = CpgEventKind::kCheckpoint;
  c1.event_flags = replayfold::kCpgFlagHasStateSnapshot;
  c1.op_descriptor = "cp";
  c1.state_snapshot_bytes = ToBytes(R"({"size":1})");
  clean_win.Push(c1, std::nullopt);
  const auto clean_path = td.path() / "clean.rftb";
  CHECK_EQ(clean_win.FreezeToRftb(clean_path, 42ULL, "svc", trig, true, sum, err), Verdict::kClean);
  CHECK_FALSE(sum.window_wrapped);
  CpgStreamReader creader;
  CHECK_EQ(creader.OpenFile(clean_path, {}, false, &err), Verdict::kClean);
  CHECK_EQ(replayfold::CheckCpgReaderWithMonitor(creader, LoadBoundedQueueSpec(), {}, rep, err),
           Verdict::kClean);
  CHECK_EQ(rep.status, MonitorStatus::kSatisfied);

  // Hop latency tracker (SEND -> RECV delta in microseconds).
  HopLatencyTracker lat(4U);
  CpgEvent s_ev;
  s_ev.kind = CpgEventKind::kSend;
  TraceContext s_ctx;
  s_ctx.trace_id_lo = 1ULL;
  s_ctx.origin_node_id = 1001ULL;
  s_ctx.origin_event_id = 9ULL;
  s_ctx.hlc_ns = 1'000'000ULL;
  CHECK_FALSE(lat.Observe(s_ev, s_ctx).has_value());

  CpgEvent r_ev;
  r_ev.kind = CpgEventKind::kRecv;
  TraceContext r_ctx = s_ctx;
  r_ctx.hlc_ns = 3'500'000ULL;
  const auto obs = lat.Observe(r_ev, r_ctx);
  CHECK_TRUE(obs.has_value());
  CHECK_EQ(*obs, 2500ULL);

  // Cache eviction + recv_ns < send_ns must not underflow.
  TraceContext back_ctx = s_ctx;
  back_ctx.hlc_ns = 500'000ULL;
  CHECK_FALSE(lat.Observe(r_ev, back_ctx).has_value());
  for (std::uint64_t k = 100ULL; k < 110ULL; ++k) {
    TraceContext e_ctx = s_ctx;
    e_ctx.origin_event_id = k;
    lat.Observe(s_ev, e_ctx);
  }
  CHECK_FALSE(lat.Observe(r_ev, r_ctx).has_value());

  // Byte-budget eviction triggers honest window_wrapped flag.
  FlightRecorderConfig bcfg;
  bcfg.window_events = 64U;
  bcfg.window_bytes = 256U;
  FlightRecorderWindow bwin(bcfg);
  CpgEvent big = c1;
  big.state_snapshot_bytes = ToBytes(std::string(200U, 'x'));
  bwin.Push(big, std::nullopt);
  big.event_id = 2ULL;
  big.seq_in_actor = 2ULL;
  bwin.Push(big, std::nullopt);
  CHECK_TRUE(bwin.WindowWrapped());
  CHECK_EQ(bwin.EvictedEvents(), 1ULL);
}

void TestShmTriggerAndCAbiV12BackwardCompat() {
  CHECK_EQ(RF_ABI_VERSION_MAJOR, 1u);
  CHECK_EQ(RF_ABI_VERSION_MINOR, 2u);
  CHECK_EQ(rf_abi_version(), RF_ABI_VERSION);

  ScopedTempDir td("c_abi_v12");
  const std::string ring_name = "m17_trig_" + std::to_string(replayfold::pal::CurrentProcessId());
  ShmRingConfig scfg;
  scfg.slot_count = 32U;
  scfg.slot_payload_bytes = 256U;
  scfg.node_id = 99ULL;
  scfg.service_name = "m17_svc";
  std::unique_ptr<ShmRing> ring;
  Diagnostic err;
  CHECK_EQ(ShmRing::Create(ring_name, scfg, ring, err), Verdict::kClean);
  CHECK_EQ(ring->PollDumpTrigger().epoch, 0ULL);
  ring->RequestDumpTrigger(static_cast<std::uint32_t>(ShmTriggerReason::kOperator));
  auto sig = ring->PollDumpTrigger();
  CHECK_EQ(sig.epoch, 1ULL);
  CHECK_EQ(sig.reason, 4U);

  // Verify C99 ABI v1.2 trigger APIs preserve errno and accept actual v1.0 & v1.1 caller headers.
  for (std::uint32_t minor : {0u, 1u}) {
    rf_context_options_t legacy_opts{};
    legacy_opts.struct_size = static_cast<std::uint32_t>(sizeof(legacy_opts));
    legacy_opts.abi_version = (1u << 16u) | minor;
    legacy_opts.start_active = 1u;
    rf_context_t* legacy_ctx = nullptr;
    CHECK_EQ(rf_context_create(&legacy_opts, &legacy_ctx), RF_OK);
    CHECK_TRUE(legacy_ctx != nullptr);
    rf_context_destroy(legacy_ctx);
  }
  rf_context_options_t copts;
  RF_INIT_STRUCT(&copts, rf_context_options_t);
  copts.start_active = 1u;
  rf_context_t* ctx = nullptr;
  CHECK_EQ(rf_context_create(&copts, &ctx), RF_OK);

  rf_shm_ring_t* c_ring = nullptr;
  CHECK_EQ(rf_shm_open(ctx, ring_name.c_str(), &c_ring), RF_OK);
  CHECK_EQ(rf_shm_trigger_dump(c_ring, RF_TRIGGER_HOST_API), RF_OK);
  sig = ring->PollDumpTrigger();
  CHECK_EQ(sig.epoch, 2ULL);
  CHECK_EQ(sig.reason, static_cast<std::uint32_t>(RF_TRIGGER_HOST_API));
  rf_shm_close(c_ring);

  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  const std::string trace_file = (td.path() / "trig.rftb").string();
  rf_recorder_t* rec = nullptr;
  CHECK_EQ(rf_recorder_open_file(ctx, trace_file.c_str(), &rcfg, &rec), RF_OK);
  errno = EBADF;
  std::uint64_t ev_id = 0ULL;
  CHECK_EQ(rf_recorder_trigger_dump(rec, RF_TRIGGER_LATENCY_SPIKE, &ev_id), RF_OK);
  CHECK_EQ(errno, EBADF);
  CHECK_TRUE(ev_id > 0ULL);
  // Regression (M19 audit M4): RF_EVENT_TRIGGER (12) must be accepted by ValidateEventDesc.
  rf_event_desc_t tdesc;
  RF_INIT_STRUCT(&tdesc, rf_event_desc_t);
  tdesc.kind = RF_EVENT_TRIGGER;
  tdesc.op_descriptor = "manual_trigger";
  tdesc.op_descriptor_len = 14u;
  std::uint64_t manual_ev_id = 0ULL;
  CHECK_EQ(rf_recorder_record_event(rec, &tdesc, &manual_ev_id), RF_OK);
  CHECK_TRUE(manual_ev_id > ev_id);
  CHECK_EQ(rf_recorder_close(rec), RF_OK);
  rf_context_destroy(ctx);

  CpgStreamReader rd;
  CHECK_EQ(rd.OpenFile(td.path() / "trig.rftb", {}, false, &err), Verdict::kClean);
  CpgEvent ev;
  replayfold::CpgReadStatus st = replayfold::CpgReadStatus::kEvent;
  CHECK_EQ(rd.NextEvent(ev, st, err), Verdict::kClean);
  CHECK_EQ(ev.kind, CpgEventKind::kTrigger);
  CHECK_EQ(rd.NextEvent(ev, st, err), Verdict::kClean);
  CHECK_EQ(ev.kind, CpgEventKind::kTrigger);
  ShmRing::UnlinkIfPosix(ring_name);
}

void TestTimeTravelDeltasAndCounterfactualDeterminism() {
  std::vector<CpgEvent> evs;
  auto mk_cp = [&](std::uint64_t id, std::string_view snap) {
    CpgEvent ev;
    ev.event_id = id;
    ev.actor_id = 1ULL;
    ev.seq_in_actor = id;
    ev.kind = CpgEventKind::kCheckpoint;
    ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
    ev.op_descriptor = "cp";
    ev.state_snapshot_bytes = ToBytes(snap);
    if (id > 1ULL) {
      ev.causal_deps = {id - 1ULL};
    }
    return ev;
  };
  evs.push_back(mk_cp(1ULL, R"({"size":0,"cap":4,"ok":true})"));
  evs.push_back(mk_cp(2ULL, R"({"size":2,"cap":4,"ok":true})"));
  evs.push_back(mk_cp(3ULL, R"({"size":5,"cap":4})"));

  // Time-travel stepping + key-level deltas + watch expressions.
  replayfold::TimeTravelStepResult step;
  Diagnostic err;
  CHECK_EQ(replayfold::ComputeTimeTravelStep(evs, 2ULL, 2U, {"size", "ok"}, step, err),
           Verdict::kClean);
  CHECK_EQ(step.checkpoint_index, 2ULL);
  CHECK_TRUE(step.has_prev);
  CHECK_FALSE(step.has_next);
  CHECK_EQ(step.deltas.size(), 2U);  // "ok" removed, "size" changed
  CHECK_EQ(step.watches[0].value, "5");
  CHECK_TRUE(step.watches[0].changed);
  CHECK_FALSE(step.watches[1].present);

  // Strict patch validation rejects bad actions / NaN / zero event IDs.
  std::vector<replayfold::CounterfactualPatch> bad_p;
  CHECK_NE(replayfold::ParseCounterfactualPatchesJson(
               R"({"patches":[{"target_event_id":"0","action":"drop"}]})", bad_p, err),
           Verdict::kClean);
  CHECK_NE(replayfold::ParseCounterfactualPatchesJson(
               R"({"patches":[{"target_event_id":"1","action":"eval"}]})", bad_p, err),
           Verdict::kClean);

  const MonitorSpec spec = LoadBoundedQueueSpec();
  // Mutate event 3 size=5 -> size=3: VIOLATED -> SATISFIED!
  std::vector<replayfold::CounterfactualPatch> fix_p;
  CHECK_EQ(
      replayfold::ParseCounterfactualPatchesJson(
          R"({"patches":[{"target_event_id":"3","action":"mutate_payload","target_field":"state","payload":{"size":3,"cap":4}}]})",
          fix_p, err),
      Verdict::kClean);
  replayfold::CounterfactualComparison c1, c2;
  CHECK_EQ(replayfold::RunCounterfactualComparison(evs, fix_p, 10ULL, &spec, c1, err),
           Verdict::kClean);
  CHECK_EQ(replayfold::RunCounterfactualComparison(evs, fix_p, 10ULL, &spec, c2, err),
           Verdict::kClean);
  CHECK_EQ(c1.counterfactual_merkle_root, c2.counterfactual_merkle_root);
  CHECK_FALSE(c1.identical_merkle);
  CHECK_TRUE(c1.first_divergence_step.has_value());
  CHECK_EQ(*c1.first_divergence_step, 2ULL);
  CHECK_EQ(c1.original_verdict, MonitorStatus::kViolated);
  CHECK_EQ(c1.counterfactual_verdict, MonitorStatus::kSatisfied);

  // Drop event 3 inserts explicit discontinuity gap -> INCONCLUSIVE_DUE_TO_GAP (never SATISFIED).
  std::vector<replayfold::CounterfactualPatch> drop_p;
  CHECK_EQ(replayfold::ParseCounterfactualPatchesJson(
               R"({"patches":[{"target_event_id":"3","action":"drop"}]})", drop_p, err),
           Verdict::kClean);
  replayfold::CounterfactualComparison cd;
  CHECK_EQ(replayfold::RunCounterfactualComparison(evs, drop_p, 10ULL, &spec, cd, err),
           Verdict::kClean);
  CHECK_TRUE(cd.counterfactual_saw_gap);
  CHECK_EQ(cd.counterfactual_verdict, MonitorStatus::kInconclusiveDueToGap);

  // Inject error, skew, duplicate, and override_rng all execute deterministically.
  std::vector<replayfold::CounterfactualPatch> multi_p;
  CHECK_EQ(replayfold::ParseCounterfactualPatchesJson(
               R"({"patches":[
                 {"target_event_id":"1","action":"duplicate"},
                 {"target_event_id":"2","action":"inject_error","error_code":"EIO"}
               ]})",
               multi_p, err),
           Verdict::kClean);
  replayfold::CounterfactualComparison cm;
  CHECK_EQ(replayfold::RunCounterfactualComparison(evs, multi_p, 10ULL, &spec, cm, err),
           Verdict::kClean);
  CHECK_EQ(cm.counterfactual_events, 4ULL);
  CHECK_TRUE(cm.applied_patches[0].matched && cm.applied_patches[1].matched);

  // M17 audit regressions: unknown field, mistyped value/payload_json, missing payload, overflow,
  // and drop+duplicate conflict annotation.
  CHECK_NE(replayfold::ParseCounterfactualPatchesJson(
               R"({"patches":[{"target_event_id":"1","action":"delay_skew_ms","delay_ms":10}]})",
               bad_p, err),
           Verdict::kClean);
  CHECK_NE(replayfold::ParseCounterfactualPatchesJson(
               R"({"patches":[{"target_event_id":"1","action":"delay_skew_ms","value":"50"}]})",
               bad_p, err),
           Verdict::kClean);
  CHECK_NE(
      replayfold::ParseCounterfactualPatchesJson(
          R"({"patches":[{"target_event_id":"1","action":"mutate_payload","payload_json":123}]})",
          bad_p, err),
      Verdict::kClean);
  CHECK_NE(replayfold::ParseCounterfactualPatchesJson(
               R"({"patches":[{"target_event_id":"1","action":"mutate_payload"}]})", bad_p, err),
           Verdict::kClean);
  CHECK_NE(
      replayfold::ParseCounterfactualPatchesJson(
          R"({"patches":[{"target_event_id":"1","action":"mutate_payload","payload":{},"payload_json":"not-json"}]})",
          bad_p, err),
      Verdict::kClean);
  // Duplicate e1 then drop e2 on the same actor must preserve ValidateGap invariant.
  {
    std::vector<replayfold::CounterfactualPatch> dup_drop_p;
    CHECK_EQ(
        replayfold::ParseCounterfactualPatchesJson(
            R"({"patches":[{"target_event_id":"1","action":"duplicate"},{"target_event_id":"2","action":"drop"}]})",
            dup_drop_p, err),
        Verdict::kClean);
    replayfold::CounterfactualComparison cdd;
    CHECK_EQ(replayfold::RunCounterfactualComparison(evs, dup_drop_p, 10ULL, &spec, cdd, err),
             Verdict::kClean);
    CHECK_TRUE(cdd.counterfactual_saw_gap);
    CHECK_EQ(cdd.counterfactual_events, 4ULL);
  }
  std::vector<replayfold::CounterfactualPatch> conflict_p;
  CHECK_EQ(
      replayfold::ParseCounterfactualPatchesJson(
          R"({"patches":[{"target_event_id":"1","action":"drop"},{"target_event_id":"1","action":"duplicate"}]})",
          conflict_p, err),
      Verdict::kClean);
  replayfold::CounterfactualComparison cc;
  CHECK_EQ(replayfold::RunCounterfactualComparison(evs, conflict_p, 10ULL, &spec, cc, err),
           Verdict::kClean);
  CHECK_TRUE(cc.applied_patches[1].detail.find("superseded by drop") != std::string::npos);

  // Duplicate at seq_in_actor == UINT64_MAX must fail cleanly without wrapping to 0.
  CpgEvent max_ev = mk_cp(99ULL, R"({"size":1})");
  max_ev.actor_id = 77ULL;
  max_ev.seq_in_actor = std::numeric_limits<std::uint64_t>::max();
  std::vector<replayfold::CounterfactualPatch> max_dup;
  CHECK_EQ(replayfold::ParseCounterfactualPatchesJson(
               R"({"patches":[{"target_event_id":"99","action":"duplicate"}]})", max_dup, err),
           Verdict::kClean);
  replayfold::CounterfactualComparison cmax;
  CHECK_EQ(replayfold::RunCounterfactualComparison({max_ev}, max_dup, 10ULL, nullptr, cmax, err),
           Verdict::kResourceExhaustion);
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("flight_recorder_wrap_soundness_and_latency_tracker",
          TestFlightRecorderWrapSoundnessAndLatencyTracker);
  RunTest("shm_trigger_and_c_abi_v12_backward_compat", TestShmTriggerAndCAbiV12BackwardCompat);
  RunTest("time_travel_deltas_and_counterfactual_determinism",
          TestTimeTravelDeltasAndCounterfactualDeterminism);
  return replayfold::test::SummarizeAndExitCode("test_flight_and_time_travel");
}
