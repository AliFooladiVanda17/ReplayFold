#include "test_harness.hpp"

#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/monitor.hpp"

#include <cstdint>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::ActorId;
using replayfold::CheckCpgReaderWithMonitor;
using replayfold::CheckFoldedTraceWithMonitor;
using replayfold::CheckTraceWithMonitor;
using replayfold::ClockTag;
using replayfold::ComputeMonitorSpecHash;
using replayfold::CpgEvent;
using replayfold::CpgEventKind;
using replayfold::CpgGapMetadata;
using replayfold::CpgStreamReader;
using replayfold::CpgStreamWriter;
using replayfold::CpgWriterOptions;
using replayfold::Diagnostic;
using replayfold::DigestEqual;
using replayfold::DropReason;
using replayfold::EventId;
using replayfold::FoldedTrace;
using replayfold::FoldMode;
using replayfold::FoldOptions;
using replayfold::MonitorEngine;
using replayfold::MonitorLimits;
using replayfold::MonitorOptions;
using replayfold::MonitorReport;
using replayfold::MonitorSpec;
using replayfold::MonitorStatus;
using replayfold::ParseMonitorSpecJson;
using replayfold::SerializeMonitorSpecCanonicalJson;
using replayfold::ToString;
using replayfold::Verdict;

std::vector<std::uint8_t> ToBytes(std::string_view s) {
  return std::vector<std::uint8_t>(s.begin(), s.end());
}

CpgEvent MakeEv(EventId id, ActorId actor, std::uint64_t seq, std::string_view op,
                std::string_view state = "", std::string_view input = "",
                std::string_view output = "", std::vector<EventId> deps = {},
                std::uint8_t flags = 0U, CpgEventKind kind = CpgEventKind::kOp) {
  CpgEvent ev;
  ev.event_id = id;
  ev.actor_id = actor;
  ev.seq_in_actor = seq;
  ev.kind = kind;
  ev.event_flags = flags;
  if (!state.empty()) {
    ev.event_flags |= replayfold::kCpgFlagHasStateSnapshot;
    ev.state_snapshot_bytes = ToBytes(state);
  }
  ev.clock_tag = ClockTag::kNone;
  ev.op_descriptor = std::string(op);
  ev.input_bytes = ToBytes(input);
  ev.output_bytes = ToBytes(output);
  ev.causal_deps = std::move(deps);
  return ev;
}

MonitorSpec MustParseSpec(std::string_view json) {
  MonitorSpec spec;
  Diagnostic err;
  const Verdict v = ParseMonitorSpecJson(json, spec, err);
  CHECK_EQ(static_cast<int>(v), static_cast<int>(Verdict::kClean));
  CHECK_TRUE(err.code.empty());
  return spec;
}

