#include "test_harness.hpp"

#include "replayfold/engine.hpp"
#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"
#include "scheduler.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using replayfold::Action;
using replayfold::CheckSimulatedQueueLimit;
using replayfold::CompareTrace;
using replayfold::ComparisonResult;
using replayfold::Diagnostic;
using replayfold::Event;
using replayfold::EventId;
using replayfold::FaultKind;
using replayfold::GenerateDispatchTrace;
using replayfold::GenerateResult;
using replayfold::GenerateWithProfile;
using replayfold::Model;
using replayfold::ParseResult;
using replayfold::ParseTraceJsonl;
using replayfold::Policy;
using replayfold::ReplayOptions;
using replayfold::ReplayResult;
using replayfold::ReplayTrace;
using replayfold::SerializeTraceJsonl;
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

Trace MakeTrace(Model model, std::vector<Event> events, std::size_t queue_limit = 4096U,
                bool ordered = false) {
  Trace t;
  t.header.model = model;
  t.header.seed = 17ULL;
  t.header.event_count = events.size();
  t.header.queue_limit = queue_limit;
  t.header.ordered = ordered;
  t.events = std::move(events);
  return t;
}

ReplayResult Run(const Trace& trace, Policy policy, std::size_t queue_limit = 4096U) {
  ReplayOptions opts;
  opts.policy = policy;
  opts.queue_limit = queue_limit;
  opts.record_frames = true;
  return ReplayTrace(trace, opts);
}

