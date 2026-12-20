#include "test_harness.hpp"

#include "reduce.hpp"
#include "replayfold/engine.hpp"
#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"
#include "scheduler.hpp"
#include "timetravel.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace {

using replayfold::Action;
using replayfold::CacheStats;
using replayfold::CanonicalizeOrder;
using replayfold::Event;
using replayfold::EventId;
using replayfold::FailureKey;
using replayfold::FailureKeyToJson;
using replayfold::FaultKind;
using replayfold::GenerateDispatchTrace;
using replayfold::GenerateGoldenDispatchTrace;
using replayfold::GenerateGoldenRetryTrace;
using replayfold::GenerateResult;
using replayfold::GenerateTrace;
using replayfold::Model;
using replayfold::Policy;
using replayfold::PredicateResult;
using replayfold::PrefixCheckpointCache;
using replayfold::ReduceOptions;
using replayfold::ReduceSequence;
using replayfold::ReductionOutcome;
using replayfold::ReductionStrategy;
using replayfold::ReplayOptions;
using replayfold::ReplayResult;
using replayfold::ReplayTrace;
using replayfold::ReplayWithCheckpointCache;
using replayfold::TimeTravelSession;
using replayfold::Trace;
using replayfold::Verdict;

Event MakeStep(EventId id, std::uint64_t tick, std::string actor, std::int64_t cmd,
               FaultKind fault = FaultKind::kNone,
               std::optional<std::uint64_t> emit_tick = std::nullopt) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.emit_tick = emit_tick;
  ev.actor = std::move(actor);
  ev.action = Action::kStep;
  ev.command_id = cmd;
  ev.fault = fault;
  return ev;
}

Event MakeSave(EventId id, std::uint64_t tick, std::string actor,
               FaultKind fault = FaultKind::kNone) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.actor = std::move(actor);
  ev.action = Action::kSave;
  ev.fault = fault;
  return ev;
}

Event MakeRestart(EventId id, std::uint64_t tick, std::string actor,
                  FaultKind fault = FaultKind::kNone) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.actor = std::move(actor);
  ev.action = Action::kRestart;
  ev.fault = fault;
  return ev;
}

Event MakeRequest(EventId id, std::uint64_t tick, std::string actor, std::string bay,
                  std::int64_t res_id, std::optional<std::uint64_t> emit_tick = std::nullopt) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.emit_tick = emit_tick;
  ev.actor = std::move(actor);
  ev.action = Action::kRequest;
  ev.bay = std::move(bay);
  ev.reservation_id = res_id;
  return ev;
}

Event MakeRelease(EventId id, std::uint64_t tick, std::string actor, std::string bay,
                  std::int64_t res_id, FaultKind fault = FaultKind::kNone) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.actor = std::move(actor);
  ev.action = Action::kRelease;
  ev.bay = std::move(bay);
  ev.reservation_id = res_id;
  ev.fault = fault;
  return ev;
}

Event MakeRedeliver(EventId id, std::uint64_t tick, std::string actor, EventId causal_ref,
                    std::optional<std::uint64_t> emit_tick = std::nullopt) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.emit_tick = emit_tick;
  ev.actor = std::move(actor);
  ev.action = Action::kRedeliver;
  ev.causal_ref = causal_ref;
  return ev;
}

Trace MakePrefixTrace(const Trace& base, const std::vector<Event>& sorted_events, std::size_t len) {
  Trace t;
  t.header = base.header;
  t.header.event_count = static_cast<std::uint64_t>(len);
  t.header.ordered = true;
  t.events.assign(sorted_events.begin(), sorted_events.begin() + static_cast<std::ptrdiff_t>(len));
  return t;
}

void CheckParityWithColdResult(const ReplayResult& actual, const ReplayResult& expected) {
  CHECK_EQ(actual.verdict, expected.verdict);
  CHECK_EQ(actual.events_processed, expected.events_processed);
  CHECK_TRUE(actual.failure_key == expected.failure_key);
  CHECK_EQ(actual.diagnostic.code, expected.diagnostic.code);
  CHECK_EQ(actual.diagnostic.event_id, expected.diagnostic.event_id);
  CHECK_TRUE(actual.stale_release_event_id == expected.stale_release_event_id);
  CHECK_TRUE(actual.incumbent == expected.incumbent);
  CHECK_TRUE(actual.challenger == expected.challenger);
}

