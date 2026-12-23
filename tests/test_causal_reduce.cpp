#include "test_harness.hpp"

#include "replayfold/causal_reduce.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using replayfold::ActorId;
using replayfold::BuildCausalClosureGraph;
using replayfold::CausalClosureGraph;
using replayfold::CausalIndexPredicate;
using replayfold::CausalPredicate;
using replayfold::CausalPredicateResult;
using replayfold::CausalReduceOptions;
using replayfold::CausalReduceResult;
using replayfold::ClockTag;
using replayfold::ClosureMode;
using replayfold::ComputeBackwardCausalSlice;
using replayfold::ComputeForwardDependentRemoval;
using replayfold::CpgEvent;
using replayfold::CpgEventKind;
using replayfold::CpgGapMetadata;
using replayfold::Diagnostic;
using replayfold::DropReason;
using replayfold::EventId;
using replayfold::FoldedTrace;
using replayfold::FoldMode;
using replayfold::FoldOptions;
using replayfold::ReduceCausalTrace;
using replayfold::ReduceCausalTraceIndices;
using replayfold::ToString;
using replayfold::Verdict;

void CheckVerdictEq(Verdict actual, Verdict expected, const char* file, int line,
                    const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_VERDICT_EQ failed", detail.str());
}

#define CHECK_VERDICT_EQ(actual, expected) \
  CheckVerdictEq((actual), (expected), __FILE__, __LINE__, #actual)

CpgEvent MakeEvent(EventId id, ActorId actor, std::uint64_t seq, std::vector<EventId> deps = {},
                   CpgEventKind kind = CpgEventKind::kOp, std::string_view op = "op") {
  CpgEvent ev;
  ev.event_id = id;
  ev.actor_id = actor;
  ev.seq_in_actor = seq;
  ev.kind = kind;
  ev.event_flags = 0U;
  ev.clock_tag = ClockTag::kNone;
  ev.causal_deps = std::move(deps);
  ev.op_descriptor = std::string(op);
  return ev;
}

CpgGapMetadata MakeGap(std::uint64_t dropped, std::uint64_t first_seq, std::uint64_t last_seq,
                       DropReason reason) {
  CpgGapMetadata g;
  g.dropped_count = dropped;
  g.first_dropped_seq = first_seq;
  g.last_dropped_seq = last_seq;
  g.drop_reason = reason;
  return g;
}

CausalPredicateResult MakePredResult(Verdict verdict, std::string_view sig = "",
                                     EventId trigger = 0U, std::string_view reason = "") {
  CausalPredicateResult r;
  r.verdict = verdict;
  r.failure_signature = std::string(sig);
  r.trigger_event_id = trigger;
  r.reason = std::string(reason);
  return r;
}

std::unordered_set<EventId> KeptEventIds(std::span<const CpgEvent> events,
                                         std::span<const std::size_t> indices) {
  std::unordered_set<EventId> ids;
  ids.reserve(indices.size());
  for (std::size_t idx : indices) {
    if (idx < events.size()) {
      ids.insert(events[idx].event_id);
    }
  }
  return ids;
}

// Independent closure & ordering invariant checker invoked on EVERY trial callback.
void AssertCandidateClosedAndSorted(std::span<const CpgEvent> events,
                                    std::span<const std::size_t> kept_indices, ClosureMode mode) {
  for (std::size_t i = 0U; i < kept_indices.size(); ++i) {
    CHECK_TRUE(kept_indices[i] < events.size());
    if (i > 0U) {
      CHECK_TRUE(kept_indices[i - 1U] < kept_indices[i]);
    }
  }

  std::unordered_map<EventId, std::size_t> id_to_idx;
  id_to_idx.reserve(events.size());
  for (std::size_t i = 0U; i < events.size(); ++i) {
    id_to_idx.emplace(events[i].event_id, i);
  }

  std::vector<bool> kept(events.size(), false);
  for (std::size_t idx : kept_indices) {
    if (idx < events.size()) {
      kept[idx] = true;
    }
  }

  // Explicit causal_deps closure.
  for (std::size_t idx : kept_indices) {
    if (idx >= events.size()) {
      continue;
    }
    for (EventId dep : events[idx].causal_deps) {
      const auto it = id_to_idx.find(dep);
      if (it != id_to_idx.end()) {
        CHECK_TRUE(kept[it->second]);
      }
    }
  }

  // Intra-actor program-order prefix closure.
  if (mode == ClosureMode::kCausalAndProgramOrder) {
    std::unordered_map<ActorId, std::uint64_t> max_kept_seq;
    for (std::size_t idx : kept_indices) {
      if (idx >= events.size()) {
        continue;
      }
      const ActorId a = events[idx].actor_id;
      const std::uint64_t s = events[idx].seq_in_actor;
      const auto it = max_kept_seq.find(a);
      if (it == max_kept_seq.end() || s > it->second) {
        max_kept_seq[a] = s;
      }
    }
    for (std::size_t i = 0U; i < events.size(); ++i) {
      const auto it = max_kept_seq.find(events[i].actor_id);
      if (it != max_kept_seq.end() && events[i].seq_in_actor < it->second) {
        CHECK_TRUE(kept[i]);
      }
    }
  }
}

// Independent BFS forward removal oracle R \ Forward*_R(seed) for post-pass verification.
std::vector<std::size_t> OracleRemoveForward(std::span<const CpgEvent> events,
                                             std::span<const std::size_t> kept_indices,
                                             std::size_t seed_idx, ClosureMode mode) {
  std::unordered_map<EventId, std::size_t> id_to_idx;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    id_to_idx.emplace(events[i].event_id, i);
  }
  std::vector<std::vector<std::size_t>> fwd(events.size());
  for (std::size_t i = 0U; i < events.size(); ++i) {
    for (EventId dep : events[i].causal_deps) {
      const auto it = id_to_idx.find(dep);
      if (it != id_to_idx.end()) {
        fwd[it->second].push_back(i);
      }
    }
  }
  if (mode == ClosureMode::kCausalAndProgramOrder) {
    std::unordered_map<ActorId, std::vector<std::size_t>> by_actor;
    for (std::size_t i = 0U; i < events.size(); ++i) {
      by_actor[events[i].actor_id].push_back(i);
    }
    for (auto& [actor, idxs] : by_actor) {
      (void)actor;
      std::sort(idxs.begin(), idxs.end(), [&](std::size_t a, std::size_t b) {
        if (events[a].seq_in_actor != events[b].seq_in_actor) {
          return events[a].seq_in_actor < events[b].seq_in_actor;
        }
        const bool ag = events[a].kind == CpgEventKind::kDiscontinuityGap;
        const bool bg = events[b].kind == CpgEventKind::kDiscontinuityGap;
        if (ag != bg) {
          return ag;
        }
        return a < b;
      });
      for (std::size_t i = 1U; i < idxs.size(); ++i) {
        fwd[idxs[i - 1U]].push_back(idxs[i]);
      }
    }
  }

  std::vector<bool> in_keep(events.size(), false);
  for (std::size_t idx : kept_indices) {
    in_keep[idx] = true;
  }
  std::vector<bool> removed(events.size(), false);
  std::queue<std::size_t> q;
  if (in_keep[seed_idx]) {
    removed[seed_idx] = true;
    q.push(seed_idx);
  }
  while (!q.empty()) {
    const std::size_t u = q.front();
    q.pop();
    for (std::size_t v : fwd[u]) {
      if (in_keep[v] && !removed[v]) {
        removed[v] = true;
        q.push(v);
      }
    }
  }

  std::vector<std::size_t> out;
  for (std::size_t idx : kept_indices) {
    if (!removed[idx]) {
      out.push_back(idx);
    }
  }
  return out;
}