void AssertOnlineOfflineFoldedParity(std::span<const CpgEvent> events, const MonitorSpec& spec,
                                     const MonitorOptions& opts, MonitorStatus expected) {
  Diagnostic err;
  // Offline raw
  MonitorReport raw_rep;
  CHECK_EQ(static_cast<int>(CheckTraceWithMonitor(events, spec, opts, raw_rep, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(std::string(ToString(raw_rep.status)), std::string(ToString(expected)));

  // Online FeedEvent
  MonitorEngine engine;
  CHECK_EQ(static_cast<int>(engine.Init(spec, opts, err)), static_cast<int>(Verdict::kClean));
  for (const auto& ev : events) {
    CHECK_EQ(static_cast<int>(engine.FeedEvent(ev, err)), static_cast<int>(Verdict::kClean));
  }
  MonitorReport online_rep;
  CHECK_EQ(static_cast<int>(engine.Finalize(online_rep, err)), static_cast<int>(Verdict::kClean));
  CHECK_EQ(std::string(ToString(online_rep.status)), std::string(ToString(raw_rep.status)));
  CHECK_EQ(online_rep.first_violating_rule_id, raw_rep.first_violating_rule_id);
  CHECK_EQ(online_rep.first_violating_event_id, raw_rep.first_violating_event_id);
  CHECK_EQ(online_rep.saw_gap, raw_rep.saw_gap);
  CHECK_EQ(online_rep.saw_truncation, raw_rep.saw_truncation);

  // Offline folded (RFTF v1)
  FoldOptions fopts;
  fopts.mode = FoldMode::kBitIdentical;
  fopts.limits.block_events = 64U;
  fopts.limits.window_events = 64U;
  FoldedTrace folded;
  CHECK_EQ(static_cast<int>(FoldedTrace::FoldEvents(events, fopts, folded, err)),
           static_cast<int>(Verdict::kClean));
  MonitorReport folded_rep;
  CHECK_EQ(static_cast<int>(CheckFoldedTraceWithMonitor(folded, spec, opts, folded_rep, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(std::string(ToString(folded_rep.status)), std::string(ToString(raw_rep.status)));
  CHECK_EQ(folded_rep.first_violating_rule_id, raw_rep.first_violating_rule_id);
  CHECK_EQ(folded_rep.first_violating_event_id, raw_rep.first_violating_event_id);
}

void TestSpecParsingCanonicalHashAndErrors() {
  const std::string_view j = R"({
    "spec_version": 1,
    "spec_id": "hash_test",
    "rules": [
      {
        "id": "r1",
        "kind": "state_invariant",
        "expr": {"op": "ge", "args": [{"op": "field", "scope": "state", "key": "x"}, {"op": "int", "value": 0}]}
      }
    ]
  })";
  const MonitorSpec s1 = MustParseSpec(j);
  const std::string canon = SerializeMonitorSpecCanonicalJson(s1);
  const MonitorSpec s2 = MustParseSpec(canon);
  CHECK_TRUE(DigestEqual(ComputeMonitorSpecHash(s1), ComputeMonitorSpecHash(s2)));

  // Reject bad version, duplicate rule id, reserved id, duplicate JSON key, unknown key,
  // missing expr, bad op, per_actor on fifo/linearizable, bad linearizable scope, identical ops.
  for (
      std::string_view bad : {
          R"({"spec_version":2,"spec_id":"x","rules":[]})",
          R"({"spec_version":1,"spec_id":"x","spec_id":"y","rules":[]})",
          R"({"spec_version":1,"spec_id":"x","extra_root":1,"rules":[]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"__causal_order__","kind":"always","expr":{"op":"bool","value":true}}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"state_invariant","window_step":5,"expr":{"op":"bool","value":true}}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"state_invariant","expr":{"op":"bool","value":true,"bogus":2}}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"fifo","per_actor":true,"enqueue_op":"e","dequeue_op":"d","value_key":"v"}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"fifo","enqueue_op":"e","dequeue_op":"e","value_key":"v"}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"linearizable","per_actor":true,"write_op":"w","read_op":"r","key":"k","version_key":"v"}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"linearizable","scope":"output","write_op":"w","read_op":"r","key":"k","version_key":"v"}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"linearizable","write_op":"w","read_op":"w","key":"k","version_key":"v"}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"state_invariant","expr":{"op":"bool","value":true}},{"id":"a","kind":"always","expr":{"op":"bool","value":true}}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"state_invariant"}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"a","kind":"unknown_kind"}]})",
      }) {
    MonitorSpec out;
    Diagnostic err;
    CHECK_NE(static_cast<int>(ParseMonitorSpecJson(bad, out, err)),
             static_cast<int>(Verdict::kClean));
  }
}

void TestAllTenRuleKindsAndParity() {
  const MonitorSpec spec = MustParseSpec(R"({
    "spec_version": 1,
    "spec_id": "all_10_rules",
    "rules": [
      {"id":"inv","kind":"state_invariant","expr":{"op":"and","args":[
        {"op":"ge","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]},
        {"op":"le","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":4}]}
      ]}},
      {"id":"ac","kind":"action_contract","op":"deq",
        "pre":{"op":"gt","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]},
        "post":{"op":"ge","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]}
      },
      {"id":"alw","kind":"always","expr":{"op":"not","args":[{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"forbidden"}]}]}},
      {"id":"ev","kind":"eventually_within","window_steps":3,
        "trigger":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"enq"}]},
        "target":{"op":"eq","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]}
      },
      {"id":"snc","kind":"since",
        "p_expr":{"op":"ge","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]},
        "q_expr":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"init"}]},
        "assert_when":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"deq"}]}
      },
      {"id":"prec","kind":"precedes",
        "trigger":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"init"}]},
        "target":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"enq"}]}
      },
      {"id":"mono","kind":"monotonic","scope":"state","key":"ver","strict":true},
      {"id":"cons","kind":"conservation","scope":"state","lhs_keys":["enq_cnt"],"rhs_keys":["deq_cnt","size"],"constant":0,"require_all_keys":true},
      {"id":"fifo","kind":"fifo","enqueue_op":"enq","dequeue_op":"deq","value_key":"item"},
      {"id":"lin","kind":"linearizable","write_op":"put","read_op":"get","key":"k","version_key":"v","value_key":"val"}
    ]
  })");

  std::vector<CpgEvent> ok_trace = {
      MakeEv(1U, 1U, 1U, "init", R"({"size":0,"enq_cnt":0,"deq_cnt":0,"ver":1})"),
      MakeEv(2U, 1U, 2U, "enq", R"({"size":1,"enq_cnt":1,"deq_cnt":0,"ver":2})", R"({"item":"A"})",
             "", {1U}),
      MakeEv(3U, 1U, 3U, "put", R"({"size":1,"enq_cnt":1,"deq_cnt":0,"ver":3})",
             R"({"k":"x","v":1,"val":"v1"})", "", {2U}),
      MakeEv(4U, 2U, 1U, "get", R"({"size":1,"enq_cnt":1,"deq_cnt":0,"ver":4})", "",
             R"({"k":"x","v":1,"val":"v1"})", {3U}),
      MakeEv(5U, 2U, 2U, "deq", R"({"size":0,"enq_cnt":1,"deq_cnt":1,"ver":5})", "",
             R"({"item":"A"})", {2U, 4U}),
  };
  MonitorOptions mopts;
  mopts.enforce_causal_order = true;
  AssertOnlineOfflineFoldedParity(ok_trace, spec, mopts, MonitorStatus::kSatisfied);
}

