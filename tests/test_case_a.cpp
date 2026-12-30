#include "test_harness.hpp"

#include "replayfold/engine.hpp"
#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::Action;
using replayfold::CompareTrace;
using replayfold::ComparisonResult;
using replayfold::Event;
using replayfold::FailureKey;
using replayfold::FaultKind;
using replayfold::GenerateGoldenTrace;
using replayfold::GenerateResult;
using replayfold::GenerateTrace;
using replayfold::Model;
using replayfold::ParseResult;
using replayfold::ParseTraceJsonl;
using replayfold::Policy;
using replayfold::ReplayOptions;
using replayfold::ReplayResult;
using replayfold::ReplayTrace;
using replayfold::SerializeComparisonJson;
using replayfold::SerializeReplayJson;
using replayfold::SerializeTraceJsonl;
using replayfold::Trace;
using replayfold::Verdict;

Event MakeStep(std::uint64_t id, std::uint64_t tick, std::string actor, std::int64_t cmd,
               FaultKind fault = FaultKind::kNone) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.actor = std::move(actor);
  ev.action = Action::kStep;
  ev.command_id = cmd;
  ev.fault = fault;
  return ev;
}

Event MakeSave(std::uint64_t id, std::uint64_t tick, std::string actor,
               FaultKind fault = FaultKind::kNone) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.actor = std::move(actor);
  ev.action = Action::kSave;
  ev.fault = fault;
  return ev;
}

Event MakeRestart(std::uint64_t id, std::uint64_t tick, std::string actor,
                  FaultKind fault = FaultKind::kNone) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.actor = std::move(actor);
  ev.action = Action::kRestart;
  ev.fault = fault;
  return ev;
}

Trace MakeRetryTrace(std::vector<Event> events, std::uint64_t seed = 17ULL) {
  Trace t;
  t.header.model = Model::kRetry;
  t.header.seed = seed;
  t.header.event_count = events.size();
  t.header.ordered = false;
  t.events = std::move(events);
  return t;
}

std::vector<Event> GoldenEvents() {
  return {
      MakeStep(37ULL, 37ULL, "0", 42LL),
      MakeSave(168ULL, 168ULL, "0"),
      MakeRestart(341ULL, 341ULL, "0"),
      MakeStep(496ULL, 496ULL, "0", 42LL),
  };
}

FailureKey GoldenFailureKey() {
  FailureKey k;
  k.model = Model::kRetry;
  k.invariant = "duplicate_command_moved";
  k.trigger_event_id = 496ULL;
  k.actor = "0";
  k.command_id = 42LL;
  return k;
}

ReplayResult RunPolicy(const Trace& trace, Policy policy, bool full = false) {
  ReplayOptions opts;
  opts.policy = policy;
  opts.validate_full_history = full;
  opts.record_frames = true;
  return ReplayTrace(trace, opts);
}