void AssertIndependentlyCausalOneMinimal(std::span<const CpgEvent> events,
                                         const CausalReduceResult& result,
                                         const CausalIndexPredicate& raw_pred, ClosureMode mode) {
  CHECK_TRUE(result.causal_one_minimal);
  for (std::size_t idx : result.retained_indices) {
    const std::vector<std::size_t> reduced =
        OracleRemoveForward(events, result.retained_indices, idx, mode);
    AssertCandidateClosedAndSorted(events, reduced, mode);
    const CausalPredicateResult pr = raw_pred(reduced);
    const bool still_same = (pr.verdict == Verdict::kTargetReproduced &&
                             pr.failure_signature == result.target_signature);
    CHECK_FALSE(still_same);
  }
}

void TestClosureGraphHelpersAndCycleSafety() {
  // Cycle 1 <-> 2 must terminate cleanly in both backward slice and forward removal.
  std::vector<CpgEvent> cyclic;
  cyclic.push_back(MakeEvent(1U, 1U, 1U, {2U}));
  cyclic.push_back(MakeEvent(2U, 2U, 1U, {1U}));
  cyclic.push_back(MakeEvent(3U, 3U, 1U, {2U}));
  cyclic.push_back(MakeEvent(4U, 4U, 1U, {999U}));  // dangling dep

  const CausalClosureGraph g = BuildCausalClosureGraph(cyclic, ClosureMode::kCausalAndProgramOrder);
  CHECK_EQ(g.node_count, std::size_t{4});
  CHECK_EQ(g.missing_dep_count, std::size_t{1});

  const std::array<std::size_t, 1> seed_2 = {2U};
  const std::vector<std::size_t> slice = ComputeBackwardCausalSlice(g, seed_2);
  const std::vector<std::size_t> expected_slice = {0U, 1U, 2U};
  CHECK_EQ(slice, expected_slice);

  const std::vector<std::size_t> keep_all = {0U, 1U, 2U, 3U};
  const std::array<std::size_t, 1> drop_0 = {0U};
  const std::vector<std::size_t> after_drop = ComputeForwardDependentRemoval(g, keep_all, drop_0);
  const std::vector<std::size_t> expected_after = {3U};
  CHECK_EQ(after_drop, expected_after);
}