void TestNegativeControlsAndGapHonesty() {
  MonitorOptions mopts;
  mopts.enforce_causal_order = true;

  // 1. Subtle safety violation (size exceeds cap).
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"nc_inv","rules":[{"id":"bound","kind":"state_invariant","expr":{"op":"le","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":2}]}}]})");
    std::vector<CpgEvent> tr = {
        MakeEv(1U, 1U, 1U, "enq", R"({"size":1})"),
        MakeEv(2U, 1U, 2U, "enq", R"({"size":2})", "", "", {1U}),
        MakeEv(3U, 1U, 3U, "enq", R"({"size":3})", "", "", {2U}),
    };
    AssertOnlineOfflineFoldedParity(tr, spec, mopts, MonitorStatus::kViolated);
  }

  // 2. Reordered causal event and self-loop causal dep.
  {
    const MonitorSpec spec = MustParseSpec(R"({"spec_version":1,"spec_id":"nc_co","rules":[]})");
    std::vector<CpgEvent> reordered = {
        MakeEv(2U, 1U, 2U, "op", "", "", "", {1U}),
        MakeEv(1U, 1U, 1U, "op"),
    };
    AssertOnlineOfflineFoldedParity(reordered, spec, mopts, MonitorStatus::kViolated);

    std::vector<CpgEvent> self_loop = {
        MakeEv(1U, 1U, 1U, "op", "", "", "", {1U}),
    };
    AssertOnlineOfflineFoldedParity(self_loop, spec, mopts, MonitorStatus::kViolated);
  }

  // 3. Stale read & lost update (linearizable).
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"nc_lin","rules":[{"id":"lin","kind":"linearizable","write_op":"put","read_op":"get","key":"k","version_key":"v","value_key":"val"}]})");
    std::vector<CpgEvent> stale = {
        MakeEv(1U, 1U, 1U, "put", "", R"({"k":"x","v":1,"val":"a"})"),
        MakeEv(2U, 1U, 2U, "put", "", R"({"k":"x","v":2,"val":"b"})", "", {1U}),
        MakeEv(3U, 2U, 1U, "get", "", "", R"({"k":"x","v":1,"val":"a"})", {2U}),
    };
    AssertOnlineOfflineFoldedParity(stale, spec, mopts, MonitorStatus::kViolated);

    std::vector<CpgEvent> lost_update = {
        MakeEv(1U, 1U, 1U, "put", "", R"({"k":"x","v":2,"val":"a"})"),
        MakeEv(2U, 2U, 1U, "put", "", R"({"k":"x","v":2,"val":"b"})", "", {1U}),
    };
    AssertOnlineOfflineFoldedParity(lost_update, spec, mopts, MonitorStatus::kViolated);
  }

  // 4. Silent truncation flag must yield inconclusive_due_to_gap (never falsely satisfied).
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"nc_trunc","rules":[{"id":"b","kind":"state_invariant","expr":{"op":"ge","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]}}]})");
    std::vector<CpgEvent> trunc = {
        MakeEv(1U, 1U, 1U, "op", R"({"size":0})"),
        MakeEv(2U, 1U, 2U, "op", "", "", "", {1U},
               replayfold::kCpgFlagHasStateSnapshot | replayfold::kCpgFlagSnapshotTruncated),
    };
    AssertOnlineOfflineFoldedParity(trunc, spec, mopts, MonitorStatus::kInconclusiveDueToGap);
  }

  // 5. Gap discontinuity: must never certify satisfied AND must not falsely violate precedes/fifo.
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"nc_gap","rules":[{"id":"prec","kind":"precedes","trigger":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"enq"}]},"target":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"deq"}]}},{"id":"fifo","kind":"fifo","enqueue_op":"enq","dequeue_op":"deq","value_key":"item"}]})");
    CpgEvent gap = MakeEv(1U, 1U, 2U, "gap", "", "", "", {}, 0U, CpgEventKind::kDiscontinuityGap);
    gap.gap = CpgGapMetadata{1ULL, 1ULL, 2ULL, DropReason::kRingFull};
    std::vector<CpgEvent> after_gap = {
        gap,
        MakeEv(2U, 1U, 3U, "deq", "", "", R"({"item":"dropped_enq"})", {1U}),
    };
    AssertOnlineOfflineFoldedParity(after_gap, spec, mopts, MonitorStatus::kInconclusiveDueToGap);
  }

  // 6. Bounded liveness: unresolved without gap -> violated; with gap -> inconclusive_due_to_gap.
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"nc_live","rules":[{"id":"ev","kind":"eventually_within","window_steps":2,"trigger":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"req"}]},"target":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"ack"}]}}]})");
    std::vector<CpgEvent> no_ack = {
        MakeEv(1U, 1U, 1U, "req"),
        MakeEv(2U, 1U, 2U, "noop", "", "", "", {1U}),
        MakeEv(3U, 1U, 3U, "noop", "", "", "", {2U}),
    };
    AssertOnlineOfflineFoldedParity(no_ack, spec, mopts, MonitorStatus::kViolated);

    CpgEvent gap = MakeEv(2U, 1U, 2U, "gap", "", "", "", {1U}, 0U, CpgEventKind::kDiscontinuityGap);
    gap.gap = CpgGapMetadata{1ULL, 2ULL, 2ULL, DropReason::kRingFull};
    std::vector<CpgEvent> with_gap = {
        MakeEv(1U, 1U, 1U, "req"),
        gap,
        MakeEv(3U, 1U, 3U, "noop", "", "", "", {2U}),
    };
    AssertOnlineOfflineFoldedParity(with_gap, spec, mopts, MonitorStatus::kInconclusiveDueToGap);
  }
}