void CheckSessionMatchesColdPrefix(const TimeTravelSession& session, const Trace& base,
                                   const std::vector<Event>& sorted_events, Policy policy,
                                   bool validate_full_history = false) {
  const std::size_t idx = session.CurrentIndex();
  const Trace prefix = MakePrefixTrace(base, sorted_events, idx);
  ReplayOptions opts;
  opts.policy = policy;
  opts.validate_full_history = validate_full_history;
  opts.record_frames = (idx > 0U);
  const ReplayResult cold = ReplayTrace(prefix, opts);
  CheckParityWithColdResult(session.CurrentResult(), cold);
  if (idx > 0U && !cold.frames.empty()) {
    CHECK_EQ(session.CurrentStateJson(), cold.frames.back().state_json);
  }
}

void VerifyFullTraversalForTrace(const Trace& trace, Policy policy, std::size_t ckpt_interval) {
  std::vector<Event> sorted = trace.events;
  CanonicalizeOrder(sorted);

  TimeTravelSession session(trace, policy, ckpt_interval, /*validate_full_history=*/false);
  CHECK_EQ(session.TotalEvents(), sorted.size());
  CHECK_EQ(session.CurrentIndex(), 0U);
  CHECK_TRUE(session.CheckpointCount() > 0U);
  CHECK_FALSE(session.StepBack());
  const std::string initial_json = session.CurrentStateJson();

  // Determine expected stop index independently from cold full replay.
  ReplayOptions full_opts;
  full_opts.policy = policy;
  full_opts.validate_full_history = false;
  const ReplayResult cold_full = ReplayTrace(trace, full_opts);
  const std::size_t expected_stop = static_cast<std::size_t>(cold_full.events_processed);

  // StepForward to end (or first halting violation/invalid event) checking exact parity.
  std::size_t steps = 0U;
  while (session.StepForward()) {
    ++steps;
    CHECK_EQ(session.CurrentIndex(), steps);
    CheckSessionMatchesColdPrefix(session, trace, sorted, policy);
  }
  CHECK_EQ(steps, expected_stop);
  CheckParityWithColdResult(session.CurrentResult(), cold_full);
  CHECK_TRUE(session.CheckpointCount() > 0U);
  if (expected_stop >= ckpt_interval) {
    CHECK_TRUE(session.CheckpointCount() > 1U);
  }

  // StepBack all the way to 0 checking exact parity at every step (including leaving halt state).
  while (session.StepBack()) {
    CheckSessionMatchesColdPrefix(session, trace, sorted, policy);
  }
  CHECK_EQ(session.CurrentIndex(), 0U);
  CHECK_EQ(session.CurrentStateJson(), initial_json);
  CHECK_TRUE(session.CurrentPendingQueue().empty());

  // Seek forward, backward, past end (clamped at expected_stop), exact checkpoints, and Reset.
  const std::vector<std::size_t> targets = {
      sorted.size() + 100U,
      0U,
      expected_stop / 2U,
      sorted.size(),
      expected_stop > 2U ? 1U : 0U,
      expected_stop > ckpt_interval ? ckpt_interval : expected_stop,
  };
  for (const std::size_t raw_target : targets) {
    session.Seek(raw_target);
    const std::size_t clamped = std::min(raw_target, expected_stop);
    CHECK_EQ(session.CurrentIndex(), clamped);
    CheckSessionMatchesColdPrefix(session, trace, sorted, policy);
  }

  session.Reset();
  CHECK_EQ(session.CurrentIndex(), 0U);
  CHECK_EQ(session.CurrentStateJson(), initial_json);
  CHECK_TRUE(session.CurrentPendingQueue().empty());
}