void TestClassicChainWithNoiseAndClosureHook() {
  // e1 (id=101, actor=1) -> e2 (id=102, actor=2) -> e3 (id=103, actor=3),
  // interleaved with 36 unrelated events across actors 10..15.
  std::vector<CpgEvent> events;
  EventId noise_id = 1000U;
  std::unordered_map<ActorId, std::uint64_t> noise_seq;
  auto push_noise = [&](int count) {
    for (int i = 0; i < count; ++i) {
      const ActorId a = static_cast<ActorId>(10 + (i % 6));
      const std::uint64_t s = ++noise_seq[a];
      events.push_back(MakeEvent(noise_id++, a, s, {}, CpgEventKind::kOp, "noise"));
    }
  };
  push_noise(12);
  events.push_back(MakeEvent(101U, 1U, 1U, {}, CpgEventKind::kOp, "e1"));
  push_noise(12);
  events.push_back(MakeEvent(102U, 2U, 1U, {101U}, CpgEventKind::kSyncRecv, "e2"));
  push_noise(12);
  events.push_back(MakeEvent(103U, 3U, 1U, {102U}, CpgEventKind::kSyncRecv, "e3"));

  bool saw_e2_e3_without_e1 = false;
  auto raw_pred = [&](std::span<const std::size_t> kept) -> CausalPredicateResult {
    const auto ids = KeptEventIds(events, kept);
    if (ids.count(102U) && ids.count(103U) && !ids.count(101U)) {
      saw_e2_e3_without_e1 = true;
    }
    if (ids.count(101U) && ids.count(102U) && ids.count(103U)) {
      return MakePredResult(Verdict::kTargetReproduced, "chain_bug", 103U, "e1->e2->e3");
    }
    return MakePredResult(Verdict::kClean);
  };
  CausalIndexPredicate checked_pred = [&](std::span<const std::size_t> kept) {
    AssertCandidateClosedAndSorted(events, kept, ClosureMode::kCausalAndProgramOrder);
    return raw_pred(kept);
  };

  CausalReduceOptions opts;
  opts.closure_mode = ClosureMode::kCausalAndProgramOrder;
  const CausalReduceResult res = ReduceCausalTraceIndices(events, checked_pred, opts);

  CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(res.baseline_dag_valid);
  CHECK_FALSE(res.input_had_gaps);
  CHECK_FALSE(res.retained_has_gaps);
  CHECK_FALSE(res.provenance_incomplete);
  CHECK_FALSE(res.cold_replay_verified);
  CHECK_FALSE(saw_e2_e3_without_e1);
  CHECK_EQ(res.target_signature, std::string("chain_bug"));
  CHECK_TRUE(res.frontier_one_minimal);
  CHECK_EQ(res.retained_indices.size(), std::size_t{3});
  const auto final_ids = KeptEventIds(events, res.retained_indices);
  CHECK_TRUE(final_ids.count(101U) && final_ids.count(102U) && final_ids.count(103U));
  AssertIndependentlyCausalOneMinimal(events, res, raw_pred, ClosureMode::kCausalAndProgramOrder);

  // Also test ClosureMode::kCausalDepsOnly drops earlier intra-actor unrelated event.
  {
    std::vector<CpgEvent> po_events;
    po_events.push_back(MakeEvent(1U, 1U, 1U, {}, CpgEventKind::kOp, "earlier_unrelated"));
    po_events.push_back(MakeEvent(2U, 1U, 2U, {}, CpgEventKind::kOp, "trigger"));
    auto po_raw = [&](std::span<const std::size_t> kept) {
      const auto ids = KeptEventIds(po_events, kept);
      return ids.count(2U) ? MakePredResult(Verdict::kTargetReproduced, "po_sig", 2U)
                           : MakePredResult(Verdict::kClean);
    };

    CausalReduceOptions o_po;
    o_po.closure_mode = ClosureMode::kCausalAndProgramOrder;
    const CausalReduceResult r_po = ReduceCausalTraceIndices(
        po_events,
        [&](std::span<const std::size_t> k) {
          AssertCandidateClosedAndSorted(po_events, k, ClosureMode::kCausalAndProgramOrder);
          return po_raw(k);
        },
        o_po);
    CHECK_EQ(r_po.retained_indices.size(), std::size_t{2});

    CausalReduceOptions o_deps;
    o_deps.closure_mode = ClosureMode::kCausalDepsOnly;
    const CausalReduceResult r_deps = ReduceCausalTraceIndices(
        po_events,
        [&](std::span<const std::size_t> k) {
          AssertCandidateClosedAndSorted(po_events, k, ClosureMode::kCausalDepsOnly);
          return po_raw(k);
        },
        o_deps);
    CHECK_EQ(r_deps.retained_indices.size(), std::size_t{1});
    if (r_deps.retained_indices.size() == 1U) {
      CHECK_EQ(po_events[r_deps.retained_indices[0]].event_id, EventId{2});
    }
    AssertIndependentlyCausalOneMinimal(po_events, r_deps, po_raw, ClosureMode::kCausalDepsOnly);
  }
}

void TestCompetingFailureRejection() {
  // e4 sits on its own independent actor 4 (no causal edge to e3).
  // {e1, e2, e3, e4} reproduces "sig_A". Removing e4 leaves the causally-closed
  // {e1, e2, e3} which reproduces "sig_B" and MUST be rejected as a competing failure.
  std::vector<CpgEvent> events;
  events.push_back(MakeEvent(1U, 1U, 1U));
  events.push_back(MakeEvent(2U, 2U, 1U, {1U}));
  events.push_back(MakeEvent(4U, 4U, 1U));
  events.push_back(MakeEvent(3U, 3U, 1U, {2U}));

  auto raw_pred = [&](std::span<const std::size_t> kept) -> CausalPredicateResult {
    const auto ids = KeptEventIds(events, kept);
    if (ids.count(1U) && ids.count(2U) && ids.count(3U)) {
      if (ids.count(4U)) {
        return MakePredResult(Verdict::kTargetReproduced, "sig_A", 3U);
      }
      return MakePredResult(Verdict::kTargetReproduced, "sig_B", 3U);
    }
    return MakePredResult(Verdict::kClean);
  };
  CausalIndexPredicate checked = [&](std::span<const std::size_t> kept) {
    AssertCandidateClosedAndSorted(events, kept, ClosureMode::kCausalAndProgramOrder);
    return raw_pred(kept);
  };

  CausalReduceOptions opts;
  const CausalReduceResult res = ReduceCausalTraceIndices(events, checked, opts);
  CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
  CHECK_EQ(res.target_signature, std::string("sig_A"));
  CHECK_TRUE(res.different_failure_candidates >= 1U);
  CHECK_EQ(res.retained_indices.size(), std::size_t{4});
  AssertIndependentlyCausalOneMinimal(events, res, raw_pred, ClosureMode::kCausalAndProgramOrder);
}