void TestGoldenSequenceAndPositions() {
  const Trace trace = MakeRetryTrace(GoldenEvents());
  const ComparisonResult cmp =
      CompareTrace(trace, /*record_frames=*/true, /*validate_full_history=*/false);

  CHECK_EQ(cmp.faulty_verdict, Verdict::kTargetReproduced);
  CHECK_EQ(cmp.fixed_verdict, Verdict::kClean);
  CHECK_TRUE(cmp.first_divergence.has_value());
  CHECK_TRUE(cmp.first_violation.has_value());
  CHECK_TRUE(cmp.failure_key.has_value());

  if (cmp.first_divergence.has_value()) {
    CHECK_EQ(cmp.first_divergence->event_id, 341ULL);
    CHECK_EQ(cmp.first_divergence->tick, 341ULL);
  }
  if (cmp.first_violation.has_value()) {
    CHECK_EQ(cmp.first_violation->event_id, 496ULL);
    CHECK_EQ(cmp.first_violation->tick, 496ULL);
  }
  if (cmp.failure_key.has_value()) {
    CHECK_TRUE(*cmp.failure_key == GoldenFailureKey());
  }

  // Verify exact positions: faulty 1,1,1,2 and fixed 1,1,1,1.
  CHECK_EQ(cmp.frames.size(), 4U);
  if (cmp.frames.size() == 4U) {
    const std::array<std::string_view, 4> expected_faulty = {
        R"("position":"1")", R"("position":"1")", R"("position":"1")", R"("position":"2")"};
    const std::array<std::string_view, 4> expected_fixed = {
        R"("position":"1")", R"("position":"1")", R"("position":"1")", R"("position":"1")"};
    for (std::size_t i = 0; i < 4U; ++i) {
      CHECK_TRUE(cmp.frames[i].faulty.state_json.find(expected_faulty[i]) != std::string::npos);
      CHECK_TRUE(cmp.frames[i].fixed.state_json.find(expected_fixed[i]) != std::string::npos);
    }
    CHECK_FALSE(cmp.frames[0].is_divergence);
    CHECK_FALSE(cmp.frames[1].is_divergence);
    CHECK_TRUE(cmp.frames[2].is_divergence);
    CHECK_TRUE(cmp.frames[3].is_violation);
  }

  // Verify reversed input vector produces identical outcome.
  std::vector<Event> reversed = GoldenEvents();
  std::reverse(reversed.begin(), reversed.end());
  const ComparisonResult cmp_rev = CompareTrace(MakeRetryTrace(reversed), true, false);
  CHECK_EQ(cmp_rev.faulty_verdict, Verdict::kTargetReproduced);
  CHECK_EQ(cmp_rev.fixed_verdict, Verdict::kClean);
  CHECK_TRUE(cmp_rev.first_divergence.has_value() && cmp_rev.first_divergence->event_id == 341ULL);
  CHECK_TRUE(cmp_rev.first_violation.has_value() && cmp_rev.first_violation->event_id == 496ULL);

  // Verify GenerateGoldenTrace matches contract golden trace.
  const Trace gen_golden = GenerateGoldenTrace(Model::kRetry);
  CHECK_EQ(gen_golden.events.size(), 4U);
  if (gen_golden.events.size() == 4U) {
    CHECK_EQ(gen_golden.events[0].event_id, 37ULL);
    CHECK_EQ(gen_golden.events[1].event_id, 168ULL);
    CHECK_EQ(gen_golden.events[2].event_id, 341ULL);
    CHECK_EQ(gen_golden.events[3].event_id, 496ULL);
  }

  // Check JSON serializers produce key fields cleanly.
  const std::string comp_json = SerializeComparisonJson(cmp, trace);
  CHECK_TRUE(comp_json.find(R"("schema":"replayfold.report")") != std::string::npos);
  CHECK_TRUE(comp_json.find(R"("invariant":"duplicate_command_moved")") != std::string::npos);
  CHECK_TRUE(comp_json.find(R"("trigger_event_id":"496")") != std::string::npos);

  const ReplayResult rr = RunPolicy(trace, Policy::kFaulty);
  const std::string replay_json = SerializeReplayJson(rr, Model::kRetry, Policy::kFaulty);
  CHECK_TRUE(replay_json.find(R"("verdict":"target_reproduced")") != std::string::npos);
  CHECK_TRUE(replay_json.find(R"("command_id":"42")") != std::string::npos);
}

