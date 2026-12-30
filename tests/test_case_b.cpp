#include "test_harness.hpp"

#include "dispatch.hpp"
#include "reduce.hpp"
#include "replayfold/engine.hpp"
#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"
#include "scheduler.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::Action;
using replayfold::ClaimPair;
using replayfold::CompareTrace;
using replayfold::ComparisonResult;
using replayfold::Event;
using replayfold::EventId;
using replayfold::FailureKey;
using replayfold::FailureKeyToJson;
using replayfold::FaultKind;
using replayfold::GenerateDispatchTrace;
using replayfold::GenerateGoldenDispatchTrace;
using replayfold::GenerateResult;
using replayfold::GenerateWithProfile;
using replayfold::Model;
using replayfold::ParseResult;
using replayfold::ParseTraceJsonl;
using replayfold::Policy;
using replayfold::PredicateResult;
using replayfold::ReduceOptions;
using replayfold::ReduceSequence;
using replayfold::ReductionOutcome;
using replayfold::ReductionStrategy;
using replayfold::ReplayOptions;
using replayfold::ReplayResult;
using replayfold::ReplayTrace;
using replayfold::ReservationId;
using replayfold::SerializeComparisonJson;
using replayfold::SerializeReplayJson;
using replayfold::SerializeTraceJsonl;
using replayfold::Trace;
using replayfold::Verdict;