void TestUnreferencedGlobalCounterFallback() {
  // e1, e2, e3 have NO causal edges between them; trigger_event_id = e3 only slices {e3},
  // forcing fallback to full trace and retaining all 3 required actors.
  std::vector<CpgEvent> events;
  std::unordered_map<ActorId, std::uint64_t> nseq;
  for (std::size_t i = 0U; i < 10U; ++i) {
    const ActorId a = static_cast<ActorId>(10U + (i % 3U));
    events.push_back(MakeEvent(100U + i, a, ++nseq[a]));
  }
  events.push_back(MakeEvent(1U, 1U, 1U));
  events.push_back(MakeEvent(2U, 2U, 1U));
  events.push_back(MakeEvent(3U, 3U, 1U));
  for (std::size_t i = 0U; i < 10U; ++i) {
    const ActorId a = static_cast<ActorId>(10U + (i % 3U));
    events.push_back(MakeEvent(200U + i, a, ++nseq[a]));
  }

  auto raw_pred = [&](std::span<const std::size_t> kept) -> CausalPredicateResult {
    const auto ids = KeptEventIds(events, kept);
    if (ids.count(1U) && ids.count(2U) && ids.count(3U)) {
      return MakePredResult(Verdict::kTargetReproduced, "global_counter", 3U);
    }
    return MakePredResult(Verdict::kClean);
  };
  CausalIndexPredicate checked = [&](std::span<const std::size_t> kept) {
    AssertCandidateClosedAndSorted(events, kept, ClosureMode::kCausalAndProgramOrder);
    return raw_pred(kept);
  };

  const CausalReduceResult res = ReduceCausalTraceIndices(events, checked);
  CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(res.slice_fallback);
  CHECK_EQ(res.retained_indices.size(), std::size_t{3});
  const auto ids = KeptEventIds(events, res.retained_indices);
  CHECK_TRUE(ids.count(1U) && ids.count(2U) && ids.count(3U));
  AssertIndependentlyCausalOneMinimal(events, res, raw_pred, ClosureMode::kCausalAndProgramOrder);
}

void TestHddFoldedBlockHint() {
  // 4 blocks of 64 events (256 total). Block 2 holds e1 -> e2 -> e3 marked with caller fault bit.
  // Trigger event_id = 0 skips causal slice so HDD folded-block ddmin removes clean blocks!
  std::vector<CpgEvent> events;
  events.reserve(256U);
  for (std::size_t i = 0U; i < 256U; ++i) {
    if (i == 130U) {
      events.push_back(MakeEvent(1U, 1U, 1U, {}, CpgEventKind::kOp, "e1"));
    } else if (i == 140U) {
      events.push_back(MakeEvent(2U, 2U, 1U, {1U}, CpgEventKind::kSyncRecv, "e2"));
    } else if (i == 150U) {
      events.push_back(MakeEvent(3U, 3U, 1U, {2U}, CpgEventKind::kSyncRecv, "e3"));
    } else {
      const ActorId noise_actor = static_cast<ActorId>(100U + i);  // independent actors
      events.push_back(MakeEvent(static_cast<EventId>(1000U + i), noise_actor, 1U));
    }
  }

  FoldOptions fopts;
  fopts.mode = FoldMode::kBitIdentical;
  fopts.limits.block_events = 64U;
  fopts.fault_predicate = [](const CpgEvent& ev) -> std::uint32_t {
    return (ev.event_id == 3U) ? 0x00010000U : 0U;
  };
  FoldedTrace folded;
  Diagnostic err;
  CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(events, fopts, folded, err), Verdict::kClean);
  CHECK_FALSE(folded.LeafSummary(0U).has_fault);
  CHECK_FALSE(folded.LeafSummary(1U).has_fault);
  CHECK_TRUE(folded.LeafSummary(2U).has_fault);
  CHECK_FALSE(folded.LeafSummary(3U).has_fault);

  auto raw_pred = [&](std::span<const std::size_t> kept) -> CausalPredicateResult {
    const auto ids = KeptEventIds(events, kept);
    if (ids.count(1U) && ids.count(2U) && ids.count(3U)) {
      return MakePredResult(Verdict::kTargetReproduced, "hdd_sig", 0U);
    }
    return MakePredResult(Verdict::kClean);
  };
  CausalIndexPredicate checked = [&](std::span<const std::size_t> kept) {
    AssertCandidateClosedAndSorted(events, kept, ClosureMode::kCausalAndProgramOrder);
    return raw_pred(kept);
  };

  CausalReduceOptions opts;
  opts.min_hdd_block = 4U;
  opts.folded_hint = &folded;
  const CausalReduceResult res = ReduceCausalTraceIndices(events, checked, opts);

  CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(res.hdd_removed > 0U);
  CHECK_EQ(res.retained_indices.size(), std::size_t{3});
  const auto ids = KeptEventIds(events, res.retained_indices);
  CHECK_TRUE(ids.count(1U) && ids.count(2U) && ids.count(3U));
  AssertIndependentlyCausalOneMinimal(events, res, raw_pred, ClosureMode::kCausalAndProgramOrder);
}