void TestSingleDeletionsAndAll16Subsequences() {
  const std::vector<Event> golden = GoldenEvents();
  const std::array<Verdict, 4> expected_del = {Verdict::kClean, Verdict::kInvalidHistory,
                                               Verdict::kClean, Verdict::kClean};

  for (std::size_t drop = 0; drop < golden.size(); ++drop) {
    std::vector<Event> cand;
    for (std::size_t i = 0; i < golden.size(); ++i) {
      if (i != drop) {
        cand.push_back(golden[i]);
      }
    }
    const Trace t = MakeRetryTrace(cand);
    CHECK_EQ(RunPolicy(t, Policy::kFaulty).verdict, expected_del[drop]);
    CHECK_EQ(RunPolicy(t, Policy::kFixed).verdict, expected_del[drop]);
  }

  std::map<Verdict, int> faulty_counts;
  std::map<Verdict, int> fixed_counts;
  std::vector<std::vector<std::uint64_t>> faulty_hits;
  std::vector<std::vector<std::uint64_t>> fixed_hits;

  for (std::size_t mask = 0; mask < (1U << 4U); ++mask) {
    std::vector<Event> sub;
    std::vector<std::uint64_t> ids;
    for (std::size_t i = 0; i < 4U; ++i) {
      if ((mask >> i) & 1U) {
        sub.push_back(golden[i]);
        ids.push_back(golden[i].event_id);
      }
    }
    const Trace t = MakeRetryTrace(sub);
    const Verdict fv = RunPolicy(t, Policy::kFaulty).verdict;
    const Verdict xv = RunPolicy(t, Policy::kFixed).verdict;
    ++faulty_counts[fv];
    ++fixed_counts[xv];
    if (fv == Verdict::kTargetReproduced) {
      faulty_hits.push_back(ids);
    }
    if (xv == Verdict::kTargetReproduced) {
      fixed_hits.push_back(ids);
    }
  }

  CHECK_EQ(faulty_counts[Verdict::kInvalidHistory], 4);
  CHECK_EQ(faulty_counts[Verdict::kClean], 11);
  CHECK_EQ(faulty_counts[Verdict::kTargetReproduced], 1);
  CHECK_EQ(faulty_hits.size(), 1U);
  if (faulty_hits.size() == 1U) {
    CHECK_TRUE(faulty_hits[0] == (std::vector<std::uint64_t>{37ULL, 168ULL, 341ULL, 496ULL}));
  }

  CHECK_EQ(fixed_counts[Verdict::kInvalidHistory], 4);
  CHECK_EQ(fixed_counts[Verdict::kClean], 12);
  CHECK_EQ(fixed_counts[Verdict::kTargetReproduced], 0);
  CHECK_TRUE(fixed_hits.empty());
}

