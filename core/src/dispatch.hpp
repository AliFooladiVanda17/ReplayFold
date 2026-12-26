#pragma once

#include "replayfold/engine.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace replayfold {

struct BayGrant {
  std::string actor;
  ReservationId reservation_id = 0;

  bool operator==(const BayGrant&) const = default;
};

struct ReleaseRecord {
  std::string actor;
  std::string bay;
  ReservationId reservation_id = 0;

  bool operator==(const ReleaseRecord&) const = default;
};

struct InFlightReleaseInfo {
  EventId release_event_id = 0;
  std::string actor;
  std::string bay;
  ReservationId reservation_id = 0;
  std::optional<ReservationId> matched_active_res_id;
};

struct DispatchRuntimeState {
  // Absent bay key means free.
  std::map<std::string, BayGrant> dispatcher;
  // Supports multiple simultaneous local claims per bay so conflicts are observable.
  std::map<std::string, std::map<std::string, ReservationId>> local_claims;
  // Immutable record of delivered (non-dropped) RELEASE events.
  std::map<EventId, ReleaseRecord> delivered_releases;

  bool operator==(const DispatchRuntimeState&) const = default;
};

struct DispatchObserverState {
  std::set<ReservationId> seen_res_ids;
  std::map<std::string, BayGrant> ref_dispatcher;
  std::map<EventId, ReleaseRecord> delivered_releases;
  std::set<EventId> seen_event_ids;
  std::set<EventId> dropped_release_ids;
  std::set<EventId> non_release_ids;
  std::set<std::string> known_actors;
  std::set<std::string> known_bays;
  // Diagnostic-only causal ref of the most recent stale release that cleared
  // rt.dispatcher[bay] (never part of FailureKey or runtime equality).
  std::map<std::string, EventId> last_stale_clear_ref;
};

// Incremental Case B (model = "dispatch") stepper separating runtime state,
// independent observer legality/invariant state, and diagnostic metadata.
// Enables lockstep comparison in O(actors + bays + delivered_releases) memory
// when record_frames == false.
//
// State transitions per event (in canonical (tick, event_id) order):
// - REQUEST(a, b, r):
//   * Legality (observer): r <= 0 -> invalid_history (non_positive_reservation_id);
//     r in obs.seen_res_ids -> invalid_history (duplicate_reservation_id).
//     Inserts r into obs.seen_res_ids even when denied.
//   * Runtime: if rt.dispatcher[b] is free, atomically sets rt.dispatcher[b] = {a, r}
//     and rt.local_claims[b][a] = r (if a already had a prior claim on b, reports
//     outcome "granted_self_overwrite" / diagnostic "self_claim_overwritten" without
//     raising a two-rover conflict). If occupied, outcome is "denied".
//   * Observer reference: sets obs.ref_dispatcher[b] = {a, r} iff absent.
//   * Post-check: rt.local_claims[b].size() >= 2 -> conflicting_local_bay_claims.
// - RELEASE(a, b, r):
//   * fault == drop: no runtime or obs.ref_dispatcher transition; records event_id
//     in obs.dropped_release_ids; outcome "dropped_release".
//   * Otherwise: requires obs.ref_dispatcher[b] == {a, r} (else invalid_history,
//     release_without_matching_reservation). Clears obs.ref_dispatcher[b], records
//     immutable release in both delivered_releases maps, clears rt.local_claims[b][a]
//     if matching r, and clears rt.dispatcher[b] (faulty matches actor only; fixed
//     matches (actor, r)). Records stale clear ref if faulty cleared a mismatched r.
// - REDELIVER(actor, causal_ref = k):
//   * Legality (observer): k must exist in obs.delivered_releases (else invalid_history:
//     dropped_release_reference, non_release_reference, future_release_reference, or
//     missing_release_reference) and actor must match recorded sender (else
//     redeliver_actor_mismatch).
//   * Runtime: delivers only to rt.dispatcher[b] (never modifies rt.local_claims or
//     obs.ref_dispatcher). Free bay or different actor is a no-op. Same actor: faulty
//     clears ignoring r (recording last_stale_clear_ref[b] = k on mismatch); fixed
//     clears iff res_id == r.
//   * Post-check: rt.local_claims[b].size() >= 2 -> conflicting_local_bay_claims.
class DispatchMachine {
public:
  explicit DispatchMachine(const ReplayOptions& options);

  // Registers canonical trace events starting at `start_index` solely to
  // distinguish future_release_reference from missing_release_reference
  // diagnostics when a REDELIVER references an undelivered release ID.
  // Never affects legality or runtime transitions.
  void SetKnownTraceEvents(const std::vector<Event>& sorted_events, std::size_t start_index = 0U);

  // Advances one event. Returns false once the machine has halted/stopped.
  bool Step(const Event& ev, bool is_last, FramePolicySnapshot* out_snapshot);

  [[nodiscard]] std::string BuildStateJson(
      const std::optional<InFlightReleaseInfo>& in_flight = std::nullopt) const;

  [[nodiscard]] DispatchMachine Snapshot() const {
    return *this;
  }
  [[nodiscard]] bool IsHalted() const noexcept {
    return stopped_;
  }
  [[nodiscard]] bool stopped() const noexcept {
    return stopped_;
  }
  [[nodiscard]] bool internal_error() const noexcept {
    return internal_error_;
  }
  [[nodiscard]] const ReplayResult& result() const noexcept {
    return result_;
  }
  [[nodiscard]] ReplayResult& mutable_result() noexcept {
    return result_;
  }
  [[nodiscard]] const DispatchRuntimeState& runtime() const noexcept {
    return runtime_;
  }
  [[nodiscard]] const DispatchObserverState& observer() const noexcept {
    return observer_;
  }
  [[nodiscard]] const std::optional<InFlightReleaseInfo>& last_in_flight_release() const noexcept {
    return last_in_flight_release_;
  }

private:
  void CheckConflictOnBay(const Event& ev, const std::string& bay, FramePolicySnapshot* out_snap,
                          bool& halt_now);
  void SetInvalid(const Event& ev, const std::string& code, const std::string& message,
                  FramePolicySnapshot* out_snap);

  ReplayOptions options_;
  DispatchRuntimeState runtime_;
  DispatchObserverState observer_;
  std::vector<EventId> future_release_ids_;
  std::optional<InFlightReleaseInfo> last_in_flight_release_;
  ReplayResult result_;
  bool first_violation_seen_ = false;
  bool stopped_ = false;
  bool internal_error_ = false;
};

std::string SerializeDispatchStateJson(
    const DispatchRuntimeState& runtime, const std::set<std::string>& known_bays,
    const std::optional<InFlightReleaseInfo>& in_flight = std::nullopt);

std::vector<std::string> ComputeDispatchStateDiffKeys(const DispatchRuntimeState& faulty,
                                                      const DispatchRuntimeState& fixed);

ReplayResult ReplayDispatchTrace(const Trace& trace, const ReplayOptions& options);

}  // namespace replayfold