void TestDiscontinuityGapHonestyAndMissingDep() {
  std::vector<CpgEvent> events;
  events.push_back(MakeEvent(1U, 1U, 1U));
  CpgEvent gap = MakeEvent(2U, 1U, 4U, {}, CpgEventKind::kDiscontinuityGap, "gap");
  gap.gap = MakeGap(3U, 2U, 4U, DropReason::kRingFull);
  events.push_back(gap);
  events.push_back(MakeEvent(3U, 1U, 5U));
  for (std::size_t i = 0U; i < 8U; ++i) {
    events.push_back(MakeEvent(100U + i, static_cast<ActorId>(20U + i), 1U));
  }

  auto raw_pred = [&](std::span<const std::size_t> kept) -> CausalPredicateResult {
    const auto ids = KeptEventIds(events, kept);
    if (ids.count(3U)) {
      return MakePredResult(Verdict::kTargetReproduced, "gap_bug", 3U);
    }
    return MakePredResult(Verdict::kClean);
  };
  CausalIndexPredicate checked = [&](std::span<const std::size_t> kept) {
    AssertCandidateClosedAndSorted(events, kept, ClosureMode::kCausalAndProgramOrder);
    return raw_pred(kept);
  };

  const CausalReduceResult res = ReduceCausalTraceIndices(events, checked);
  CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(res.input_had_gaps);
  CHECK_TRUE(res.retained_has_gaps);
  CHECK_TRUE(res.provenance_incomplete);
  const auto ids = KeptEventIds(events, res.retained_indices);
  CHECK_TRUE(ids.count(1U) && ids.count(2U) && ids.count(3U));
  CHECK_EQ(res.retained_indices.size(), std::size_t{3});

  // Missing dependency also marks provenance_incomplete when allow_invalid_baseline = true.
  {
    std::vector<CpgEvent> dangling;
    dangling.push_back(MakeEvent(10U, 1U, 1U, {9999U}));
    CausalReduceOptions opts;
    opts.allow_invalid_baseline = true;
    const CausalReduceResult r = ReduceCausalTraceIndices(
        dangling,
        [&](std::span<const std::size_t> k) {
          const auto d_ids = KeptEventIds(dangling, k);
          return d_ids.count(10U) ? MakePredResult(Verdict::kTargetReproduced, "dangling_sig", 10U)
                                  : MakePredResult(Verdict::kClean);
        },
        opts);
    CHECK_VERDICT_EQ(r.verdict, Verdict::kTargetReproduced);
    CHECK_FALSE(r.baseline_dag_valid);
    CHECK_TRUE(r.missing_dep_count >= 1U);
    CHECK_TRUE(r.provenance_incomplete);
  }
}

void TestBudgetCancelEmptySigCycleCacheAndParity() {
  // Build 24 independent actors + trigger event 99.
  std::vector<CpgEvent> events;
  for (std::size_t i = 0U; i < 24U; ++i) {
    events.push_back(MakeEvent(static_cast<EventId>(10U + i), static_cast<ActorId>(10U + i), 1U));
  }
  events.push_back(MakeEvent(99U, 99U, 1U));

  auto trigger_pred = [&](std::span<const std::size_t> kept) -> CausalPredicateResult {
    const auto ids = KeptEventIds(events, kept);
    return ids.count(99U) ? MakePredResult(Verdict::kTargetReproduced, "trig_sig", 0U)
                          : MakePredResult(Verdict::kClean);
  };

  // Budget exhaustion.
  {
    CausalReduceOptions opts;
    opts.eval_budget = 3U;
    const CausalReduceResult res = ReduceCausalTraceIndices(events, trigger_pred, opts);
    CHECK_VERDICT_EQ(res.verdict, Verdict::kBudgetExhausted);
    CHECK_FALSE(res.causal_one_minimal);
  }

  // Cancellation.
  {
    std::size_t checks = 0U;
    CausalReduceOptions opts;
    opts.is_cancelled = [&]() { return ++checks >= 2U; };
    const CausalReduceResult res = ReduceCausalTraceIndices(events, trigger_pred, opts);
    CHECK_VERDICT_EQ(res.verdict, Verdict::kCancelled);
    CHECK_FALSE(res.causal_one_minimal);
  }

  // Empty failure_signature rejected.
  {
    const CausalReduceResult res =
        ReduceCausalTraceIndices(events, [](std::span<const std::size_t>) {
          return MakePredResult(Verdict::kTargetReproduced, "", 99U);
        });
    CHECK_NE(res.verdict, Verdict::kTargetReproduced);
    CHECK_FALSE(res.error.code.empty());
  }

  // Cyclic baseline rejected when allow_invalid_baseline == false, allowed cycle-safely when true.
  {
    std::vector<CpgEvent> cyclic;
    cyclic.push_back(MakeEvent(1U, 1U, 1U, {2U}));
    cyclic.push_back(MakeEvent(2U, 2U, 1U, {1U}));
    auto cyc_pred = [&](std::span<const std::size_t> kept) {
      return kept.size() == 2U ? MakePredResult(Verdict::kTargetReproduced, "cyc_sig", 2U)
                               : MakePredResult(Verdict::kClean);
    };
    const CausalReduceResult rejected = ReduceCausalTraceIndices(cyclic, cyc_pred);
    CHECK_FALSE(rejected.baseline_dag_valid);
    CHECK_NE(rejected.verdict, Verdict::kTargetReproduced);

    CausalReduceOptions allow;
    allow.allow_invalid_baseline = true;
    const CausalReduceResult accepted = ReduceCausalTraceIndices(cyclic, cyc_pred, allow);
    CHECK_FALSE(accepted.baseline_dag_valid);
    CHECK_VERDICT_EQ(accepted.verdict, Verdict::kTargetReproduced);
    CHECK_TRUE(accepted.causal_one_minimal);
  }

  // CandidateCache hits + ReduceCausalTraceIndices vs ReduceCausalTrace parity.
  {
    std::vector<CpgEvent> parity_events;
    parity_events.push_back(MakeEvent(1U, 1U, 1U));
    parity_events.push_back(MakeEvent(2U, 2U, 1U, {1U}));
    parity_events.push_back(MakeEvent(3U, 3U, 1U, {2U}));
    for (std::size_t i = 0U; i < 6U; ++i) {
      parity_events.push_back(
          MakeEvent(static_cast<EventId>(10U + i), static_cast<ActorId>(10U + i), 1U));
    }

    auto idx_pred = [&](std::span<const std::size_t> kept) {
      const auto ids = KeptEventIds(parity_events, kept);
      return (ids.count(1U) && ids.count(2U) && ids.count(3U))
                 ? MakePredResult(Verdict::kTargetReproduced, "parity_sig", 0U)
                 : MakePredResult(Verdict::kClean);
    };
    CausalPredicate ev_pred = [&](std::span<const CpgEvent> cand) {
      bool h1 = false;
      bool h2 = false;
      bool h3 = false;
      for (const auto& ev : cand) {
        if (ev.event_id == 1U) {
          h1 = true;
        } else if (ev.event_id == 2U) {
          h2 = true;
        } else if (ev.event_id == 3U) {
          h3 = true;
        }
      }
      return (h1 && h2 && h3) ? MakePredResult(Verdict::kTargetReproduced, "parity_sig", 0U)
                              : MakePredResult(Verdict::kClean);
    };

    const CausalReduceResult r_idx = ReduceCausalTraceIndices(parity_events, idx_pred);
    const CausalReduceResult r_ev = ReduceCausalTrace(parity_events, ev_pred);

    CHECK_VERDICT_EQ(r_idx.verdict, Verdict::kTargetReproduced);
    CHECK_VERDICT_EQ(r_ev.verdict, r_idx.verdict);
    CHECK_EQ(r_ev.retained_indices, r_idx.retained_indices);
    CHECK_EQ(r_ev.target_signature, r_idx.target_signature);
    CHECK_EQ(r_ev.causal_one_minimal, r_idx.causal_one_minimal);
    CHECK_EQ(r_ev.evals, r_idx.evals);
    CHECK_FALSE(r_idx.cold_replay_verified);
    CHECK_FALSE(r_ev.cold_replay_verified);
    CHECK_TRUE(r_idx.cache_hits > 0U);
    CHECK_EQ(r_ev.retained_events.size(), r_ev.retained_indices.size());
    for (std::size_t i = 0U; i < r_ev.retained_events.size(); ++i) {
      CHECK_TRUE(r_ev.retained_events[i] == parity_events[r_ev.retained_indices[i]]);
    }
  }
}