void TestRepeatedSaveSaveBeforeStepAndReusableCheckpoint() {
  // Repeated SAVE after faulty RESTART must still reproduce violation (NOT invalid_history).
  const Trace rep_save = MakeRetryTrace({
      MakeStep(1, 10, "0", 42),
      MakeSave(2, 20, "0"),
      MakeRestart(3, 30, "0"),
      MakeSave(4, 40, "0"),
      MakeSave(5, 50, "0"),
      MakeRestart(6, 60, "0"),
      MakeStep(7, 70, "0", 42),
  });
  const ReplayResult rf = RunPolicy(rep_save, Policy::kFaulty);
  const ReplayResult rx = RunPolicy(rep_save, Policy::kFixed);
  CHECK_EQ(rf.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(rf.failure_key.has_value() && rf.failure_key->trigger_event_id == 7ULL);
  CHECK_EQ(rx.verdict, Verdict::kClean);

  // SAVE before any STEP is valid; RESTART after it is valid; subsequent new STEP stales it.
  CHECK_EQ(RunPolicy(MakeRetryTrace({MakeSave(1, 10, "0")}), Policy::kFaulty).verdict,
           Verdict::kClean);
  CHECK_EQ(
      RunPolicy(MakeRetryTrace({MakeSave(1, 10, "0"), MakeRestart(2, 20, "0")}), Policy::kFaulty)
          .verdict,
      Verdict::kClean);
  CHECK_EQ(RunPolicy(MakeRetryTrace(
                         {MakeSave(1, 10, "0"), MakeRestart(2, 20, "0"), MakeStep(3, 30, "0", 1)}),
                     Policy::kFaulty)
               .verdict,
           Verdict::kClean);
  CHECK_EQ(RunPolicy(MakeRetryTrace(
                         {MakeSave(1, 10, "0"), MakeStep(2, 20, "0", 1), MakeRestart(3, 30, "0")}),
                     Policy::kFaulty)
               .verdict,
           Verdict::kInvalidHistory);

  // Duplicate SAVE + retry STEP does not stale checkpoint + reusable checkpoint across 2 RESTARTs.
  const Trace reusable = MakeRetryTrace({
      MakeSave(1, 10, "0"),
      MakeSave(2, 20, "0"),
      MakeStep(3, 30, "0", 42),
      MakeSave(4, 40, "0"),
      MakeSave(5, 50, "0"),
      MakeStep(6, 60, "0", 42),
      MakeRestart(7, 70, "0"),
      MakeRestart(8, 80, "0"),
      MakeStep(9, 90, "0", 42),
  });
  const ReplayResult rr_f = RunPolicy(reusable, Policy::kFaulty);
  const ReplayResult rr_x = RunPolicy(reusable, Policy::kFixed);
  CHECK_EQ(rr_f.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(rr_f.failure_key.has_value() && rr_f.failure_key->trigger_event_id == 9ULL);
  CHECK_EQ(rr_x.verdict, Verdict::kClean);
}

void TestInvalidCommandAndCheckpointHistories() {
  // command_id <= 0.
  for (const std::int64_t bad :
       std::array<std::int64_t, 4>{0, -1, -42, std::numeric_limits<std::int64_t>::min()}) {
    const ReplayResult r = RunPolicy(MakeRetryTrace({MakeStep(1, 10, "0", bad)}), Policy::kFaulty);
    CHECK_EQ(r.verdict, Verdict::kInvalidHistory);
    CHECK_EQ(r.diagnostic.code, std::string("non_positive_command_id"));
  }

  // Lower command_id invalid normally and after faulty RESTART cleared runtime last_cmd_id.
  const ReplayResult lower = RunPolicy(
      MakeRetryTrace({MakeStep(1, 10, "0", 10), MakeStep(2, 20, "0", 9)}), Policy::kFaulty);
  CHECK_EQ(lower.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(lower.diagnostic.code, std::string("lower_command_id"));

  const ReplayResult lower_after_restart =
      RunPolicy(MakeRetryTrace({MakeStep(1, 10, "0", 42), MakeSave(2, 20, "0"),
                                MakeRestart(3, 30, "0"), MakeStep(4, 40, "0", 41)}),
                Policy::kFaulty);
  CHECK_EQ(lower_after_restart.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(lower_after_restart.diagnostic.code, std::string("lower_command_id"));
  CHECK_EQ(lower_after_restart.diagnostic.event_id, 4ULL);

  // Stale checkpoint invalid.
  const ReplayResult stale =
      RunPolicy(MakeRetryTrace({MakeStep(1, 10, "0", 10), MakeSave(2, 20, "0"),
                                MakeStep(3, 30, "0", 11), MakeRestart(4, 40, "0")}),
                Policy::kFixed);
  CHECK_EQ(stale.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(stale.diagnostic.code, std::string("stale_checkpoint"));

  // Restart without checkpoint invalid (including per-actor isolation).
  const ReplayResult no_ckpt = RunPolicy(
      MakeRetryTrace({MakeStep(1, 10, "0", 1), MakeSave(2, 20, "0"), MakeRestart(3, 30, "1")}),
      Policy::kFaulty);
  CHECK_EQ(no_ckpt.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(no_ckpt.diagnostic.code, std::string("restart_without_checkpoint"));
}

void TestInterruptedWriteAndDropFaults() {
  // interrupted_write preserves prior fresh checkpoint.
  const Trace iw_preserves = MakeRetryTrace({
      MakeStep(1, 10, "0", 42),
      MakeSave(2, 20, "0"),
      MakeSave(3, 30, "0", FaultKind::kInterruptedWrite),
      MakeRestart(4, 40, "0"),
      MakeStep(5, 50, "0", 42),
  });
  CHECK_EQ(RunPolicy(iw_preserves, Policy::kFaulty).verdict, Verdict::kTargetReproduced);
  CHECK_EQ(RunPolicy(iw_preserves, Policy::kFixed).verdict, Verdict::kClean);

  // interrupted_write does not create a checkpoint if none existed.
  const ReplayResult iw_none = RunPolicy(
      MakeRetryTrace({MakeSave(1, 10, "0", FaultKind::kInterruptedWrite), MakeRestart(2, 20, "0")}),
      Policy::kFaulty);
  CHECK_EQ(iw_none.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(iw_none.diagnostic.code, std::string("restart_without_checkpoint"));

  // interrupted_write does not refresh a stale checkpoint.
  const ReplayResult iw_stale = RunPolicy(
      MakeRetryTrace({MakeStep(1, 10, "0", 10), MakeSave(2, 20, "0"), MakeStep(3, 30, "0", 11),
                      MakeSave(4, 40, "0", FaultKind::kInterruptedWrite), MakeRestart(5, 50, "0")}),
      Policy::kFaulty);
  CHECK_EQ(iw_stale.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(iw_stale.diagnostic.code, std::string("stale_checkpoint"));

  // Dropped STEP leaves state & observer unchanged (even cmd 11 dropped keeps 10 as latest).
  const Trace drop_step = MakeRetryTrace({
      MakeStep(1, 10, "0", 10),
      MakeStep(2, 20, "0", 11, FaultKind::kDrop),
      MakeSave(3, 30, "0"),
      MakeRestart(4, 40, "0"),
      MakeStep(5, 50, "0", 10),
  });
  CHECK_EQ(RunPolicy(drop_step, Policy::kFaulty).verdict, Verdict::kTargetReproduced);
  CHECK_EQ(RunPolicy(drop_step, Policy::kFixed).verdict, Verdict::kClean);

  // Dropped retry STEP does not trigger violation.
  const Trace drop_retry = MakeRetryTrace({
      MakeStep(1, 10, "0", 42),
      MakeSave(2, 20, "0"),
      MakeRestart(3, 30, "0"),
      MakeStep(4, 40, "0", 42, FaultKind::kDrop),
  });
  CHECK_EQ(RunPolicy(drop_retry, Policy::kFaulty).verdict, Verdict::kClean);

  // Dropped SAVE leaves no checkpoint; dropped RESTART avoids dropping last_cmd_id.
  CHECK_EQ(
      RunPolicy(MakeRetryTrace({MakeStep(1, 10, "0", 42), MakeSave(2, 20, "0", FaultKind::kDrop),
                                MakeRestart(3, 30, "0")}),
                Policy::kFaulty)
          .verdict,
      Verdict::kInvalidHistory);
  CHECK_EQ(RunPolicy(MakeRetryTrace({MakeStep(1, 10, "0", 42), MakeSave(2, 20, "0"),
                                     MakeRestart(3, 30, "0", FaultKind::kDrop),
                                     MakeStep(4, 40, "0", 42)}),
                     Policy::kFaulty)
               .verdict,
           Verdict::kClean);
}

void TestValidateFullHistorySemantics() {
  std::vector<Event> events = GoldenEvents();
  events.push_back(MakeStep(600ULL, 600ULL, "0", 1LL));  // trailing lower_command_id
  const Trace t = MakeRetryTrace(events);

  const ReplayResult stop = RunPolicy(t, Policy::kFaulty, /*full=*/false);
  CHECK_EQ(stop.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(stop.failure_key.has_value() && *stop.failure_key == GoldenFailureKey());
  CHECK_EQ(stop.events_processed, 4ULL);

  const ReplayResult full = RunPolicy(t, Policy::kFaulty, /*full=*/true);
  // Contract (DESIGN.md section 5, A7): validates remaining events without mutating
  // first-violation identity, and surfaces trailing invalid event.
  CHECK_EQ(full.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(full.diagnostic.code, std::string("lower_command_id"));
  CHECK_EQ(full.diagnostic.event_id, 600ULL);
  CHECK_TRUE(full.failure_key.has_value() && *full.failure_key == GoldenFailureKey());

  // Valid events after violation keep target_reproduced and original trigger 496.
  std::vector<Event> valid_after = GoldenEvents();
  valid_after.push_back(MakeSave(500, 500, "0"));
  valid_after.push_back(MakeRestart(510, 510, "0"));
  valid_after.push_back(MakeStep(520, 520, "0", 42));
  const ReplayResult full_valid = RunPolicy(MakeRetryTrace(valid_after), Policy::kFaulty, true);
  CHECK_EQ(full_valid.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(full_valid.failure_key.has_value() && *full_valid.failure_key == GoldenFailureKey());
}

void TestShiftedIdsNoiseCompetingFailureAndEqualTick() {
  // Shifted IDs + shifted positions via same-actor earlier STEPs preserve FailureKey.
  const Trace base_shifted = MakeRetryTrace({
      MakeStep(1037, 1037, "0", 42),
      MakeSave(1168, 1168, "0"),
      MakeRestart(1341, 1341, "0"),
      MakeStep(1496, 1496, "0", 42),
  });
  const Trace with_same_actor_noise = MakeRetryTrace({
      MakeStep(100, 100, "0", 1),
      MakeStep(200, 200, "0", 2),
      MakeStep(1037, 1037, "0", 42),
      MakeSave(1168, 1168, "0"),
      MakeRestart(1341, 1341, "0"),
      MakeStep(1496, 1496, "0", 42),
      MakeStep(1600, 1600, "1", 7),
      MakeStep(1700, 1700, "rover-alpha", 99),
  });
  const ReplayResult r_base = RunPolicy(base_shifted, Policy::kFaulty);
  const ReplayResult r_noise = RunPolicy(with_same_actor_noise, Policy::kFaulty);
  CHECK_EQ(r_base.verdict, Verdict::kTargetReproduced);
  CHECK_EQ(r_noise.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(r_base.failure_key.has_value() && r_noise.failure_key.has_value());
  if (r_base.failure_key.has_value() && r_noise.failure_key.has_value()) {
    CHECK_TRUE(*r_base.failure_key == *r_noise.failure_key);
    CHECK_FALSE(*r_base.failure_key == GoldenFailureKey());  // shifted trigger_event_id differs
  }

  // Competing failure on actor "1" produces a distinct FailureKey.
  std::vector<Event> competing = {
      MakeStep(1, 1, "1", 10),
      MakeSave(2, 2, "1"),
      MakeRestart(3, 3, "1"),
      MakeStep(4, 4, "1", 10),
  };
  const std::vector<Event> g = GoldenEvents();
  competing.insert(competing.end(), g.begin(), g.end());
  const ReplayResult r_comp = RunPolicy(MakeRetryTrace(competing), Policy::kFaulty);
  CHECK_EQ(r_comp.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(r_comp.failure_key.has_value());
  if (r_comp.failure_key.has_value()) {
    CHECK_FALSE(*r_comp.failure_key == GoldenFailureKey());
    CHECK_EQ(r_comp.failure_key->actor, std::string("1"));
    CHECK_EQ(r_comp.failure_key->trigger_event_id, 4ULL);
  }

  // Equal-tick ordering uses numeric ascending event_id.
  const Trace tied_valid = MakeRetryTrace({
      MakeStep(496, 100, "0", 42),
      MakeRestart(341, 100, "0"),
      MakeSave(168, 100, "0"),
      MakeStep(37, 100, "0", 42),
  });
  const ComparisonResult cmp_tied = CompareTrace(tied_valid, true, false);
  CHECK_EQ(cmp_tied.faulty_verdict, Verdict::kTargetReproduced);
  CHECK_EQ(cmp_tied.fixed_verdict, Verdict::kClean);
  CHECK_TRUE(cmp_tied.first_divergence.has_value() &&
             cmp_tied.first_divergence->event_id == 341ULL);

  const Trace tied_invalid = MakeRetryTrace({
      MakeStep(10, 100, "0", 42),
      MakeRestart(20, 100, "0"),
      MakeSave(30, 100, "0"),
  });
  CHECK_EQ(RunPolicy(tied_invalid, Policy::kFaulty).verdict, Verdict::kInvalidHistory);
}

void TestCleanDivergenceGenerateDeterminismRoundTripAndLimits() {
  // Divergence without violation when higher cmd follows faulty RESTART (DESIGN.md A5).
  const Trace resync = MakeRetryTrace({
      MakeStep(37, 37, "0", 42),
      MakeSave(168, 168, "0"),
      MakeRestart(341, 341, "0"),
      MakeStep(400, 400, "0", 43),
  });
  const ComparisonResult cmp_resync = CompareTrace(resync, true, false);
  CHECK_EQ(cmp_resync.faulty_verdict, Verdict::kClean);
  CHECK_EQ(cmp_resync.fixed_verdict, Verdict::kClean);
  CHECK_TRUE(cmp_resync.first_divergence.has_value() &&
             cmp_resync.first_divergence->event_id == 341ULL);
  CHECK_FALSE(cmp_resync.first_violation.has_value());

  // GenerateTrace determinism across calls.
  const GenerateResult g1 = GenerateTrace(Model::kRetry, 17ULL, 512ULL);
  const GenerateResult g2 = GenerateTrace(Model::kRetry, 17ULL, 512ULL);
  CHECK_EQ(g1.verdict, Verdict::kClean);
  CHECK_EQ(g2.verdict, Verdict::kClean);
  CHECK_TRUE(g1.trace.has_value() && g2.trace.has_value());
  if (g1.trace.has_value() && g2.trace.has_value()) {
    const std::string s1 = SerializeTraceJsonl(*g1.trace);
    const std::string s2 = SerializeTraceJsonl(*g2.trace);
    CHECK_EQ(s1, s2);
    CHECK_EQ(g1.trace->events.size(), 512U);

    // Serialize -> Parse -> Replay round-trip preserves exact verdict & FailureKey.
    const ParseResult p = ParseTraceJsonl(s1);
    CHECK_EQ(p.verdict, Verdict::kClean);
    CHECK_TRUE(p.trace.has_value());
    if (p.trace.has_value()) {
      const ReplayResult r1 = RunPolicy(*g1.trace, Policy::kFaulty);
      const ReplayResult r2 = RunPolicy(*p.trace, Policy::kFaulty);
      CHECK_EQ(r1.verdict, Verdict::kTargetReproduced);
      CHECK_EQ(r2.verdict, Verdict::kTargetReproduced);
      CHECK_TRUE(r1.failure_key == r2.failure_key);
      CHECK_EQ(RunPolicy(*p.trace, Policy::kFixed).verdict, Verdict::kClean);
    }
  }

  // max_actors resource limit.
  const Trace three_actors = MakeRetryTrace({
      MakeStep(1, 1, "a", 1),
      MakeStep(2, 2, "b", 1),
      MakeStep(3, 3, "c", 1),
  });
  ReplayOptions lim_opts;
  lim_opts.policy = Policy::kFaulty;
  lim_opts.max_actors = 2U;
  const ReplayResult lim_res = ReplayTrace(three_actors, lim_opts);
  CHECK_EQ(lim_res.verdict, Verdict::kResourceExhaustion);
  CHECK_EQ(lim_res.diagnostic.code, std::string("max_actors_exceeded"));

  // >2^53 command_id and UINT64_MAX event_id/tick replay cleanly without precision loss.
  constexpr std::uint64_t kU64Max = std::numeric_limits<std::uint64_t>::max();
  constexpr std::int64_t kI64Max = std::numeric_limits<std::int64_t>::max();
  const Trace big = MakeRetryTrace({
      MakeStep(9007199254740993ULL, 1ULL, "0", kI64Max),
      MakeSave(9007199254740994ULL, 2ULL, "0"),
      MakeRestart(9007199254740995ULL, 3ULL, "0"),
      MakeStep(kU64Max, kU64Max, "0", kI64Max),
  });
  const ReplayResult big_r = RunPolicy(big, Policy::kFaulty);
  CHECK_EQ(big_r.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(big_r.failure_key.has_value());
  if (big_r.failure_key.has_value()) {
    CHECK_EQ(big_r.failure_key->trigger_event_id, kU64Max);
    CHECK_EQ(big_r.failure_key->command_id, kI64Max);
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("golden_sequence_and_positions", TestGoldenSequenceAndPositions);
  RunTest("single_deletions_and_all_16_subsequences", TestSingleDeletionsAndAll16Subsequences);
  RunTest("repeated_save_save_before_step_and_reusable_checkpoint",
          TestRepeatedSaveSaveBeforeStepAndReusableCheckpoint);
  RunTest("invalid_command_and_checkpoint_histories", TestInvalidCommandAndCheckpointHistories);
  RunTest("interrupted_write_and_drop_faults", TestInterruptedWriteAndDropFaults);
  RunTest("validate_full_history_semantics", TestValidateFullHistorySemantics);
  RunTest("shifted_ids_noise_competing_failure_and_equal_tick",
          TestShiftedIdsNoiseCompetingFailureAndEqualTick);
  RunTest("clean_divergence_generate_determinism_roundtrip_and_limits",
          TestCleanDivergenceGenerateDeterminismRoundTripAndLimits);
  return replayfold::test::SummarizeAndExitCode("test_case_a");
}