Event MakeRequest(EventId id, std::uint64_t tick, std::string actor, std::string bay,
                  ReservationId res_id, std::optional<std::uint64_t> emit_tick = std::nullopt) {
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
                  ReservationId res_id, FaultKind fault = FaultKind::kNone) {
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

Event MakeRedeliver(EventId id, std::uint64_t tick, std::string actor,
                    std::optional<EventId> causal_ref,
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

Trace MakeDispatchTrace(std::vector<Event> events, std::uint64_t seed = 17ULL) {
  Trace t;
  t.header.model = Model::kDispatch;
  t.header.seed = seed;
  t.header.event_count = events.size();
  t.header.ordered = false;
  t.events = std::move(events);
  return t;
}

std::vector<Event> GoldenEvents() {
  return {
      MakeRequest(1ULL, 1ULL, "A", "X", 11LL), MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
      MakeRequest(3ULL, 3ULL, "A", "X", 12LL), MakeRedeliver(4ULL, 4ULL, "A", 2ULL, 2ULL),
      MakeRequest(5ULL, 5ULL, "B", "X", 21LL),
  };
}

FailureKey GoldenFailureKey() {
  FailureKey k;
  k.model = Model::kDispatch;
  k.invariant = "conflicting_local_bay_claims";
  k.trigger_event_id = 5ULL;
  k.bay = "X";
  k.claims = {ClaimPair{"A", 12LL}, ClaimPair{"B", 21LL}};
  return k;
}

ReplayResult RunPolicy(const Trace& trace, Policy policy, bool full = false) {
  ReplayOptions opts;
  opts.policy = policy;
  opts.validate_full_history = full;
  opts.record_frames = true;
  return ReplayTrace(trace, opts);
}

std::vector<EventId> ExtractIds(const std::vector<Event>& events) {
  std::vector<EventId> ids;
  ids.reserve(events.size());
  for (const Event& ev : events) {
    ids.push_back(ev.event_id);
  }
  return ids;
}

// Independent black-box observer for Case B legality checks (strictly separate
// from DispatchMachine). Verifies RELEASE legality against canonical execution.
struct IndependentBayObserver {
  std::set<ReservationId> used_res_ids;
  std::map<std::string, std::pair<std::string, ReservationId>> canon_disp;
  std::map<EventId, std::tuple<std::string, std::string, ReservationId>> delivered_releases;

  Verdict Apply(const Event& ev) {
    if (ev.action == Action::kRequest) {
      if (ev.reservation_id <= 0 || used_res_ids.contains(ev.reservation_id)) {
        return Verdict::kInvalidHistory;
      }
      used_res_ids.insert(ev.reservation_id);
      if (!canon_disp.contains(ev.bay)) {
        canon_disp.emplace(ev.bay, std::make_pair(ev.actor, ev.reservation_id));
      }
      return Verdict::kClean;
    }
    if (ev.action == Action::kRelease) {
      if (ev.fault == FaultKind::kDrop) {
        return Verdict::kClean;
      }
      const auto it = canon_disp.find(ev.bay);
      if (it == canon_disp.end() || it->second.first != ev.actor ||
          it->second.second != ev.reservation_id) {
        return Verdict::kInvalidHistory;
      }
      canon_disp.erase(it);
      delivered_releases.emplace(ev.event_id, std::make_tuple(ev.actor, ev.bay, ev.reservation_id));
      return Verdict::kClean;
    }
    if (ev.action == Action::kRedeliver) {
      if (!ev.causal_ref.has_value()) {
        return Verdict::kInvalidHistory;
      }
      const auto it = delivered_releases.find(*ev.causal_ref);
      if (it == delivered_releases.end() || std::get<0>(it->second) != ev.actor) {
        return Verdict::kInvalidHistory;
      }
      return Verdict::kClean;
    }
    return Verdict::kInvalidHistory;
  }
};

void TestGoldenSequenceAndMetadata() {
  const Trace trace = MakeDispatchTrace(GoldenEvents());
  const ComparisonResult cmp =
      CompareTrace(trace, /*record_frames=*/true, /*validate_full_history=*/false);

  CHECK_EQ(cmp.faulty_verdict, Verdict::kTargetReproduced);
  CHECK_EQ(cmp.fixed_verdict, Verdict::kClean);
  CHECK_TRUE(cmp.first_divergence.has_value());
  CHECK_TRUE(cmp.first_violation.has_value());
  CHECK_TRUE(cmp.failure_key.has_value());

  if (cmp.first_divergence.has_value()) {
    CHECK_EQ(cmp.first_divergence->event_id, 4ULL);
    CHECK_EQ(cmp.first_divergence->tick, 4ULL);
  }
  if (cmp.first_violation.has_value()) {
    CHECK_EQ(cmp.first_violation->event_id, 5ULL);
    CHECK_EQ(cmp.first_violation->tick, 5ULL);
  }
  if (cmp.failure_key.has_value()) {
    CHECK_TRUE(*cmp.failure_key == GoldenFailureKey());
    CHECK_EQ(cmp.failure_key->claims.size(), 2U);
    if (cmp.failure_key->claims.size() == 2U) {
      CHECK_TRUE(cmp.failure_key->claims[0] == (ClaimPair{"A", 12LL}));
      CHECK_TRUE(cmp.failure_key->claims[1] == (ClaimPair{"B", 21LL}));
    }
  }

  // Diagnostic metadata excluded from FailureKey.
  CHECK_TRUE(cmp.stale_release_event_id.has_value());
  if (cmp.stale_release_event_id.has_value()) {
    CHECK_EQ(*cmp.stale_release_event_id, 2ULL);
  }
  CHECK_TRUE(cmp.incumbent.has_value() && *cmp.incumbent == (ClaimPair{"A", 12LL}));
  CHECK_TRUE(cmp.challenger.has_value() && *cmp.challenger == (ClaimPair{"B", 21LL}));

  // Frame 4 (index 3) is divergence; in_flight_release JSON carries both 11 and 12.
  CHECK_EQ(cmp.frames.size(), 5U);
  if (cmp.frames.size() == 5U) {
    CHECK_FALSE(cmp.frames[0].is_divergence);
    CHECK_FALSE(cmp.frames[1].is_divergence);
    CHECK_FALSE(cmp.frames[2].is_divergence);
    CHECK_TRUE(cmp.frames[3].is_divergence);
    CHECK_TRUE(cmp.frames[4].is_violation);

    const std::string& f4_json = cmp.frames[3].faulty.state_json;
    const std::string& x4_json = cmp.frames[3].fixed.state_json;
    CHECK_TRUE(f4_json.find(R"("in_flight_release":{)") != std::string::npos);
    CHECK_TRUE(f4_json.find(R"("release_event_id":"2")") != std::string::npos);
    CHECK_TRUE(f4_json.find(R"("reservation_id":"11")") != std::string::npos);
    CHECK_TRUE(f4_json.find(R"("matched_active_res_id":"12")") != std::string::npos);
    CHECK_TRUE(x4_json.find(R"("reservation_id":"11")") != std::string::npos);
    CHECK_TRUE(x4_json.find(R"("matched_active_res_id":"12")") != std::string::npos);
    // Faulty dispatcher is free after event 4; fixed retains A/12.
    CHECK_TRUE(f4_json.find(R"("dispatcher":{"X":null})") != std::string::npos);
    CHECK_TRUE(x4_json.find(R"("dispatcher":{"X":{"actor":"A","reservation_id":"12"}})") !=
               std::string::npos);
  }

  // Verify ReplayTrace carries identical metadata.
  const ReplayResult rr = RunPolicy(trace, Policy::kFaulty);
  CHECK_EQ(rr.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(rr.stale_release_event_id.has_value() && *rr.stale_release_event_id == 2ULL);
  CHECK_TRUE(rr.incumbent.has_value() && *rr.incumbent == (ClaimPair{"A", 12LL}));
  CHECK_TRUE(rr.challenger.has_value() && *rr.challenger == (ClaimPair{"B", 21LL}));

  // Verify canonical claim sorting when incumbent is "B" and challenger is "A".
  const Trace reversed_actors = MakeDispatchTrace({
      MakeRequest(1ULL, 1ULL, "B", "X", 11LL),
      MakeRelease(2ULL, 2ULL, "B", "X", 11LL),
      MakeRequest(3ULL, 3ULL, "B", "X", 12LL),
      MakeRedeliver(4ULL, 4ULL, "B", 2ULL, 2ULL),
      MakeRequest(5ULL, 5ULL, "A", "X", 21LL),
  });
  const ReplayResult rr_ba = RunPolicy(reversed_actors, Policy::kFaulty);
  CHECK_EQ(rr_ba.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(rr_ba.failure_key.has_value());
  if (rr_ba.failure_key.has_value()) {
    CHECK_EQ(rr_ba.failure_key->claims.size(), 2U);
    if (rr_ba.failure_key->claims.size() == 2U) {
      CHECK_TRUE(rr_ba.failure_key->claims[0] == (ClaimPair{"A", 21LL}));
      CHECK_TRUE(rr_ba.failure_key->claims[1] == (ClaimPair{"B", 12LL}));
    }
  }
  CHECK_TRUE(rr_ba.incumbent.has_value() && *rr_ba.incumbent == (ClaimPair{"B", 12LL}));
  CHECK_TRUE(rr_ba.challenger.has_value() && *rr_ba.challenger == (ClaimPair{"A", 21LL}));

  // GenerateGoldenDispatchTrace matches contract golden trace.
  const Trace gen = GenerateGoldenDispatchTrace();
  CHECK_EQ(gen.events.size(), 5U);
  CHECK_TRUE(ExtractIds(gen.events) == (std::vector<EventId>{1ULL, 2ULL, 3ULL, 4ULL, 5ULL}));

  // Check JSON serializers include metadata fields.
  const std::string comp_json = SerializeComparisonJson(cmp, trace);
  const std::string rep_json = SerializeReplayJson(rr, Model::kDispatch, Policy::kFaulty);
  CHECK_TRUE(comp_json.find(R"("invariant":"conflicting_local_bay_claims")") != std::string::npos);
  CHECK_TRUE(comp_json.find(R"("stale_release_event_id":"2")") != std::string::npos);
  CHECK_TRUE(rep_json.find(R"("stale_release_event_id":"2")") != std::string::npos);

  // Reversed input order produces identical outcome.
  std::vector<Event> rev = GoldenEvents();
  std::reverse(rev.begin(), rev.end());
  const ComparisonResult cmp_rev = CompareTrace(MakeDispatchTrace(rev), true, false);
  CHECK_EQ(cmp_rev.faulty_verdict, Verdict::kTargetReproduced);
  CHECK_EQ(cmp_rev.fixed_verdict, Verdict::kClean);
  CHECK_TRUE(cmp_rev.first_divergence.has_value() && cmp_rev.first_divergence->event_id == 4ULL);
  CHECK_TRUE(cmp_rev.first_violation.has_value() && cmp_rev.first_violation->event_id == 5ULL);
}

void TestSingleDeletionsAll32SubsequencesAndEmpty() {
  // Empty history is clean under both policies.
  const Trace empty = MakeDispatchTrace({});
  CHECK_EQ(RunPolicy(empty, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(RunPolicy(empty, Policy::kFixed).verdict, Verdict::kClean);

  const std::vector<Event> golden = GoldenEvents();
  const std::array<Verdict, 5> expected_del = {
      Verdict::kInvalidHistory, Verdict::kInvalidHistory, Verdict::kClean,
      Verdict::kClean,          Verdict::kClean,
  };

  for (std::size_t drop = 0U; drop < golden.size(); ++drop) {
    std::vector<Event> cand;
    for (std::size_t i = 0U; i < golden.size(); ++i) {
      if (i != drop) {
        cand.push_back(golden[i]);
      }
    }
    const Trace t = MakeDispatchTrace(cand);
    CHECK_EQ(RunPolicy(t, Policy::kFaulty).verdict, expected_del[drop]);
    CHECK_EQ(RunPolicy(t, Policy::kFixed).verdict, expected_del[drop]);
  }

  std::map<Verdict, int> faulty_counts;
  std::map<Verdict, int> fixed_counts;
  std::vector<std::vector<EventId>> faulty_hits;
  std::vector<std::vector<EventId>> fixed_hits;

  for (std::size_t mask = 0U; mask < (1U << 5U); ++mask) {
    std::vector<Event> sub;
    std::vector<EventId> ids;
    for (std::size_t i = 0U; i < 5U; ++i) {
      if ((mask >> i) & 1U) {
        sub.push_back(golden[i]);
        ids.push_back(golden[i].event_id);
      }
    }
    const Trace t = MakeDispatchTrace(sub);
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

  CHECK_EQ(faulty_counts[Verdict::kInvalidHistory], 16);
  CHECK_EQ(faulty_counts[Verdict::kClean], 15);
  CHECK_EQ(faulty_counts[Verdict::kTargetReproduced], 1);
  CHECK_EQ(faulty_hits.size(), 1U);
  if (faulty_hits.size() == 1U) {
    CHECK_TRUE(faulty_hits[0] == (std::vector<EventId>{1ULL, 2ULL, 3ULL, 4ULL, 5ULL}));
  }

  CHECK_EQ(fixed_counts[Verdict::kInvalidHistory], 16);
  CHECK_EQ(fixed_counts[Verdict::kClean], 16);
  CHECK_EQ(fixed_counts[Verdict::kTargetReproduced], 0);
  CHECK_TRUE(fixed_hits.empty());
}

void TestInvalidReferencesActorMismatchAndReleaseLegality() {
  // missing_release_reference (ID never appears).
  const ReplayResult missing_ref =
      RunPolicy(MakeDispatchTrace({MakeRedeliver(1ULL, 1ULL, "A", 99ULL)}), Policy::kFaulty);
  CHECK_EQ(missing_ref.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(missing_ref.diagnostic.code, std::string("missing_release_reference"));

  // Missing causal_ref field (direct struct construction).
  const ReplayResult null_ref =
      RunPolicy(MakeDispatchTrace({MakeRedeliver(1ULL, 1ULL, "A", std::nullopt)}), Policy::kFaulty);
  CHECK_EQ(null_ref.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(null_ref.diagnostic.code, std::string("missing_release_reference"));

  // future_release_reference.
  const ReplayResult future_ref = RunPolicy(MakeDispatchTrace({
                                                MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                                                MakeRedeliver(2ULL, 2ULL, "A", 3ULL),
                                                MakeRelease(3ULL, 3ULL, "A", "X", 11LL),
                                            }),
                                            Policy::kFaulty);
  CHECK_EQ(future_ref.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(future_ref.diagnostic.code, std::string("future_release_reference"));

  // non_release_reference (referencing REQUEST, and referencing REDELIVER).
  const ReplayResult non_rel_req = RunPolicy(MakeDispatchTrace({
                                                 MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                                                 MakeRedeliver(2ULL, 2ULL, "A", 1ULL),
                                             }),
                                             Policy::kFaulty);
  CHECK_EQ(non_rel_req.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(non_rel_req.diagnostic.code, std::string("non_release_reference"));

  const ReplayResult non_rel_self = RunPolicy(MakeDispatchTrace({
                                                  MakeRedeliver(1ULL, 1ULL, "A", 1ULL),
                                              }),
                                              Policy::kFaulty);
  CHECK_EQ(non_rel_self.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(non_rel_self.diagnostic.code, std::string("non_release_reference"));

  // dropped_release_reference.
  const ReplayResult dropped_ref =
      RunPolicy(MakeDispatchTrace({
                    MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                    MakeRelease(2ULL, 2ULL, "A", "X", 11LL, FaultKind::kDrop),
                    MakeRedeliver(3ULL, 3ULL, "A", 2ULL),
                }),
                Policy::kFaulty);
  CHECK_EQ(dropped_ref.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(dropped_ref.diagnostic.code, std::string("dropped_release_reference"));

  // redeliver_actor_mismatch.
  const ReplayResult actor_mismatch = RunPolicy(MakeDispatchTrace({
                                                    MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                                                    MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
                                                    MakeRedeliver(3ULL, 3ULL, "B", 2ULL),
                                                }),
                                                Policy::kFaulty);
  CHECK_EQ(actor_mismatch.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(actor_mismatch.diagnostic.code, std::string("redeliver_actor_mismatch"));

  // Direct RELEASE without matching reservation (free bay, wrong actor, wrong bay, wrong res_id).
  const std::array<Trace, 4> bad_releases = {
      MakeDispatchTrace({MakeRelease(1ULL, 1ULL, "A", "X", 11LL)}),
      MakeDispatchTrace(
          {MakeRequest(1ULL, 1ULL, "A", "X", 11LL), MakeRelease(2ULL, 2ULL, "B", "X", 11LL)}),
      MakeDispatchTrace(
          {MakeRequest(1ULL, 1ULL, "A", "X", 11LL), MakeRelease(2ULL, 2ULL, "A", "Y", 11LL)}),
      MakeDispatchTrace(
          {MakeRequest(1ULL, 1ULL, "A", "X", 11LL), MakeRelease(2ULL, 2ULL, "A", "X", 12LL)}),
  };
  for (const Trace& t : bad_releases) {
    const ReplayResult r = RunPolicy(t, Policy::kFaulty);
    CHECK_EQ(r.verdict, Verdict::kInvalidHistory);
    CHECK_EQ(r.diagnostic.code, std::string("release_without_matching_reservation"));
  }

  // Legal RELEASE after faulty stale REDELIVER (checked against independent observer!).
  const std::vector<Event> release_after_stale = {
      MakeRequest(1ULL, 1ULL, "A", "X", 11LL), MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
      MakeRequest(3ULL, 3ULL, "A", "X", 12LL), MakeRedeliver(4ULL, 4ULL, "A", 2ULL, 2ULL),
      MakeRelease(5ULL, 5ULL, "A", "X", 12LL),
  };
  IndependentBayObserver obs;
  for (const Event& ev : release_after_stale) {
    CHECK_EQ(obs.Apply(ev), Verdict::kClean);
  }
  const ComparisonResult cmp_rel =
      CompareTrace(MakeDispatchTrace(release_after_stale), true, false);
  CHECK_EQ(cmp_rel.faulty_verdict, Verdict::kClean);
  CHECK_EQ(cmp_rel.fixed_verdict, Verdict::kClean);
  CHECK_TRUE(cmp_rel.first_divergence.has_value() && cmp_rel.first_divergence->event_id == 4ULL);
  CHECK_FALSE(cmp_rel.first_violation.has_value());
  CHECK_EQ(cmp_rel.frames.size(), 5U);
  if (cmp_rel.frames.size() == 5U) {
    CHECK_EQ(cmp_rel.frames[4].faulty.outcome, std::string("released_dispatcher_noop"));
    CHECK_EQ(cmp_rel.frames[4].fixed.outcome, std::string("released"));
    // Both policies end with empty local claims and empty dispatcher.
    CHECK_TRUE(cmp_rel.frames[4].faulty.state_json.find(R"("local_claims":{"X":[]})") !=
               std::string::npos);
  }

  // REDELIVER to free bay or bay held by another actor -> clean no-op under both policies.
  const Trace redeliver_free = MakeDispatchTrace({
      MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
      MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
      MakeRedeliver(3ULL, 3ULL, "A", 2ULL),
  });
  CHECK_EQ(CompareTrace(redeliver_free, true, false).first_divergence.has_value(), false);
  CHECK_EQ(RunPolicy(redeliver_free, Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(RunPolicy(redeliver_free, Policy::kFixed).verdict, Verdict::kClean);

  const Trace redeliver_other_actor = MakeDispatchTrace({
      MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
      MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
      MakeRequest(3ULL, 3ULL, "B", "X", 21LL),
      MakeRedeliver(4ULL, 4ULL, "A", 2ULL),
  });
  const ComparisonResult cmp_other = CompareTrace(redeliver_other_actor, true, false);
  CHECK_FALSE(cmp_other.first_divergence.has_value());
  CHECK_EQ(cmp_other.faulty_verdict, Verdict::kClean);
  CHECK_EQ(cmp_other.fixed_verdict, Verdict::kClean);
}

void TestSelfOverwriteMultiBayLargeIdsAndInvalidIds() {
  // Self-overwrite: REQUEST A X 13 after stale REDELIVER 2 is divergence, NOT conflict.
  const Trace self_ow = MakeDispatchTrace({
      MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
      MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
      MakeRequest(3ULL, 3ULL, "A", "X", 12LL),
      MakeRedeliver(4ULL, 4ULL, "A", 2ULL),
      MakeRequest(5ULL, 5ULL, "A", "X", 13LL),
  });
  const ComparisonResult cmp_ow = CompareTrace(self_ow, true, false);
  CHECK_EQ(cmp_ow.faulty_verdict, Verdict::kClean);
  CHECK_EQ(cmp_ow.fixed_verdict, Verdict::kClean);
  CHECK_TRUE(cmp_ow.first_divergence.has_value() && cmp_ow.first_divergence->event_id == 4ULL);
  CHECK_FALSE(cmp_ow.first_violation.has_value());
  CHECK_EQ(cmp_ow.frames.size(), 5U);
  if (cmp_ow.frames.size() == 5U) {
    CHECK_EQ(cmp_ow.frames[4].faulty.outcome, std::string("granted_self_overwrite"));
    CHECK_EQ(cmp_ow.frames[4].faulty.observer_reason, std::string("self_claim_overwritten"));
    CHECK_EQ(cmp_ow.frames[4].fixed.outcome, std::string("denied"));
    CHECK_TRUE(cmp_ow.frames[4].faulty.state_json.find(
                   R"("local_claims":{"X":[{"actor":"A","reservation_id":"13"}]})") !=
               std::string::npos);
    CHECK_TRUE(cmp_ow.frames[4].fixed.state_json.find(
                   R"("local_claims":{"X":[{"actor":"A","reservation_id":"12"}]})") !=
               std::string::npos);
  }

  // Multiple bays held simultaneously by one rover.
  const Trace multi_bay = MakeDispatchTrace({
      MakeRequest(1ULL, 1ULL, "A", "X", 11LL),  // A claims X
      MakeRequest(2ULL, 2ULL, "A", "Y", 12LL),  // A claims Y
      MakeRelease(3ULL, 3ULL, "A", "X", 11LL),  // A releases X
      MakeRequest(4ULL, 4ULL, "A", "X", 13LL),  // A re-claims X
      MakeRedeliver(5ULL, 5ULL, "A", 3ULL),     // clears X only, never Y
      MakeRequest(6ULL, 6ULL, "B", "Y", 21LL),  // Y still occupied by A -> denied
      MakeRequest(7ULL, 7ULL, "B", "X", 22LL),  // X wrongly freed -> conflict on X
  });
  const ReplayResult rr_mb = RunPolicy(multi_bay, Policy::kFaulty);
  CHECK_EQ(rr_mb.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(rr_mb.failure_key.has_value());
  if (rr_mb.failure_key.has_value()) {
    CHECK_EQ(rr_mb.failure_key->bay, std::string("X"));
    CHECK_EQ(rr_mb.failure_key->trigger_event_id, 7ULL);
  }
  CHECK_EQ(RunPolicy(multi_bay, Policy::kFixed).verdict, Verdict::kClean);

  // >2^53 reservation IDs round-trip cleanly through JSONL and ReplayTrace.
  constexpr ReservationId kAbove53 = 9007199254740993LL;
  constexpr ReservationId kI64Max = std::numeric_limits<ReservationId>::max();
  const Trace big = MakeDispatchTrace({
      MakeRequest(1ULL, 1ULL, "A", "X", kAbove53),
      MakeRelease(2ULL, 2ULL, "A", "X", kAbove53),
      MakeRequest(3ULL, 3ULL, "A", "X", kAbove53 + 1LL),
      MakeRedeliver(4ULL, 4ULL, "A", 2ULL),
      MakeRequest(5ULL, 5ULL, "B", "X", kI64Max),
  });
  const std::string big_jsonl = SerializeTraceJsonl(big);
  const ParseResult parsed = ParseTraceJsonl(big_jsonl);
  CHECK_EQ(parsed.verdict, Verdict::kClean);
  CHECK_TRUE(parsed.trace.has_value());
  if (parsed.trace.has_value()) {
    const ReplayResult r_big = RunPolicy(*parsed.trace, Policy::kFaulty);
    CHECK_EQ(r_big.verdict, Verdict::kTargetReproduced);
    CHECK_TRUE(r_big.failure_key.has_value());
    if (r_big.failure_key.has_value()) {
      CHECK_TRUE(r_big.failure_key->claims[0] == (ClaimPair{"A", kAbove53 + 1LL}));
      CHECK_TRUE(r_big.failure_key->claims[1] == (ClaimPair{"B", kI64Max}));
      const std::string key_json = FailureKeyToJson(*r_big.failure_key);
      CHECK_TRUE(key_json.find("9007199254740994") != std::string::npos);
      CHECK_TRUE(key_json.find("9223372036854775807") != std::string::npos);
    }
    CHECK_EQ(RunPolicy(*parsed.trace, Policy::kFixed).verdict, Verdict::kClean);
  }

  // non_positive_reservation_id on REQUEST (0, -1, INT64_MIN).
  for (const ReservationId bad :
       std::array<ReservationId, 3>{0, -1, std::numeric_limits<ReservationId>::min()}) {
    const ReplayResult r_bad =
        RunPolicy(MakeDispatchTrace({MakeRequest(1ULL, 1ULL, "A", "X", bad)}), Policy::kFaulty);
    CHECK_EQ(r_bad.verdict, Verdict::kInvalidHistory);
    CHECK_EQ(r_bad.diagnostic.code, std::string("non_positive_reservation_id"));
  }

  // duplicate_reservation_id even after denial (and after release).
  const ReplayResult dup_after_deny =
      RunPolicy(MakeDispatchTrace({
                    MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                    MakeRequest(2ULL, 2ULL, "B", "X", 12LL),  // denied, still retires 12
                    MakeRequest(3ULL, 3ULL, "B", "Y", 12LL),  // reused 12 -> invalid
                }),
                Policy::kFaulty);
  CHECK_EQ(dup_after_deny.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(dup_after_deny.diagnostic.code, std::string("duplicate_reservation_id"));

  const ReplayResult dup_after_release = RunPolicy(MakeDispatchTrace({
                                                       MakeRequest(1ULL, 1ULL, "A", "X", 11LL),
                                                       MakeRelease(2ULL, 2ULL, "A", "X", 11LL),
                                                       MakeRequest(3ULL, 3ULL, "A", "X", 11LL),
                                                   }),
                                                   Policy::kFaulty);
  CHECK_EQ(dup_after_release.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(dup_after_release.diagnostic.code, std::string("duplicate_reservation_id"));
}

void TestSingleRoverFilterAndCompetingCounterexample2() {
  // Single-rover filter loses collision (both A-only and B-only are clean).
  const std::vector<Event> golden = GoldenEvents();
  std::vector<Event> only_a;
  std::vector<Event> only_b;
  for (const Event& ev : golden) {
    if (ev.actor == "A") {
      only_a.push_back(ev);
    } else if (ev.actor == "B") {
      only_b.push_back(ev);
    }
  }
  CHECK_EQ(only_a.size(), 4U);
  CHECK_EQ(only_b.size(), 1U);
  CHECK_EQ(RunPolicy(MakeDispatchTrace(only_a), Policy::kFaulty).verdict, Verdict::kClean);
  CHECK_EQ(RunPolicy(MakeDispatchTrace(only_b), Policy::kFaulty).verdict, Verdict::kClean);

  // Competing failure Counterexample #2: deleting earlier release flips incumbent
  // on identical trigger_event_id, bay, and challenger -> different_failure!
  const GenerateResult gen = GenerateWithProfile(Model::kDispatch, 17ULL, 7ULL, 2U, "competing");
  CHECK_EQ(gen.verdict, Verdict::kClean);
  CHECK_TRUE(gen.trace.has_value());
  if (gen.trace.has_value()) {
    const Trace& full = *gen.trace;
    CHECK_EQ(full.events.size(), 7U);
    const ReplayResult r_full = RunPolicy(full, Policy::kFaulty);
    CHECK_EQ(r_full.verdict, Verdict::kTargetReproduced);
    CHECK_TRUE(r_full.failure_key.has_value());
    CHECK_EQ(RunPolicy(full, Policy::kFixed).verdict, Verdict::kClean);

    // Delete event at index 3 (REL A X 12).
    std::vector<Event> without_rel12;
    for (std::size_t i = 0U; i < full.events.size(); ++i) {
      if (i != 3U) {
        without_rel12.push_back(full.events[i]);
      }
    }
    const ReplayResult r_alt = RunPolicy(MakeDispatchTrace(without_rel12), Policy::kFaulty);
    CHECK_EQ(r_alt.verdict, Verdict::kTargetReproduced);
    CHECK_TRUE(r_alt.failure_key.has_value());
    if (r_full.failure_key.has_value() && r_alt.failure_key.has_value()) {
      CHECK_EQ(r_full.failure_key->trigger_event_id, r_alt.failure_key->trigger_event_id);
      CHECK_EQ(r_full.failure_key->bay, r_alt.failure_key->bay);
      CHECK_TRUE(r_full.challenger == r_alt.challenger);
      CHECK_TRUE(r_full.incumbent.has_value() && r_full.incumbent->reservation_id == 13LL);
      CHECK_TRUE(r_alt.incumbent.has_value() && r_alt.incumbent->reservation_id == 12LL);
      CHECK_FALSE(*r_full.failure_key == *r_alt.failure_key);

      // Reducer MUST classify removing REL A X 12 as kDifferentFailure!
      ReduceOptions sd;
      sd.strategy = ReductionStrategy::kSingleDelete;
      const auto red = ReduceSequence(
          full.events, *r_full.failure_key,
          [&](const std::vector<Event>& cand) -> PredicateResult<FailureKey> {
            ReplayOptions opts;
            opts.policy = Policy::kFaulty;
            const ReplayResult rr = ReplayTrace(MakeDispatchTrace(cand), opts);
            return {rr.verdict, rr.failure_key, 1ULL, rr.diagnostic.code};
          },
          FailureKeyToJson, [](const Event& e) noexcept { return e.event_id; }, sd);
      CHECK_EQ(static_cast<int>(red.outcome),
               static_cast<int>(ReductionOutcome::kVerified1Minimal));
      bool saw_different_failure = false;
      for (const auto& check : red.single_deletion_checks) {
        if (check.retained_event_id == full.events[3].event_id) {
          CHECK_EQ(check.removal_status, Verdict::kDifferentFailure);
          saw_different_failure = true;
        }
      }
      CHECK_TRUE(saw_different_failure);
    }
  }
}

void TestWarehouse100RoversReductionLimitsAndValidateFullHistory() {
  // 100-rover warehouse determinism + 100 distinct actors + ddmin/hierarchical reduction to 5.
  const GenerateResult g1 = GenerateDispatchTrace(17ULL, 512ULL);
  const GenerateResult g2 = GenerateDispatchTrace(17ULL, 512ULL);
  CHECK_EQ(g1.verdict, Verdict::kClean);
  CHECK_EQ(g2.verdict, Verdict::kClean);
  CHECK_TRUE(g1.trace.has_value() && g2.trace.has_value());
  if (g1.trace.has_value() && g2.trace.has_value()) {
    const std::string s1 = SerializeTraceJsonl(*g1.trace);
    const std::string s2 = SerializeTraceJsonl(*g2.trace);
    CHECK_EQ(s1, s2);
    CHECK_EQ(g1.trace->events.size(), 512U);

    std::set<std::string> actors;
    for (const Event& ev : g1.trace->events) {
      actors.insert(ev.actor);
    }
    CHECK_EQ(actors.size(), 100U);

    const ReplayResult base_f = RunPolicy(*g1.trace, Policy::kFaulty);
    CHECK_EQ(base_f.verdict, Verdict::kTargetReproduced);
    CHECK_TRUE(base_f.failure_key.has_value());
    CHECK_EQ(RunPolicy(*g1.trace, Policy::kFixed).verdict, Verdict::kClean);

    if (base_f.failure_key.has_value()) {
      const FailureKey target = *base_f.failure_key;
      const auto pred = [&](const std::vector<Event>& cand) -> PredicateResult<FailureKey> {
        ReplayOptions opts;
        opts.policy = Policy::kFaulty;
        const ReplayResult rr = ReplayTrace(MakeDispatchTrace(cand), opts);
        return {rr.verdict, rr.failure_key, 1ULL, rr.diagnostic.code};
      };
      const auto id_of = [](const Event& e) noexcept { return e.event_id; };

      ReduceOptions dd_opts;
      dd_opts.strategy = ReductionStrategy::kDdmin;
      const auto dd =
          ReduceSequence(g1.trace->events, target, pred, FailureKeyToJson, id_of, dd_opts);

      ReduceOptions hier_opts;
      hier_opts.strategy = ReductionStrategy::kHierarchical;
      const auto hr =
          ReduceSequence(g1.trace->events, target, pred, FailureKeyToJson, id_of, hier_opts);

      CHECK_EQ(static_cast<int>(dd.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
      CHECK_TRUE(dd.one_minimal_verified);
      CHECK_EQ(dd.reduced_count, 5U);
      CHECK_EQ(static_cast<int>(hr.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
      CHECK_TRUE(hr.one_minimal_verified);
      CHECK_EQ(hr.reduced_count, 5U);
      CHECK_TRUE(ExtractIds(dd.reduced_items) == ExtractIds(hr.reduced_items));
      CHECK_EQ(dd.single_deletion_checks.size(), 5U);
      if (dd.single_deletion_checks.size() == 5U) {
        CHECK_EQ(dd.single_deletion_checks[0].removal_status, Verdict::kInvalidHistory);
        CHECK_EQ(dd.single_deletion_checks[1].removal_status, Verdict::kInvalidHistory);
        CHECK_EQ(dd.single_deletion_checks[2].removal_status, Verdict::kClean);
        CHECK_EQ(dd.single_deletion_checks[3].removal_status, Verdict::kClean);
        CHECK_EQ(dd.single_deletion_checks[4].removal_status, Verdict::kClean);
      }

      // Cold JSONL re-import verification on reduced 5-event trace.
      Trace reduced_trace = MakeDispatchTrace(dd.reduced_items);
      const ParseResult cold_parse = ParseTraceJsonl(SerializeTraceJsonl(reduced_trace));
      CHECK_EQ(cold_parse.verdict, Verdict::kClean);
      CHECK_TRUE(cold_parse.trace.has_value());
      if (cold_parse.trace.has_value()) {
        const ReplayResult cold_f = RunPolicy(*cold_parse.trace, Policy::kFaulty);
        CHECK_EQ(cold_f.verdict, Verdict::kTargetReproduced);
        CHECK_TRUE(cold_f.failure_key.has_value() && *cold_f.failure_key == target);
        CHECK_EQ(RunPolicy(*cold_parse.trace, Policy::kFixed).verdict, Verdict::kClean);
      }
    }
  }

  // max_bays and max_actors resource limits -> kResourceExhaustion.
  const Trace three_bays = MakeDispatchTrace({
      MakeRequest(1ULL, 1ULL, "A", "B1", 1LL),
      MakeRequest(2ULL, 2ULL, "A", "B2", 2LL),
      MakeRequest(3ULL, 3ULL, "A", "B3", 3LL),
  });
  ReplayOptions bay_lim;
  bay_lim.policy = Policy::kFaulty;
  bay_lim.max_bays = 2U;
  const ReplayResult r_bay = ReplayTrace(three_bays, bay_lim);
  CHECK_EQ(r_bay.verdict, Verdict::kResourceExhaustion);
  CHECK_EQ(r_bay.diagnostic.code, std::string("max_bays_exceeded"));

  const Trace three_actors = MakeDispatchTrace({
      MakeRequest(1ULL, 1ULL, "A", "B1", 1LL),
      MakeRequest(2ULL, 2ULL, "B", "B2", 2LL),
      MakeRequest(3ULL, 3ULL, "C", "B3", 3LL),
  });
  ReplayOptions actor_lim;
  actor_lim.policy = Policy::kFaulty;
  actor_lim.max_actors = 2U;
  const ReplayResult r_actor = ReplayTrace(three_actors, actor_lim);
  CHECK_EQ(r_actor.verdict, Verdict::kResourceExhaustion);
  CHECK_EQ(r_actor.diagnostic.code, std::string("max_actors_exceeded"));

  // validate_full_history=true preserves first FailureKey while catching trailing invalid event.
  std::vector<Event> with_trailing_invalid = GoldenEvents();
  with_trailing_invalid.push_back(MakeRelease(6ULL, 6ULL, "B", "X", 21LL));  // invalid vs obs!
  const Trace t_inv = MakeDispatchTrace(with_trailing_invalid);

  const ReplayResult stop = RunPolicy(t_inv, Policy::kFaulty, /*full=*/false);
  CHECK_EQ(stop.verdict, Verdict::kTargetReproduced);
  CHECK_EQ(stop.events_processed, 5ULL);
  CHECK_TRUE(stop.failure_key.has_value() && *stop.failure_key == GoldenFailureKey());

  const ReplayResult full = RunPolicy(t_inv, Policy::kFaulty, /*full=*/true);
  CHECK_EQ(full.verdict, Verdict::kInvalidHistory);
  CHECK_EQ(full.diagnostic.code, std::string("release_without_matching_reservation"));
  CHECK_EQ(full.diagnostic.event_id, 6ULL);
  CHECK_TRUE(full.failure_key.has_value() && *full.failure_key == GoldenFailureKey());

  // Trailing valid events (including a second conflict on bay Y) preserve first FailureKey.
  std::vector<Event> with_second_conflict = GoldenEvents();
  with_second_conflict.push_back(MakeRelease(6ULL, 6ULL, "A", "X", 12LL));  // legal per observer
  with_second_conflict.push_back(MakeRequest(7ULL, 7ULL, "C", "Y", 31LL));
  with_second_conflict.push_back(MakeRelease(8ULL, 8ULL, "C", "Y", 31LL));
  with_second_conflict.push_back(MakeRequest(9ULL, 9ULL, "C", "Y", 32LL));
  with_second_conflict.push_back(MakeRedeliver(10ULL, 10ULL, "C", 8ULL));
  with_second_conflict.push_back(MakeRequest(11ULL, 11ULL, "D", "Y", 41LL));
  const ReplayResult full_valid =
      RunPolicy(MakeDispatchTrace(with_second_conflict), Policy::kFaulty, /*full=*/true);
  CHECK_EQ(full_valid.verdict, Verdict::kTargetReproduced);
  CHECK_TRUE(full_valid.failure_key.has_value() && *full_valid.failure_key == GoldenFailureKey());
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("golden_sequence_and_metadata", TestGoldenSequenceAndMetadata);
  RunTest("single_deletions_all_32_subsequences_and_empty",
          TestSingleDeletionsAll32SubsequencesAndEmpty);
  RunTest("invalid_references_actor_mismatch_and_release_legality",
          TestInvalidReferencesActorMismatchAndReleaseLegality);
  RunTest("self_overwrite_multi_bay_large_ids_and_invalid_ids",
          TestSelfOverwriteMultiBayLargeIdsAndInvalidIds);
  RunTest("single_rover_filter_and_competing_counterexample_2",
          TestSingleRoverFilterAndCompetingCounterexample2);
  RunTest("warehouse_100_rovers_reduction_limits_and_validate_full_history",
          TestWarehouse100RoversReductionLimitsAndValidateFullHistory);
  return replayfold::test::SummarizeAndExitCode("test_case_b");
}