void TestRestartFaultFamily() {
  // Positive: faulty RESTART drops last_cmd_id -> retry moves again.
  const Trace with_restart = MakeTrace(Model::kRetry, {
                                                          MakeStep(1ULL, 10ULL, "0", 42LL),
                                                          MakeSave(2ULL, 20ULL, "0"),
                                                          MakeRestart(3ULL, 30ULL, "0"),
                                                          MakeStep(4ULL, 40ULL, "0", 42LL),
                                                      });
  CHECK_EQ(Run(with_restart, Policy::kFaulty).verdict, Verdict::kTargetReproduced);
  CHECK_EQ(Run(with_restart, Policy::kFixed).verdict, Verdict::kClean);

  // Clean no-fault control: no RESTART.
  const Trace no_restart = MakeTrace(Model::kRetry, {
                                                        MakeStep(1ULL, 10ULL, "0", 42LL),
                                                        MakeSave(2ULL, 20ULL, "0"),
                                                        MakeStep(4ULL, 40ULL, "0", 42LL),
                                                    });
  CHECK_EQ(Run(no_restart, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(no_restart, Policy::kFixed).verdict, Verdict::kClean);
  CHECK_FALSE(CompareTrace(no_restart, true, false).first_divergence.has_value());

  // Clean profile across multiple seeds for both models.
  for (const std::uint64_t seed : {1ULL, 7ULL, 17ULL, 42ULL, 99ULL}) {
    const GenerateResult gr = GenerateWithProfile(Model::kRetry, seed, 64ULL, 0U, "clean");
    CHECK_EQ(gr.verdict, Verdict::kClean);
    CHECK_TRUE(gr.trace.has_value());
    if (gr.trace.has_value()) {
      CHECK_EQ(Run(*gr.trace, Policy::kFaulty).verdict, Verdict::kClean);
      CHECK_EQ(Run(*gr.trace, Policy::kFixed).verdict, Verdict::kClean);
    }
    const GenerateResult gd = GenerateWithProfile(Model::kDispatch, seed, 64ULL, 8U, "clean");
    CHECK_EQ(gd.verdict, Verdict::kClean);
    CHECK_TRUE(gd.trace.has_value());
    if (gd.trace.has_value()) {
      CHECK_EQ(Run(*gd.trace, Policy::kFaulty).verdict, Verdict::kClean);
      CHECK_EQ(Run(*gd.trace, Policy::kFixed).verdict, Verdict::kClean);
    }
  }
}

void TestDelayFaultFamily() {
  // Positive: delayed REDELIVER (emit_tick=2 < tick=4) delivers stale release after reacquire.
  const Trace delayed_stale =
      MakeTrace(Model::kDispatch,
                {
                    MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                    MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
                    MakeRequest(3ULL, 3ULL, "A", "X", 12LL),
                    MakeRedeliver(4ULL, 4ULL, "A", 2ULL, /*emit_tick=*/2ULL),
                    MakeRequest(5ULL, 5ULL, "B", "X", 21LL),
                },
                /*queue_limit=*/1U, /*ordered=*/true);

  const std::string jsonl = SerializeTraceJsonl(delayed_stale);
  CHECK_TRUE(jsonl.find(R"("emit_tick":"2")") != std::string::npos);
  const ParseResult parsed = ParseTraceJsonl(jsonl);
  CHECK_EQ(parsed.verdict, Verdict::kClean);
  CHECK_TRUE(parsed.trace.has_value());
  if (parsed.trace.has_value()) {
    CHECK_EQ(Run(*parsed.trace, Policy::kFaulty).verdict, Verdict::kTargetReproduced);
    CHECK_EQ(Run(*parsed.trace, Policy::kFixed).verdict, Verdict::kClean);
  }

  // Clean control: delayed safe REDELIVER to free bay causes no divergence or violation.
  const Trace delayed_safe =
      MakeTrace(Model::kDispatch,
                {
                    MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                    MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
                    MakeRedeliver(3ULL, 10ULL, "A", 2ULL, /*emit_tick=*/2ULL),
                },
                /*queue_limit=*/1U, /*ordered=*/true);
  CHECK_EQ(Run(delayed_safe, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(delayed_safe, Policy::kFixed).verdict, Verdict::kClean);
  CHECK_FALSE(CompareTrace(delayed_safe, true, false).first_divergence.has_value());

  // Clean control: emit_tick == tick (zero delay) on retry trace.
  const Trace zero_delay = MakeTrace(Model::kRetry,
                                     {
                                         MakeStep(1ULL, 5ULL, "0", 1LL, FaultKind::kNone, 5ULL),
                                         MakeStep(2ULL, 6ULL, "0", 2LL, FaultKind::kNone, 6ULL),
                                     },
                                     /*queue_limit=*/1U, /*ordered=*/true);
  CHECK_EQ(Run(zero_delay, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(zero_delay, Policy::kFixed).verdict, Verdict::kClean);
}

void TestDuplicationFaultFamily() {
  // Duplicate STEP (distinct event_id) after RESTART: positive under faulty, negative under fixed.
  const Trace dup_step_faulty =
      MakeTrace(Model::kRetry, {
                                   MakeStep(1ULL, 10ULL, "0", 42LL),  // initial step
                                   MakeSave(2ULL, 20ULL, "0"),        // checkpoint saved
                                   MakeRestart(3ULL, 30ULL, "0"),     // actor restart
                                   MakeStep(4ULL, 40ULL, "0", 42LL),  // first duplicate
                                   MakeStep(5ULL, 50ULL, "0", 42LL),  // second duplicate record
                               });
  const ReplayResult r_df = Run(dup_step_faulty, Policy::kFaulty);
  CHECK_EQ(r_df.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(r_df.failure_key.has_value() && r_df.failure_key->trigger_event_id == 4ULL);
  CHECK_EQ(Run(dup_step_faulty, Policy::kFixed).verdict, Verdict::kClean);

  // Clean control: duplicate STEP without restart is idempotent under both policies.
  const Trace dup_step_clean = MakeTrace(Model::kRetry, {
                                                            MakeStep(1ULL, 10ULL, "0", 42LL),
                                                            MakeStep(2ULL, 20ULL, "0", 42LL),
                                                            MakeStep(3ULL, 30ULL, "0", 42LL),
                                                        });
  CHECK_EQ(Run(dup_step_clean, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(dup_step_clean, Policy::kFixed).verdict, Verdict::kClean);

  // Duplicate REDELIVER (two distinct event_ids referencing same release 2).
  const Trace single_redel =
      MakeTrace(Model::kDispatch, {
                                      MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                                      MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
                                      MakeRequest(3ULL, 3ULL, "A", "X", 12LL),
                                      MakeRedeliver(4ULL, 4ULL, "A", 2ULL),
                                      MakeRequest(6ULL, 6ULL, "B", "X", 21LL),
                                  });
  const Trace dup_redel = MakeTrace(Model::kDispatch, {
                                                          MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                                                          MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
                                                          MakeRequest(3ULL, 3ULL, "A", "X", 12LL),
                                                          MakeRedeliver(4ULL, 4ULL, "A", 2ULL),
                                                          MakeRedeliver(5ULL, 5ULL, "A", 2ULL),
                                                          MakeRequest(6ULL, 6ULL, "B", "X", 21LL),
                                                      });
  const ReplayResult r_single = Run(single_redel, Policy::kFaulty);
  const ReplayResult r_dup = Run(dup_redel, Policy::kFaulty);
  CHECK_EQ(r_single.verdict, Verdict::kTargetReproduced);
  CHECK_EQ(r_dup.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(r_single.failure_key == r_dup.failure_key);
  CHECK_EQ(Run(dup_redel, Policy::kFixed).verdict, Verdict::kClean);

  // Clean control: duplicate REDELIVER when bay is free.
  const Trace dup_redel_clean =
      MakeTrace(Model::kDispatch, {
                                      MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                                      MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
                                      MakeRedeliver(3ULL, 3ULL, "A", 2ULL),
                                      MakeRedeliver(4ULL, 4ULL, "A", 2ULL),
                                  });
  CHECK_EQ(Run(dup_redel_clean, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(dup_redel_clean, Policy::kFixed).verdict, Verdict::kClean);
}

void TestOutOfOrderAndEqualTickNumericOrdering() {
  // Lexicographic trap: "10" < "2", numeric order is 2 < 10.
  const std::string retry_unordered_jsonl =
      "{\"record_type\":\"header\",\"format\":\"replayfold.trace\",\"schema_version\":1,"
      "\"model\":\"retry\",\"seed\":\"17\",\"event_count\":4,\"ordered\":false}\n"
      "{\"record_type\":\"event\",\"event_id\":\"12\",\"tick\":\"100\",\"actor\":\"0\","
      "\"action\":\"STEP\",\"payload\":{\"command_id\":\"42\"}}\n"
      "{\"record_type\":\"event\",\"event_id\":\"11\",\"tick\":\"100\",\"actor\":\"0\","
      "\"action\":\"RESTART\",\"payload\":{}}\n"
      "{\"record_type\":\"event\",\"event_id\":\"10\",\"tick\":\"100\",\"actor\":\"0\","
      "\"action\":\"SAVE\",\"payload\":{}}\n"
      "{\"record_type\":\"event\",\"event_id\":\"2\",\"tick\":\"100\",\"actor\":\"0\","
      "\"action\":\"STEP\",\"payload\":{\"command_id\":\"42\"}}\n";
  const ParseResult pr = ParseTraceJsonl(retry_unordered_jsonl);
  CHECK_EQ(pr.verdict, Verdict::kClean);
  CHECK_TRUE(pr.trace.has_value());
  if (pr.trace.has_value()) {
    const ComparisonResult cmp = CompareTrace(*pr.trace, true, false);
    CHECK_EQ(cmp.faulty_verdict, Verdict::kTargetReproduced);
    CHECK_EQ(cmp.fixed_verdict, Verdict::kClean);
    CHECK_TRUE(cmp.first_divergence.has_value() && cmp.first_divergence->event_id == 11ULL);
    CHECK_TRUE(cmp.first_violation.has_value() && cmp.first_violation->event_id == 12ULL);
  }

  // Negative order trap: id=2 RESTART before id=10 SAVE at same tick -> invalid_history.
  const Trace retry_bad_tie = MakeTrace(Model::kRetry, {
                                                           MakeSave(10ULL, 100ULL, "0"),
                                                           MakeRestart(2ULL, 100ULL, "0"),
                                                       });
  const ReplayResult r_tie = Run(retry_bad_tie, Policy::kFaulty);
  CHECK_EQ(r_tie.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(r_tie.diagnostic.code, std::string("restart_without_checkpoint"));

  // Out-of-order Case B with equal ticks and "9" vs "10" numeric tie-break.
  const std::string disp_unordered_jsonl =
      "{\"record_type\":\"header\",\"format\":\"replayfold.trace\",\"schema_version\":1,"
      "\"model\":\"dispatch\",\"seed\":\"17\",\"event_count\":5,\"ordered\":false}\n"
      "{\"record_type\":\"event\",\"event_id\":\"12\",\"tick\":\"50\",\"actor\":\"B\","
      "\"action\":\"REQUEST\",\"payload\":{\"bay\":\"X\",\"reservation_id\":\"21\"}}\n"
      "{\"record_type\":\"event\",\"event_id\":\"11\",\"tick\":\"50\",\"actor\":\"A\","
      "\"action\":\"REDELIVER\",\"payload\":{},\"causal_ref\":\"9\"}\n"
      "{\"record_type\":\"event\",\"event_id\":\"10\",\"tick\":\"50\",\"actor\":\"A\","
      "\"action\":\"REQUEST\",\"payload\":{\"bay\":\"X\",\"reservation_id\":\"12\"}}\n"
      "{\"record_type\":\"event\",\"event_id\":\"9\",\"tick\":\"50\",\"actor\":\"A\","
      "\"action\":\"RELEASE\",\"payload\":{\"bay\":\"X\",\"reservation_id\":\"11\"}}\n"
      "{\"record_type\":\"event\",\"event_id\":\"2\",\"tick\":\"50\",\"actor\":\"A\","
      "\"action\":\"REQUEST\",\"payload\":{\"bay\":\"X\",\"reservation_id\":\"11\"}}\n";
  const ParseResult pd = ParseTraceJsonl(disp_unordered_jsonl);
  CHECK_EQ(pd.verdict, Verdict::kClean);
  CHECK_TRUE(pd.trace.has_value());
  if (pd.trace.has_value()) {
    const ComparisonResult cmp = CompareTrace(*pd.trace, true, false);
    CHECK_EQ(cmp.faulty_verdict, Verdict::kTargetReproduced);
    CHECK_EQ(cmp.fixed_verdict, Verdict::kClean);
    CHECK_TRUE(cmp.first_divergence.has_value() && cmp.first_divergence->event_id == 11ULL);
    CHECK_TRUE(cmp.first_violation.has_value() && cmp.first_violation->event_id == 12ULL);
  }

  // Clean control: equal-tick contending requests, lower numeric ID wins, higher denied.
  const Trace tie_clean = MakeTrace(Model::kDispatch, {
                                                          MakeRequest(10ULL, 50ULL, "B", "X", 2LL),
                                                          MakeRequest(2ULL, 50ULL, "A", "X", 1LL),
                                                      });
  const ComparisonResult cmp_tc = CompareTrace(tie_clean, true, false);
  CHECK_EQ(cmp_tc.faulty_verdict, Verdict::kClean);
  CHECK_EQ(cmp_tc.fixed_verdict, Verdict::kClean);
  CHECK_EQ(cmp_tc.frames.size(), 2U);
  if (cmp_tc.frames.size() == 2U) {
    CHECK_EQ(cmp_tc.frames[0].event.event_id, 2ULL);
    CHECK_EQ(cmp_tc.frames[0].faulty.outcome, std::string("granted"));
    CHECK_EQ(cmp_tc.frames[1].event.event_id, 10ULL);
    CHECK_EQ(cmp_tc.frames[1].faulty.outcome, std::string("denied"));
  }
}

void TestDropAndOutageFaultFamily() {
  // STEP drop (generated profile): dropped cmd 11 leaves cmd 10 as latest -> retry 10 fails.
  const GenerateResult gr_drop = GenerateWithProfile(Model::kRetry, 17ULL, 32ULL, 0U, "drop");
  CHECK_EQ(gr_drop.verdict, Verdict::kClean);
  CHECK_TRUE(gr_drop.trace.has_value());
  if (gr_drop.trace.has_value()) {
    CHECK_EQ(Run(*gr_drop.trace, Policy::kFaulty).verdict, Verdict::kTargetReproduced);
    CHECK_EQ(Run(*gr_drop.trace, Policy::kFixed).verdict, Verdict::kClean);
  }

  // Clean control: dropped retry STEP prevents violation even under faulty.
  const Trace drop_retry =
      MakeTrace(Model::kRetry, {
                                   MakeStep(1ULL, 10ULL, "0", 42LL),
                                   MakeSave(2ULL, 20ULL, "0"),
                                   MakeRestart(3ULL, 30ULL, "0"),
                                   MakeStep(4ULL, 40ULL, "0", 42LL, FaultKind::kDrop),
                               });
  CHECK_EQ(Run(drop_retry, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(drop_retry, Policy::kFixed).verdict, Verdict::kClean);

  // SAVE drop: negative (no checkpoint created -> restart_without_checkpoint) + clean control.
  const ReplayResult drop_save_inv = Run(MakeTrace(Model::kRetry,
                                                   {
                                                       MakeStep(1ULL, 10ULL, "0", 42LL),
                                                       MakeSave(2ULL, 20ULL, "0", FaultKind::kDrop),
                                                       MakeRestart(3ULL, 30ULL, "0"),
                                                   }),
                                         Policy::kFaulty);
  CHECK_EQ(drop_save_inv.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(drop_save_inv.diagnostic.code, std::string("restart_without_checkpoint"));

  const Trace drop_save_preserves =
      MakeTrace(Model::kRetry, {
                                   MakeStep(1ULL, 10ULL, "0", 42LL),
                                   MakeSave(2ULL, 20ULL, "0"),
                                   MakeSave(3ULL, 30ULL, "0", FaultKind::kDrop),
                                   MakeRestart(4ULL, 40ULL, "0"),
                                   MakeStep(5ULL, 50ULL, "0", 42LL),
                               });
  CHECK_EQ(Run(drop_save_preserves, Policy::kFaulty).verdict, Verdict::kTargetReproduced);
  CHECK_EQ(Run(drop_save_preserves, Policy::kFixed).verdict, Verdict::kClean);

  // RESTART drop: clean control (dropped RESTART avoids losing last_cmd_id).
  const Trace drop_restart =
      MakeTrace(Model::kRetry, {
                                   MakeStep(1ULL, 10ULL, "0", 42LL),
                                   MakeSave(2ULL, 20ULL, "0"),
                                   MakeRestart(3ULL, 30ULL, "0", FaultKind::kDrop),
                                   MakeStep(4ULL, 40ULL, "0", 42LL),
                               });
  CHECK_EQ(Run(drop_restart, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(drop_restart, Policy::kFixed).verdict, Verdict::kClean);

  // RELEASE drop (Case B profile + direct test + REDELIVER of dropped release).
  const GenerateResult gd_drop = GenerateWithProfile(Model::kDispatch, 17ULL, 32ULL, 8U, "drop");
  CHECK_EQ(gd_drop.verdict, Verdict::kClean);
  CHECK_TRUE(gd_drop.trace.has_value());
  if (gd_drop.trace.has_value()) {
    CHECK_EQ(Run(*gd_drop.trace, Policy::kFaulty).verdict, Verdict::kClean);
    CHECK_EQ(Run(*gd_drop.trace, Policy::kFixed).verdict, Verdict::kClean);
  }

  const ReplayResult redeliver_dropped =
      Run(MakeTrace(Model::kDispatch,
                    {
                        MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                        MakeRelease(2ULL, 2ULL, "A", "X", 11LL, FaultKind::kDrop),
                        MakeRedeliver(3ULL, 3ULL, "A", 2ULL),
                    }),
          Policy::kFaulty);
  CHECK_EQ(redeliver_dropped.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(redeliver_dropped.diagnostic.code, std::string("dropped_release_reference"));

  // Contrast: same Case B trace without drop grants B cleanly.
  const Trace rel_ok = MakeTrace(Model::kDispatch, {
                                                       MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                                                       MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
                                                       MakeRequest(3ULL, 3ULL, "B", "X", 21LL),
                                                   });
  const ComparisonResult cmp_ok = CompareTrace(rel_ok, true, false);
  CHECK_EQ(cmp_ok.faulty_verdict, Verdict::kClean);
  CHECK_EQ(cmp_ok.frames[2].faulty.outcome, std::string("granted"));

  // Bounded outage (multiple consecutive drops) followed by legal recovery.
  const Trace outage =
      MakeTrace(Model::kRetry, {
                                   MakeStep(1ULL, 10ULL, "0", 1LL),
                                   MakeStep(2ULL, 20ULL, "0", 2LL, FaultKind::kDrop),
                                   MakeSave(3ULL, 30ULL, "0", FaultKind::kDrop),
                                   MakeRestart(4ULL, 40ULL, "0", FaultKind::kDrop),
                                   MakeStep(5ULL, 50ULL, "0", 3LL),
                               });
  CHECK_EQ(Run(outage, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(outage, Policy::kFixed).verdict, Verdict::kClean);
}

void TestInterruptedSnapshotWriteFaultFamily() {
  // Generated interrupted profile (retry).
  const GenerateResult gi = GenerateWithProfile(Model::kRetry, 17ULL, 32ULL, 0U, "interrupted");
  CHECK_EQ(gi.verdict, Verdict::kClean);
  CHECK_TRUE(gi.trace.has_value());
  if (gi.trace.has_value()) {
    CHECK_EQ(Run(*gi.trace, Policy::kFaulty).verdict, Verdict::kTargetReproduced);
    CHECK_EQ(Run(*gi.trace, Policy::kFixed).verdict, Verdict::kClean);
  }

  // Dispatch does not support interrupted profile.
  const GenerateResult gi_disp =
      GenerateWithProfile(Model::kDispatch, 17ULL, 16ULL, 4U, "interrupted");
  CHECK_EQ(gi_disp.verdict, Verdict::kMalformedInput);
  CHECK_EQ(gi_disp.error.code, std::string("profile_model_mismatch"));

  // Prior complete checkpoint remains usable after interrupted_write.
  const Trace iw_ok =
      MakeTrace(Model::kRetry, {
                                   MakeStep(1ULL, 10ULL, "0", 42LL),
                                   MakeSave(2ULL, 20ULL, "0"),
                                   MakeSave(3ULL, 30ULL, "0", FaultKind::kInterruptedWrite),
                                   MakeRestart(4ULL, 40ULL, "0"),
                                   MakeStep(5ULL, 50ULL, "0", 42LL),
                               });
  CHECK_EQ(Run(iw_ok, Policy::kFaulty).verdict, Verdict::kTargetReproduced);
  CHECK_EQ(Run(iw_ok, Policy::kFixed).verdict, Verdict::kClean);

  // Clean control: interrupted_write without RESTART, or followed by strictly higher command.
  const Trace iw_no_restart =
      MakeTrace(Model::kRetry, {
                                   MakeStep(1ULL, 10ULL, "0", 42LL),
                                   MakeSave(2ULL, 20ULL, "0", FaultKind::kInterruptedWrite),
                                   MakeStep(3ULL, 30ULL, "0", 43LL),
                               });
  CHECK_EQ(Run(iw_no_restart, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(iw_no_restart, Policy::kFixed).verdict, Verdict::kClean);

  // Negative controls: no prior checkpoint; prior stale checkpoint stays stale.
  const ReplayResult iw_none =
      Run(MakeTrace(Model::kRetry,
                    {
                        MakeSave(1ULL, 10ULL, "0", FaultKind::kInterruptedWrite),
                        MakeRestart(2ULL, 20ULL, "0"),
                    }),
          Policy::kFaulty);
  CHECK_EQ(iw_none.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(iw_none.diagnostic.code, std::string("restart_without_checkpoint"));

  const ReplayResult iw_stale =
      Run(MakeTrace(Model::kRetry,
                    {
                        MakeStep(1ULL, 10ULL, "0", 10LL),
                        MakeSave(2ULL, 20ULL, "0"),
                        MakeStep(3ULL, 30ULL, "0", 11LL),
                        MakeSave(4ULL, 40ULL, "0", FaultKind::kInterruptedWrite),
                        MakeRestart(5ULL, 50ULL, "0"),
                    }),
          Policy::kFixed);
  CHECK_EQ(iw_stale.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(iw_stale.diagnostic.code, std::string("stale_checkpoint"));
}

void TestSimulatedQueueLimitOverflow() {
  // Exact boundary: in_flight == 2 with queue_limit == 2 -> clean (retry & dispatch).
  const Trace retry_at_limit =
      MakeTrace(Model::kRetry,
                {
                    MakeStep(1ULL, 10ULL, "0", 1LL, FaultKind::kNone, 1ULL),
                    MakeStep(2ULL, 11ULL, "0", 2LL, FaultKind::kNone, 1ULL),
                },
                /*queue_limit=*/2U, /*ordered=*/true);
  CHECK_EQ(Run(retry_at_limit, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(retry_at_limit, Policy::kFixed).verdict, Verdict::kClean);

  const Trace disp_at_limit = MakeTrace(Model::kDispatch,
                                        {
                                            MakeRequest(1ULL, 10ULL, "A", "X", 1LL, 1ULL),
                                            MakeRequest(2ULL, 11ULL, "A", "Y", 2LL, 1ULL),
                                        },
                                        /*queue_limit=*/2U, /*ordered=*/true);
  CHECK_EQ(Run(disp_at_limit, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(Run(disp_at_limit, Policy::kFixed).verdict, Verdict::kClean);

  // Half-open interval [1, 5) and [5, 10) with queue_limit == 1 -> clean (deliver before admit).
  const Trace half_open = MakeTrace(Model::kRetry,
                                    {
                                        MakeStep(1ULL, 5ULL, "0", 1LL, FaultKind::kNone, 1ULL),
                                        MakeStep(2ULL, 10ULL, "0", 2LL, FaultKind::kNone, 5ULL),
                                    },
                                    /*queue_limit=*/1U, /*ordered=*/true);
  CHECK_EQ(Run(half_open, Policy::kFaulty).verdict, Verdict::kClean);

  // Overflow by 1: in_flight == 3 with queue_limit == 2 -> kResourceExhaustion.
  const Trace retry_over = MakeTrace(Model::kRetry,
                                     {
                                         MakeStep(1ULL, 10ULL, "0", 1LL, FaultKind::kNone, 1ULL),
                                         MakeStep(2ULL, 11ULL, "0", 2LL, FaultKind::kNone, 1ULL),
                                         MakeStep(3ULL, 12ULL, "0", 3LL, FaultKind::kNone, 1ULL),
                                     },
                                     /*queue_limit=*/2U, /*ordered=*/true);
  const ReplayResult ro_f = Run(retry_over, Policy::kFaulty);
  CHECK_EQ(ro_f.verdict, Verdict::kResourceExhaustion);
  CHECK_EQ(ro_f.diagnostic.code, std::string("simulated_queue_overflow"));
  CHECK_EQ(Run(retry_over, Policy::kFixed).verdict, Verdict::kResourceExhaustion);

  // ReplayOptions::queue_limit stricter than header queue_limit overrides effectively.
  const ReplayResult opt_stricter = Run(retry_at_limit, Policy::kFaulty, /*queue_limit=*/1U);
  CHECK_EQ(opt_stricter.verdict, Verdict::kResourceExhaustion);
  CHECK_EQ(opt_stricter.diagnostic.code, std::string("simulated_queue_overflow"));

  // Overflow profile for both retry and dispatch.
  for (const Model m : {Model::kRetry, Model::kDispatch}) {
    const GenerateResult gov = GenerateWithProfile(m, 17ULL, 5ULL, 2U, "overflow");
    CHECK_EQ(gov.verdict, Verdict::kClean);
    CHECK_TRUE(gov.trace.has_value());
    if (gov.trace.has_value()) {
      CHECK_EQ(gov.trace->header.queue_limit, 2U);
      const ReplayResult rr = Run(*gov.trace, Policy::kFaulty);
      CHECK_EQ(rr.verdict, Verdict::kResourceExhaustion);
      CHECK_EQ(rr.diagnostic.code, std::string("simulated_queue_overflow"));
      CHECK_EQ(Run(*gov.trace, Policy::kFixed).verdict, Verdict::kResourceExhaustion);
    }
  }

  // Huge tick span [0, UINT64_MAX) allocates O(delayed events), not O(tick span).
  Diagnostic diag;
  const std::vector<Event> huge_span = {
      MakeStep(1ULL, std::numeric_limits<std::uint64_t>::max(), "0", 1LL, FaultKind::kNone, 0ULL),
  };
  CHECK_EQ(CheckSimulatedQueueLimit(huge_span, 4096U, diag), Verdict::kClean);
}

void TestGeneratorReviewRegressions() {
  // Regression: dropped RESTART must not clear restarted_since_step in retry clean profile.
  ReplayOptions faulty_opts;
  faulty_opts.policy = Policy::kFaulty;
  faulty_opts.record_frames = false;
  for (std::uint64_t seed = 1ULL; seed <= 50ULL; ++seed) {
    const GenerateResult gr = GenerateWithProfile(Model::kRetry, seed, 2000ULL, 0U, "clean");
    CHECK_EQ(gr.verdict, Verdict::kClean);
    CHECK_TRUE(gr.trace.has_value());
    if (gr.trace.has_value()) {
      CHECK_EQ(ReplayTrace(*gr.trace, faulty_opts).verdict, Verdict::kClean);
    }
  }

  // Regression: REDELIVER noise slots must not starve rr_index coverage of all 100 rovers.
  for (const std::uint64_t seed : {1ULL, 7ULL, 17ULL, 42ULL, 99ULL, 123ULL, 256ULL, 1337ULL}) {
    const GenerateResult gd = GenerateDispatchTrace(seed, 500ULL, 100U);
    CHECK_EQ(gd.verdict, Verdict::kClean);
    CHECK_TRUE(gd.trace.has_value());
    if (gd.trace.has_value()) {
      CHECK_EQ(gd.trace->events.size(), 500U);
      std::set<std::string> actors;
      for (const Event& ev : gd.trace->events) {
        actors.insert(ev.actor);
      }
      CHECK_EQ(actors.size(), 100U);
    }
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("restart_fault_family", TestRestartFaultFamily);
  RunTest("delay_fault_family", TestDelayFaultFamily);
  RunTest("duplication_fault_family", TestDuplicationFaultFamily);
  RunTest("out_of_order_and_equal_tick_numeric_ordering",
          TestOutOfOrderAndEqualTickNumericOrdering);
  RunTest("drop_and_outage_fault_family", TestDropAndOutageFaultFamily);
  RunTest("interrupted_snapshot_write_fault_family", TestInterruptedSnapshotWriteFaultFamily);
  RunTest("simulated_queue_limit_overflow", TestSimulatedQueueLimitOverflow);
  RunTest("generator_review_regressions", TestGeneratorReviewRegressions);
  return replayfold::test::SummarizeAndExitCode("test_faults");
}