void TestStage5SkipsEmptyCandidate() {
  std::vector<CpgEvent> events;
  events.push_back(MakeEvent(1U, 1U, 1U, {}, CpgEventKind::kOp, "solo"));
  CausalIndexPredicate always_fires_even_empty = [&](std::span<const std::size_t>) {
    return MakePredResult(Verdict::kTargetReproduced, "vacuous_sig", 0U);
  };
  const CausalReduceResult res = ReduceCausalTraceIndices(events, always_fires_even_empty);
  CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
  CHECK_EQ(res.retained_indices.size(), std::size_t{1});
  CHECK_TRUE(res.causal_one_minimal);
}

void TestRandomizedDagCausalReduction() {
  auto next_rng = [](std::uint64_t& state) noexcept {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  };

  for (std::uint64_t seed = 1ULL; seed <= 30ULL; ++seed) {
    std::uint64_t rng = seed * 0xA24BAED4963EE407ULL + 0x13579BDFULL;
    const std::size_t n = 14U + static_cast<std::size_t>(next_rng(rng) % 52U);  // [14..65]
    const std::size_t actors = 2U + static_cast<std::size_t>(next_rng(rng) % 6U);
    const std::size_t topo = static_cast<std::size_t>(seed % 3U);  // chain, diamond, random DAG

    std::vector<std::uint64_t> seq_by_actor(actors, 0ULL);
    std::vector<CpgEvent> events;
    events.reserve(n);
    for (std::size_t i = 0U; i < n; ++i) {
      const std::size_t a_idx = static_cast<std::size_t>(next_rng(rng) % actors);
      const std::uint64_t seq = ++seq_by_actor[a_idx];
      std::vector<EventId> deps;
      if (i > 0U) {
        if (topo == 0U) {
          // Sparse chain + occasional cross-actor edge.
          if ((next_rng(rng) % 2U) == 0U) {
            deps.push_back(static_cast<EventId>(i));  // previous event
          }
          if (i >= 4U && (next_rng(rng) % 5U) == 0U) {
            deps.push_back(static_cast<EventId>((next_rng(rng) % i) + 1U));
          }
        } else if (topo == 1U) {
          // Wide fan-in / fan-out layers of width 4.
          const std::size_t layer = i / 4U;
          if (layer > 0U) {
            const std::size_t prev_start = (layer - 1U) * 4U;
            const std::size_t prev_end = std::min(i, prev_start + 4U);
            for (std::size_t p = prev_start; p < prev_end; ++p) {
              if ((next_rng(rng) % 2U) == 0U) {
                deps.push_back(static_cast<EventId>(p + 1U));
              }
            }
          }
        } else {
          // Random acyclic dependencies strictly referencing earlier indices.
          const std::size_t want = static_cast<std::size_t>(next_rng(rng) % 4U);
          for (std::size_t k = 0U; k < want; ++k) {
            deps.push_back(static_cast<EventId>((next_rng(rng) % i) + 1U));
          }
        }
        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
      }
      events.push_back(MakeEvent(static_cast<EventId>(i + 1U), static_cast<ActorId>(a_idx + 1U),
                                 seq, std::move(deps)));
    }

    // Choose a hidden minimal target motif of 2..4 distinct event IDs plus optional competing trap.
    const std::size_t motif_sz = 2U + static_cast<std::size_t>(next_rng(rng) % 3U);
    std::vector<EventId> motif;
    while (motif.size() < motif_sz) {
      const EventId pick = static_cast<EventId>((next_rng(rng) % n) + 1U);
      if (std::find(motif.begin(), motif.end(), pick) == motif.end()) {
        motif.push_back(pick);
      }
    }
    std::sort(motif.begin(), motif.end());
    const EventId trigger_id = (seed % 2U == 0U) ? motif.back() : 0ULL;
    const EventId trap_id = static_cast<EventId>((next_rng(rng) % n) + 1U);
    const bool use_trap = (std::find(motif.begin(), motif.end(), trap_id) == motif.end());

    const ClosureMode mode =
        (seed % 3U == 0U) ? ClosureMode::kCausalDepsOnly : ClosureMode::kCausalAndProgramOrder;
    const std::string target_sig = "rnd_sig_" + std::to_string(seed);
    const std::string competing_sig = "rnd_trap_" + std::to_string(seed);

    auto raw_pred = [&](std::span<const std::size_t> kept) -> CausalPredicateResult {
      const auto ids = KeptEventIds(events, kept);
      bool all_motif = true;
      for (EventId mid : motif) {
        if (ids.count(mid) == 0U) {
          all_motif = false;
          break;
        }
      }
      if (all_motif) {
        return MakePredResult(Verdict::kTargetReproduced, target_sig, trigger_id);
      }
      if (use_trap && ids.count(trap_id) != 0U && ids.size() <= 4U) {
        return MakePredResult(Verdict::kTargetReproduced, competing_sig, trap_id);
      }
      return MakePredResult(Verdict::kClean);
    };

    CausalIndexPredicate checked_pred = [&](std::span<const std::size_t> kept) {
      // Every candidate evaluated by the reducer must be strictly sorted and happens-before closed.
      AssertCandidateClosedAndSorted(events, kept, mode);
      return raw_pred(kept);
    };

    CausalReduceOptions opts;
    opts.closure_mode = mode;
    opts.eval_budget = 2000U;

    FoldedTrace folded;
    if (seed % 2U == 0U) {
      FoldOptions fopts;
      fopts.mode = FoldMode::kBitIdentical;
      fopts.limits.block_events = 64U;
      fopts.limits.window_events = 64U;
      Diagnostic ferr;
      CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(events, fopts, folded, ferr), Verdict::kClean);
      opts.folded_hint = &folded;
    }

    const CausalReduceResult res = ReduceCausalTraceIndices(events, checked_pred, opts);
    CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
    CHECK_EQ(res.target_signature, target_sig);
    CHECK_TRUE(res.baseline_dag_valid);
    CHECK_FALSE(res.cold_replay_verified);
    CHECK_TRUE(res.retained_indices.size() <= events.size());
    AssertCandidateClosedAndSorted(events, res.retained_indices, mode);
    AssertIndependentlyCausalOneMinimal(events, res, raw_pred, mode);
  }
}