void TestTimeTravelCaseAAndCaseB() {
  // Golden Case A and Case B (faulty & fixed) with small checkpoint interval.
  const Trace golden_a = GenerateGoldenRetryTrace();
  VerifyFullTraversalForTrace(golden_a, Policy::kFaulty, 1U);
  VerifyFullTraversalForTrace(golden_a, Policy::kFixed, 2U);

  const Trace golden_b = GenerateGoldenDispatchTrace();
  VerifyFullTraversalForTrace(golden_b, Policy::kFaulty, 1U);
  VerifyFullTraversalForTrace(golden_b, Policy::kFixed, 2U);

  // Larger generated traces (both Case A and Case B, faulty & fixed).
  const GenerateResult gen_a = GenerateTrace(Model::kRetry, 17ULL, 40ULL);
  CHECK_EQ(gen_a.verdict, Verdict::kClean);
  CHECK_TRUE(gen_a.trace.has_value());
  if (gen_a.trace.has_value()) {
    VerifyFullTraversalForTrace(*gen_a.trace, Policy::kFaulty, 8U);
    VerifyFullTraversalForTrace(*gen_a.trace, Policy::kFixed, 8U);
  }

  const GenerateResult gen_b = GenerateDispatchTrace(17ULL, 40ULL, 10U);
  CHECK_EQ(gen_b.verdict, Verdict::kClean);
  CHECK_TRUE(gen_b.trace.has_value());
  if (gen_b.trace.has_value()) {
    VerifyFullTraversalForTrace(*gen_b.trace, Policy::kFaulty, 8U);
    VerifyFullTraversalForTrace(*gen_b.trace, Policy::kFixed, 8U);
  }

  // Pending queue tracking across StepForward / Seek backward / Reset.
  TimeTravelSession pq(golden_b, Policy::kFaulty, 2U, false);
  // Event 4 (id=4, tick=4, emit_tick=2) is in flight after event 2 (tick=2) and 3 (tick=3),
  // then delivered at event 4 (tick=4).
  pq.Seek(2U);
  CHECK_EQ(pq.CurrentPendingQueue().size(), 1U);
  if (pq.CurrentPendingQueue().size() == 1U) {
    CHECK_EQ(pq.CurrentPendingQueue()[0].event_id, 4ULL);
  }
  pq.Seek(3U);
  CHECK_EQ(pq.CurrentPendingQueue().size(), 1U);
  pq.Seek(4U);
  CHECK_TRUE(pq.CurrentPendingQueue().empty());
  pq.Seek(2U);  // Seek backward restores pending queue accurately.
  CHECK_EQ(pq.CurrentPendingQueue().size(), 1U);
  pq.Reset();
  CHECK_TRUE(pq.CurrentPendingQueue().empty());

  // Queue overflow trace in TimeTravelSession reports kResourceExhaustion cleanly.
  Trace overflow_trace;
  overflow_trace.header.model = Model::kRetry;
  overflow_trace.header.queue_limit = 1U;
  overflow_trace.header.event_count = 2U;
  overflow_trace.events = {
      MakeStep(1ULL, 10ULL, "0", 1LL, FaultKind::kNone, 1ULL),
      MakeStep(2ULL, 11ULL, "0", 2LL, FaultKind::kNone, 1ULL),
  };
  TimeTravelSession ov(overflow_trace, Policy::kFaulty, 4U, false);
  CHECK_EQ(ov.CurrentResult().verdict, Verdict::kResourceExhaustion);
  CHECK_EQ(ov.CurrentResult().diagnostic.code, std::string("simulated_queue_overflow"));
  CHECK_FALSE(ov.StepForward());
  ov.Seek(2U);
  CHECK_EQ(ov.CurrentIndex(), 0U);
}

void TestTimeTravelUpdateTraceInvalidatesCheckpoints() {
  // Case A: edit SAVE (id=168) to add fault=interrupted_write.
  const Trace golden_a = GenerateGoldenRetryTrace();
  TimeTravelSession session(golden_a, Policy::kFaulty, 1U, false);
  session.Seek(session.TotalEvents());
  CHECK_TRUE(session.CheckpointCount() > 1U);
  CHECK_EQ(session.CurrentResult().verdict, Verdict::kTargetReproduced);

  Trace edited_a = golden_a;
  edited_a.events[1].fault = FaultKind::kInterruptedWrite;
  session.UpdateTrace(edited_a);
  CHECK_EQ(session.CurrentIndex(), 0U);
  CHECK_EQ(session.CheckpointCount(), 1U);  // All old checkpoints invalidated immediately.
  session.Seek(session.TotalEvents());
  CHECK_EQ(session.CurrentResult().verdict, Verdict::kInvalidHistory);
  CHECK_EQ(session.CurrentResult().diagnostic.code, std::string("restart_without_checkpoint"));

  // Case B: edit RELEASE (id=2) to add fault=drop -> dropped_release_reference.
  const Trace golden_b = GenerateGoldenDispatchTrace();
  session.UpdateTrace(golden_b);
  CHECK_EQ(session.CurrentIndex(), 0U);
  CHECK_EQ(session.CheckpointCount(), 1U);
  session.Seek(session.TotalEvents());
  CHECK_EQ(session.CurrentResult().verdict, Verdict::kTargetReproduced);

  Trace edited_b = golden_b;
  edited_b.events[1].fault = FaultKind::kDrop;
  session.UpdateTrace(edited_b);
  CHECK_EQ(session.CurrentIndex(), 0U);
  CHECK_EQ(session.CheckpointCount(), 1U);
  session.Seek(session.TotalEvents());
  CHECK_EQ(session.CurrentResult().verdict, Verdict::kInvalidHistory);
  CHECK_EQ(session.CurrentResult().diagnostic.code, std::string("dropped_release_reference"));
}