void TestAuditRegressionCoverage() {
  Diagnostic err;
  MonitorOptions mopts;
  mopts.enforce_causal_order = true;

  // C1: lossy folded RFTF (drop_state_snapshots) must be rejected, never certified satisfied.
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"c1","rules":[{"id":"inv","kind":"state_invariant","expr":{"op":"ge","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]}}]})");
    std::vector<CpgEvent> tr = {MakeEv(1U, 1U, 1U, "op", R"({"size":-5})")};
    FoldOptions fopts;
    fopts.mode = FoldMode::kObservationalEquivalence;
    fopts.drop_state_snapshots = true;
    fopts.limits.block_events = 64U;
    fopts.limits.window_events = 64U;
    FoldedTrace folded;
    CHECK_EQ(static_cast<int>(FoldedTrace::FoldEvents(tr, fopts, folded, err)),
             static_cast<int>(Verdict::kClean));
    MonitorReport rep;
    CHECK_EQ(static_cast<int>(CheckFoldedTraceWithMonitor(folded, spec, mopts, rep, err)),
             static_cast<int>(Verdict::kMalformedInput));
    CHECK_EQ(err.code, std::string("lossy_folded_trace"));
  }

  // H1: eventually_within must reject a late target arriving past deadline_step.
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"h1","rules":[{"id":"ev","kind":"eventually_within","window_steps":1,"trigger":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"req"}]},"target":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"ack"}]}}]})");
    std::vector<CpgEvent> late_ack = {
        MakeEv(1U, 1U, 1U, "req"),
        MakeEv(2U, 1U, 2U, "noop", "", "", "", {1U}),
        MakeEv(3U, 1U, 3U, "ack", "", "", "", {2U}),
    };
    AssertOnlineOfflineFoldedParity(late_ack, spec, mopts, MonitorStatus::kViolated);
  }

  // H2: action_contract must clear prev_state and taint across state_tainted non-matching ops.
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"h2","rules":[{"id":"dc","kind":"action_contract","op":"dequeue","pre":{"op":"gt","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]}}]})");
    std::vector<CpgEvent> would_false_violate = {
        MakeEv(1U, 1U, 1U, "init", R"({"size":0})"),
        MakeEv(2U, 1U, 2U, "enqueue", "", "", "", {1U},
               replayfold::kCpgFlagHasStateSnapshot | replayfold::kCpgFlagSnapshotTruncated),
        MakeEv(3U, 1U, 3U, "dequeue", R"({"size":0})", "", "", {2U}),
    };
    AssertOnlineOfflineFoldedParity(would_false_violate, spec, mopts,
                                    MonitorStatus::kInconclusiveDueToGap);

    std::vector<CpgEvent> would_false_satisfy = {
        MakeEv(1U, 1U, 1U, "init", R"({"size":1})"),
        MakeEv(2U, 1U, 2U, "noop", "", "", "", {1U},
               replayfold::kCpgFlagHasStateSnapshot | replayfold::kCpgFlagSnapshotTruncated),
        MakeEv(3U, 1U, 3U, "dequeue", R"({"size":1})", "", "", {2U}),
    };
    AssertOnlineOfflineFoldedParity(would_false_satisfy, spec, mopts,
                                    MonitorStatus::kInconclusiveDueToGap);
  }

  // H3: per_actor precedes and since must conservatively mark BOTH existing AND previously
  // unseen actors gap_obscured across a gap event (zero false violations).
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"h3","rules":[{"id":"p","kind":"precedes","per_actor":true,"trigger":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"init"}]},"target":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"use"}]}},{"id":"s","kind":"since","per_actor":true,"p_expr":{"op":"bool","value":true},"q_expr":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"init"}]},"assert_when":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"use"}]}}]})");
    CpgEvent gap = MakeEv(1U, 1U, 1U, "gap", "", "", "", {}, 0U, CpgEventKind::kDiscontinuityGap);
    gap.gap = CpgGapMetadata{1ULL, 1ULL, 1ULL, DropReason::kRingFull};
    // Actor 2 has NEVER been seen prior to the gap.
    std::vector<CpgEvent> unseen_after_gap = {
        gap,
        MakeEv(2U, 2U, 1U, "use"),
    };
    AssertOnlineOfflineFoldedParity(unseen_after_gap, spec, mopts,
                                    MonitorStatus::kInconclusiveDueToGap);

    // Also verify a pre-existing actor 2 is reset across a gap on actor 1.
    CpgEvent gap2 = MakeEv(2U, 1U, 1U, "gap", "", "", "", {}, 0U, CpgEventKind::kDiscontinuityGap);
    gap2.gap = CpgGapMetadata{1ULL, 1ULL, 1ULL, DropReason::kRingFull};
    std::vector<CpgEvent> existing_after_gap = {
        MakeEv(1U, 2U, 1U, "noop"),
        gap2,
        MakeEv(3U, 2U, 2U, "use", "", "", "", {1U}),
    };
    AssertOnlineOfflineFoldedParity(existing_after_gap, spec, mopts,
                                    MonitorStatus::kInconclusiveDueToGap);
  }

  // H4: CheckCpgReaderWithMonitor must reject clean chunk-boundary truncation missing EOF trailer.
  {
    std::string raw;
    {
      CpgStreamWriter w;
      CpgWriterOptions wo;
      CHECK_EQ(static_cast<int>(w.OpenCallback(
                   [&](std::span<const std::uint8_t> bytes, Diagnostic&) {
                     raw.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                     return Verdict::kClean;
                   },
                   nullptr, wo, err)),
               static_cast<int>(Verdict::kClean));
      CHECK_EQ(static_cast<int>(w.WriteEvent(MakeEv(1U, 1U, 1U, "ok", R"({"size":0})"), err)),
               static_cast<int>(Verdict::kClean));
      CHECK_EQ(static_cast<int>(w.Finalize(false, err)), static_cast<int>(Verdict::kClean));
    }
    // Strip the 64-byte EOF trailer cleanly at chunk boundary.
    CHECK_TRUE(raw.size() > 64U);
    raw.resize(raw.size() - 64U);
    std::istringstream iss(raw, std::ios::binary);
    CpgStreamReader reader;
    CHECK_EQ(static_cast<int>(reader.OpenStream(iss, {}, false, &err)),
             static_cast<int>(Verdict::kClean));
    const MonitorSpec spec = MustParseSpec(R"({"spec_version":1,"spec_id":"h4","rules":[]})");
    MonitorReport rep;
    CHECK_EQ(static_cast<int>(CheckCpgReaderWithMonitor(reader, spec, mopts, rep, err)),
             static_cast<int>(Verdict::kMalformedInput));
    CHECK_EQ(err.code, std::string("incomplete_cpg_stream"));
  }

  // M1: linearizable clears stale value on newer version omitting value_key, and taints on
  // missing write key/version.
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"m1","rules":[{"id":"lin","kind":"linearizable","write_op":"put","read_op":"get","key":"k","version_key":"v","value_key":"val"}]})");
    std::vector<CpgEvent> cleared_val = {
        MakeEv(1U, 1U, 1U, "put", "", R"({"k":"x","v":1,"val":"a"})"),
        MakeEv(2U, 1U, 2U, "put", "", R"({"k":"x","v":2})", "", {1U}),
        MakeEv(3U, 2U, 1U, "get", "", "", R"({"k":"x","v":2,"val":"b"})", {2U}),
    };
    AssertOnlineOfflineFoldedParity(cleared_val, spec, mopts, MonitorStatus::kSatisfied);

    std::vector<CpgEvent> missing_write_ver = {
        MakeEv(1U, 1U, 1U, "put", "", R"({"k":"x"})"),
        MakeEv(2U, 2U, 1U, "get", "", "", R"({"k":"x","v":1,"val":"a"})", {1U}),
    };
    AssertOnlineOfflineFoldedParity(missing_write_ver, spec, mopts,
                                    MonitorStatus::kInconclusiveDueToGap);
  }

  // M2: duplicate seq_in_actor rejected; unobserved dep after gap is inconclusive_due_to_gap.
  {
    const MonitorSpec spec = MustParseSpec(R"({"spec_version":1,"spec_id":"m2","rules":[]})");
    std::vector<CpgEvent> dup_seq = {
        MakeEv(1U, 1U, 5U, "a"),
        MakeEv(2U, 1U, 5U, "b"),
    };
    AssertOnlineOfflineFoldedParity(dup_seq, spec, mopts, MonitorStatus::kViolated);

    CpgEvent gap = MakeEv(1U, 1U, 1U, "gap", "", "", "", {}, 0U, CpgEventKind::kDiscontinuityGap);
    gap.gap = CpgGapMetadata{1ULL, 1ULL, 1ULL, DropReason::kRingFull};
    std::vector<CpgEvent> dep_after_gap = {
        gap,
        MakeEv(3U, 1U, 2U, "after", "", "", "", {99U}),
    };
    AssertOnlineOfflineFoldedParity(dep_after_gap, spec, mopts,
                                    MonitorStatus::kInconclusiveDueToGap);
    MonitorReport co_rep;
    CHECK_EQ(static_cast<int>(CheckTraceWithMonitor(dep_after_gap, spec, mopts, co_rep, err)),
             static_cast<int>(Verdict::kClean));
    bool found_co = false;
    for (const auto& rr : co_rep.rule_reports) {
      if (rr.rule_id == "__causal_order__") {
        CHECK_EQ(std::string(ToString(rr.status)), std::string("inconclusive_due_to_gap"));
        found_co = true;
      }
    }
    CHECK_TRUE(found_co);
  }

  // M4: rule-wide max_pending_obligations and max_seen_event_ids enforced.
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"m4","rules":[{"id":"ev","kind":"eventually_within","per_actor":true,"window_steps":10,"trigger":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"req"}]},"target":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"ack"}]}}]})");
    MonitorOptions lim_opts;
    lim_opts.limits.max_pending_obligations = 2U;
    std::vector<CpgEvent> tr = {
        MakeEv(1U, 1U, 1U, "req"),
        MakeEv(2U, 2U, 1U, "req"),
        MakeEv(3U, 3U, 1U, "req"),
    };
    MonitorReport rep;
    CHECK_EQ(static_cast<int>(CheckTraceWithMonitor(tr, spec, lim_opts, rep, err)),
             static_cast<int>(Verdict::kResourceExhaustion));
    CHECK_EQ(err.code, std::string("max_pending_obligations_exceeded"));

    MonitorOptions seen_opts;
    seen_opts.enforce_causal_order = true;
    seen_opts.limits.max_seen_event_ids = 1U;
    CHECK_EQ(static_cast<int>(CheckTraceWithMonitor(
                 std::vector<CpgEvent>{MakeEv(1U, 1U, 1U, "a"), MakeEv(2U, 2U, 1U, "b")},
                 MustParseSpec(R"({"spec_version":1,"spec_id":"m4b","rules":[]})"), seen_opts, rep,
                 err)),
             static_cast<int>(Verdict::kResourceExhaustion));
    CHECK_EQ(err.code, std::string("max_seen_event_ids_exceeded"));
  }

  // M5: per_actor eventually_within Finalize deterministically reports earliest (step, event_id).
  {
    const MonitorSpec spec = MustParseSpec(
        R"({"spec_version":1,"spec_id":"m5","rules":[{"id":"ev","kind":"eventually_within","per_actor":true,"window_steps":5,"trigger":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"req"}]},"target":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"ack"}]}}]})");
    std::vector<CpgEvent> tr = {
        MakeEv(10U, 99U, 1U, "req"),
        MakeEv(20U, 1U, 1U, "req"),
        MakeEv(30U, 50U, 1U, "req"),
    };
    MonitorReport rep;
    CHECK_EQ(static_cast<int>(CheckTraceWithMonitor(tr, spec, mopts, rep, err)),
             static_cast<int>(Verdict::kClean));
    CHECK_EQ(std::string(ToString(rep.status)), std::string("violated"));
    CHECK_EQ(rep.first_violating_event_id, EventId{10U});
    CHECK_EQ(rep.first_violating_step, std::uint64_t{0});
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("spec_parsing_canonical_hash_and_errors", TestSpecParsingCanonicalHashAndErrors);
  RunTest("all_ten_rule_kinds_and_parity", TestAllTenRuleKindsAndParity);
  RunTest("negative_controls_and_gap_honesty", TestNegativeControlsAndGapHonesty);
  RunTest("audit_regression_coverage", TestAuditRegressionCoverage);
  return replayfold::test::SummarizeAndExitCode("test_monitor");
}