void TestAuditEdgeGaps() {
  // 1. Gap only on dropped actor: input_had_gaps=true, retained_has_gaps=false,
  // provenance_incomplete=true.
  {
    std::vector<CpgEvent> events;
    events.push_back(MakeEvent(1U, 1U, 1U, {}, CpgEventKind::kOp, "root"));
    events.push_back(MakeEvent(2U, 1U, 2U, {1U}, CpgEventKind::kOp, "boom"));
    CpgEvent gap = MakeEvent(3U, 2U, 5U, {}, CpgEventKind::kDiscontinuityGap, "gap");
    gap.gap = MakeGap(5U, 1U, 5U, DropReason::kRingFull);
    events.push_back(std::move(gap));
    auto pred = [&](std::span<const std::size_t> kept) {
      const auto ids = KeptEventIds(events, kept);
      return (ids.count(1U) && ids.count(2U))
                 ? MakePredResult(Verdict::kTargetReproduced, "g_sig", 2U)
                 : MakePredResult(Verdict::kClean);
    };
    const CausalReduceResult res = ReduceCausalTraceIndices(events, pred);
    CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
    CHECK_TRUE(res.input_had_gaps);
    CHECK_FALSE(res.retained_has_gaps);
    CHECK_TRUE(res.provenance_incomplete);
    CHECK_EQ(res.retained_indices.size(), std::size_t{2});
    CHECK_TRUE(res.causal_one_minimal);
  }

  // 2. Budget exhaustion during Stage 5 verify_interior leaves causal_one_minimal=false.
  {
    std::vector<CpgEvent> events;
    events.push_back(MakeEvent(1U, 1U, 1U));
    events.push_back(MakeEvent(2U, 1U, 2U, {1U}));
    events.push_back(MakeEvent(3U, 1U, 3U, {2U}));
    events.push_back(MakeEvent(4U, 1U, 4U, {3U}));
    auto pred = [&](std::span<const std::size_t> kept) {
      const auto ids = KeptEventIds(events, kept);
      return (ids.count(1U) && ids.count(2U) && ids.count(3U) && ids.count(4U))
                 ? MakePredResult(Verdict::kTargetReproduced, "int_sig", 4U)
                 : MakePredResult(Verdict::kClean);
    };
    CausalReduceOptions base_opts;
    base_opts.max_cache_entries = 0U;  // Force uncached Stage 5 frontier + interior checks
    const CausalReduceResult full = ReduceCausalTraceIndices(events, pred, base_opts);
    CHECK_VERDICT_EQ(full.verdict, Verdict::kTargetReproduced);
    CHECK_TRUE(full.causal_one_minimal);
    CHECK_TRUE(full.interior_events_checked >= 1U);
    CHECK_TRUE(full.evals >= 2U);

    CausalReduceOptions opts = base_opts;
    opts.eval_budget = full.evals - 1U;  // Guaranteed exhaustion inside Stage 5 verify_interior
    const CausalReduceResult res = ReduceCausalTraceIndices(events, pred, opts);
    CHECK_VERDICT_EQ(res.verdict, Verdict::kBudgetExhausted);
    CHECK_TRUE(res.frontier_one_minimal);
    CHECK_FALSE(res.causal_one_minimal);
    CHECK_TRUE(res.interior_events_checked >= 1U);
    CHECK_EQ(res.evals, full.evals - 1U);
    CHECK_EQ(res.error.code, std::string("eval_budget_exhausted"));
  }

  // 3. CandidateCache limit exhaustion (max_cache_entries = 2) still produces exact 1-minimal
  // result.
  {
    std::vector<CpgEvent> events;
    events.push_back(MakeEvent(1U, 1U, 1U));
    events.push_back(MakeEvent(2U, 2U, 1U, {1U}));
    for (std::size_t i = 0U; i < 8U; ++i) {
      events.push_back(MakeEvent(static_cast<EventId>(10U + i), static_cast<ActorId>(10U + i), 1U));
    }
    auto pred = [&](std::span<const std::size_t> kept) {
      const auto ids = KeptEventIds(events, kept);
      return (ids.count(1U) && ids.count(2U))
                 ? MakePredResult(Verdict::kTargetReproduced, "c_sig", 0U)
                 : MakePredResult(Verdict::kClean);
    };
    CausalReduceOptions opts;
    opts.max_cache_entries = 2U;
    const CausalReduceResult res = ReduceCausalTraceIndices(events, pred, opts);
    CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
    CHECK_EQ(res.retained_indices.size(), std::size_t{2});
    AssertIndependentlyCausalOneMinimal(events, res, pred, opts.closure_mode);
  }

  // 4. Misleading folded_hint (has_fault set on noise block, false on failing block).
  {
    std::vector<CpgEvent> events;
    events.reserve(128U);
    for (std::size_t i = 0U; i < 128U; ++i) {
      CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), static_cast<ActorId>(i < 64U ? 1U : 2U),
                              static_cast<std::uint64_t>((i % 64U) + 1U), {}, CpgEventKind::kOp,
                              (i < 64U) ? "noise_marked_fault" : "real_bug");
      if (i == 10U) {
        ev.event_flags = replayfold::kCpgFlagInputTruncated;  // sets has_fault on noise block 0
      }
      events.push_back(std::move(ev));
    }
    FoldOptions fopts;
    fopts.mode = FoldMode::kBitIdentical;
    fopts.limits.block_events = 64U;
    fopts.limits.window_events = 64U;
    FoldedTrace folded;
    Diagnostic ferr;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(events, fopts, folded, ferr), Verdict::kClean);
    CHECK_TRUE(folded.LeafSummary(0U).has_fault);
    CHECK_FALSE(folded.LeafSummary(1U).has_fault);

    auto pred = [&](std::span<const std::size_t> kept) {
      const auto ids = KeptEventIds(events, kept);
      return (ids.count(120U) && ids.count(121U))
                 ? MakePredResult(Verdict::kTargetReproduced, "hint_sig", 0U)
                 : MakePredResult(Verdict::kClean);
    };
    CausalReduceOptions opts;
    opts.folded_hint = &folded;
    const CausalReduceResult res = ReduceCausalTraceIndices(events, pred, opts);
    CHECK_VERDICT_EQ(res.verdict, Verdict::kTargetReproduced);
    CHECK_EQ(res.target_signature, std::string("hint_sig"));
    AssertIndependentlyCausalOneMinimal(events, res, pred, opts.closure_mode);
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("closure_graph_helpers_and_cycle_safety", TestClosureGraphHelpersAndCycleSafety);
  RunTest("classic_chain_with_noise_and_closure_hook", TestClassicChainWithNoiseAndClosureHook);
  RunTest("competing_failure_rejection", TestCompetingFailureRejection);
  RunTest("unreferenced_global_counter_fallback", TestUnreferencedGlobalCounterFallback);
  RunTest("hdd_folded_block_hint", TestHddFoldedBlockHint);
  RunTest("discontinuity_gap_honesty_and_missing_dep", TestDiscontinuityGapHonestyAndMissingDep);
  RunTest("budget_cancel_empty_sig_cycle_cache_and_parity",
          TestBudgetCancelEmptySigCycleCacheAndParity);
  RunTest("stage5_skips_empty_candidate", TestStage5SkipsEmptyCandidate);
  RunTest("randomized_dag_causal_reduction", TestRandomizedDagCausalReduction);
  RunTest("audit_edge_gaps", TestAuditEdgeGaps);
  return replayfold::test::SummarizeAndExitCode("test_causal_reduce");
}