void TestPrefixCheckpointCacheHitsMismatchesFaultTagAndLru() {
  // Build a 16-event clean Case A base trace with SAVE at event 2.
  Trace base_a;
  base_a.header.model = Model::kRetry;
  base_a.header.ordered = true;
  base_a.events.push_back(MakeStep(1ULL, 1ULL, "0", 42LL));
  base_a.events.push_back(MakeSave(2ULL, 2ULL, "0"));
  for (std::uint64_t i = 3ULL; i <= 16ULL; ++i) {
    base_a.events.push_back(MakeStep(i, i, "1", static_cast<std::int64_t>(i)));
  }
  base_a.header.event_count = base_a.events.size();

  PrefixCheckpointCache cache(16U);
  CacheStats stats;
  ReplayOptions opts;
  opts.policy = Policy::kFaulty;

  const ReplayResult r1 = ReplayWithCheckpointCache(base_a, opts, cache, &stats);
  CHECK_EQ(r1.verdict, Verdict::kClean);
  CHECK_EQ(stats.misses, 1ULL);
  CHECK_EQ(stats.hits, 0ULL);
  CHECK_TRUE(stats.stores >= 1ULL);

  // Exact match reuse + extended trace reusing exact 16-event prefix.
  Trace ext_a = base_a;
  ext_a.events.push_back(MakeRestart(17ULL, 17ULL, "0"));
  ext_a.events.push_back(MakeStep(18ULL, 18ULL, "0", 42LL));
  ext_a.header.event_count = ext_a.events.size();

  CacheStats hit_stats;
  const ReplayResult r_ext = ReplayWithCheckpointCache(ext_a, opts, cache, &hit_stats);
  CheckParityWithColdResult(r_ext, ReplayTrace(ext_a, opts));
  CHECK_EQ(r_ext.verdict, Verdict::kTargetReproduced);
  CHECK_EQ(hit_stats.hits, 1ULL);
  CHECK_EQ(hit_stats.events_reused, 16ULL);
  CHECK_EQ(hit_stats.events_replayed, 2ULL);

  // Config mismatches MUST miss completely (policy, queue_limit, validate_full_history,
  // max_actors, max_bays).
  const auto expect_miss = [&](const ReplayOptions& other_opts, const Trace& t) {
    CacheStats ms;
    const ReplayResult cached = ReplayWithCheckpointCache(t, other_opts, cache, &ms);
    const ReplayResult cold = ReplayTrace(t, other_opts);
    CheckParityWithColdResult(cached, cold);
    CHECK_EQ(ms.hits, 0ULL);
    CHECK_EQ(ms.misses, 1ULL);
    CHECK_EQ(ms.events_reused, 0ULL);
  };

  ReplayOptions fixed_opts = opts;
  fixed_opts.policy = Policy::kFixed;
  expect_miss(fixed_opts, ext_a);

  ReplayOptions ql_opts = opts;
  ql_opts.queue_limit = 100U;
  expect_miss(ql_opts, ext_a);

  ReplayOptions vfh_opts = opts;
  vfh_opts.validate_full_history = true;
  expect_miss(vfh_opts, ext_a);

  ReplayOptions ma_opts = opts;
  ma_opts.max_actors = 100U;
  expect_miss(ma_opts, ext_a);

  ReplayOptions mb_opts = opts;
  mb_opts.max_bays = 100U;
  expect_miss(mb_opts, ext_a);

  // record_frames == true bypasses cache reuse.
  ReplayOptions frame_opts = opts;
  frame_opts.record_frames = true;
  CacheStats fs;
  const ReplayResult r_frames = ReplayWithCheckpointCache(ext_a, frame_opts, cache, &fs);
  const ReplayResult cold_frames = ReplayTrace(ext_a, frame_opts);
  CheckParityWithColdResult(r_frames, cold_frames);
  CHECK_EQ(r_frames.frames.size(), ext_a.events.size());
  CHECK_EQ(fs.hits, 0ULL);
  CHECK_EQ(fs.misses, 1ULL);

  // Counterexample #3: Fault tag difference (SAVE vs SAVE(interrupted_write)).
  // If cache ignored Event::fault, prefix 16 would hit and wrongly reproduce violation
  // instead of returning invalid_history (restart_without_checkpoint)!
  Trace iw_ext = ext_a;
  iw_ext.events[1].fault = FaultKind::kInterruptedWrite;
  CacheStats iw_stats;
  const ReplayResult r_iw = ReplayWithCheckpointCache(iw_ext, opts, cache, &iw_stats);
  const ReplayResult cold_iw = ReplayTrace(iw_ext, opts);
  CheckParityWithColdResult(r_iw, cold_iw);
  CHECK_EQ(r_iw.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(r_iw.diagnostic.code, std::string("restart_without_checkpoint"));
  CHECK_EQ(iw_stats.hits, 0ULL);
  CHECK_EQ(iw_stats.events_reused, 0ULL);

  // Case B fault tag difference: RELEASE vs RELEASE(drop).
  Trace disp_base;
  disp_base.header.model = Model::kDispatch;
  disp_base.header.ordered = true;
  disp_base.events.push_back(MakeRequest(1ULL, 1ULL, "A", "X", 11LL));
  disp_base.events.push_back(MakeRelease(2ULL, 2ULL, "A", "X", 11LL));
  disp_base.events.push_back(MakeRequest(3ULL, 3ULL, "A", "X", 12LL));
  disp_base.header.event_count = disp_base.events.size();

  PrefixCheckpointCache disp_cache(8U);
  CacheStats ds1;
  CHECK_EQ(ReplayWithCheckpointCache(disp_base, opts, disp_cache, &ds1).verdict, Verdict::kClean);

  Trace disp_drop = disp_base;
  disp_drop.events[1].fault = FaultKind::kDrop;
  disp_drop.events.push_back(MakeRedeliver(4ULL, 4ULL, "A", 2ULL));
  disp_drop.header.event_count = disp_drop.events.size();
  CacheStats ds2;
  const ReplayResult r_dd = ReplayWithCheckpointCache(disp_drop, opts, disp_cache, &ds2);
  CheckParityWithColdResult(r_dd, ReplayTrace(disp_drop, opts));
  CHECK_EQ(r_dd.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(r_dd.diagnostic.code, std::string("dropped_release_reference"));
  CHECK_EQ(ds2.hits, 0ULL);
  CHECK_EQ(ds2.events_reused, 0ULL);

  // LRU eviction cap (capacity = 2).
  auto make_unique_trace = [](std::int64_t cmd_base) {
    Trace t;
    t.header.model = Model::kRetry;
    t.header.ordered = true;
    for (std::uint64_t i = 1ULL; i <= 8ULL; ++i) {
      t.events.push_back(MakeStep(i, i, "0", cmd_base + static_cast<std::int64_t>(i)));
    }
    t.header.event_count = t.events.size();
    return t;
  };
  const Trace t1 = make_unique_trace(100LL);
  const Trace t2 = make_unique_trace(200LL);
  const Trace t3 = make_unique_trace(300LL);

  PrefixCheckpointCache lru(2U);
  CacheStats ls;
  ReplayWithCheckpointCache(t1, opts, lru, &ls);  // stores t1 (seq 1)
  ReplayWithCheckpointCache(t2, opts, lru, &ls);  // stores t2 (seq 2)
  CHECK_EQ(lru.size(), 2U);
  ReplayWithCheckpointCache(t1, opts, lru, &ls);  // hits t1 (seq 3); t2 is now LRU
  CHECK_EQ(ls.hits, 1ULL);
  ReplayWithCheckpointCache(t3, opts, lru, &ls);  // evicts t2, stores t3 (seq 4)
  CHECK_EQ(lru.size(), 2U);
  CHECK_EQ(ls.evictions, 1ULL);

  CacheStats check_t2;
  ReplayWithCheckpointCache(t2, opts, lru, &check_t2);
  CHECK_EQ(check_t2.hits, 0ULL);  // t2 was evicted

  // Re-insert t1 and t3 check after t2 re-inserted: check capacity 0 stores nothing.
  lru.Clear();
  CHECK_EQ(lru.size(), 0U);
  PrefixCheckpointCache zero_cap(0U);
  CacheStats zstats;
  ReplayWithCheckpointCache(t1, opts, zero_cap, &zstats);
  CHECK_EQ(zero_cap.size(), 0U);
  CHECK_EQ(zstats.stores, 0ULL);
}

void TestCheckpointCacheFullDdminParity() {
  // 100% bit-for-bit parity vs cold ReplayTrace across full ddmin reduction
  // on both Case A and Case B.
  for (const Model model : {Model::kRetry, Model::kDispatch}) {
    const GenerateResult gen = (model == Model::kRetry)
                                   ? GenerateTrace(Model::kRetry, 17ULL, 512ULL)
                                   : GenerateDispatchTrace(17ULL, 512ULL);
    CHECK_EQ(gen.verdict, Verdict::kClean);
    CHECK_TRUE(gen.trace.has_value());
    if (!gen.trace.has_value()) {
      continue;
    }

    ReplayOptions opts;
    opts.policy = Policy::kFaulty;
    const ReplayResult baseline = ReplayTrace(*gen.trace, opts);
    CHECK_EQ(baseline.verdict, Verdict::kTargetReproduced);
    CHECK_TRUE(baseline.failure_key.has_value());
    if (!baseline.failure_key.has_value()) {
      continue;
    }
    const FailureKey target = *baseline.failure_key;

    PrefixCheckpointCache cache(64U);
    CacheStats stats;

    const auto make_trace = [&](const std::vector<Event>& events) {
      Trace t;
      t.header = gen.trace->header;
      t.header.event_count = events.size();
      t.header.ordered = true;
      t.events = events;
      return t;
    };

    const auto cached_pred = [&](const std::vector<Event>& cand) -> PredicateResult<FailureKey> {
      const Trace t = make_trace(cand);
      const ReplayResult cached = ReplayWithCheckpointCache(t, opts, cache, &stats);
      const ReplayResult cold = ReplayTrace(t, opts);
      CheckParityWithColdResult(cached, cold);
      return {cached.verdict, cached.failure_key, 1ULL, cached.diagnostic.code};
    };
    const auto cold_pred = [&](const std::vector<Event>& cand) -> PredicateResult<FailureKey> {
      const Trace t = make_trace(cand);
      const ReplayResult cold = ReplayTrace(t, opts);
      return {cold.verdict, cold.failure_key, 1ULL, cold.diagnostic.code};
    };

    ReduceOptions ro;
    ro.strategy = ReductionStrategy::kDdmin;
    const auto id_of = [](const Event& e) noexcept { return e.event_id; };

    const auto cached_res =
        ReduceSequence(gen.trace->events, target, cached_pred, FailureKeyToJson, id_of, ro);
    const auto cold_res =
        ReduceSequence(gen.trace->events, target, cold_pred, FailureKeyToJson, id_of, ro);

    CHECK_EQ(static_cast<int>(cached_res.outcome),
             static_cast<int>(ReductionOutcome::kVerified1Minimal));
    CHECK_EQ(static_cast<int>(cached_res.outcome), static_cast<int>(cold_res.outcome));
    CHECK_EQ(cached_res.evaluations_used, cold_res.evaluations_used);
    CHECK_EQ(cached_res.reduced_count, cold_res.reduced_count);
    CHECK_EQ(cached_res.reduced_count, model == Model::kRetry ? 4U : 5U);
    CHECK_TRUE(cached_res.reduced_items == cold_res.reduced_items);
    CHECK_EQ(cached_res.single_deletion_checks.size(), cold_res.single_deletion_checks.size());
    CHECK_TRUE(stats.hits > 0ULL);
    CHECK_TRUE(stats.events_reused > 0ULL);
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("time_travel_case_a_and_case_b", TestTimeTravelCaseAAndCaseB);
  RunTest("time_travel_update_trace_invalidates_checkpoints",
          TestTimeTravelUpdateTraceInvalidatesCheckpoints);
  RunTest("prefix_checkpoint_cache_hits_mismatches_fault_tag_and_lru",
          TestPrefixCheckpointCacheHitsMismatchesFaultTagAndLru);
  RunTest("checkpoint_cache_full_ddmin_parity", TestCheckpointCacheFullDdminParity);
  return replayfold::test::SummarizeAndExitCode("test_timetravel");
}
