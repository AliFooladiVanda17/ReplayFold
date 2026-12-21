#include "dispatch.hpp"

#include "json_strict.hpp"
#include "scheduler.hpp"

#include <algorithm>
#include <set>

namespace replayfold {
namespace {

std::string FormatOptionalReservationIdJson(const std::optional<ReservationId>& val) {
  if (!val.has_value()) {
    return "null";
  }
  return "\"" + Int64ToDecimal(*val) + "\"";
}

void EraseLocalClaimIfMatches(DispatchRuntimeState& rt, const std::string& bay,
                              const std::string& actor, ReservationId res_id) {
  const auto bay_it = rt.local_claims.find(bay);
  if (bay_it == rt.local_claims.end()) {
    return;
  }
  const auto actor_it = bay_it->second.find(actor);
  if (actor_it != bay_it->second.end() && actor_it->second == res_id) {
    bay_it->second.erase(actor_it);
    if (bay_it->second.empty()) {
      rt.local_claims.erase(bay_it);
    }
  }
}

}  // namespace

std::string SerializeDispatchStateJson(const DispatchRuntimeState& runtime,
                                       const std::set<std::string>& known_bays,
                                       const std::optional<InFlightReleaseInfo>& in_flight) {
  std::set<std::string> all_bays = known_bays;
  for (const auto& [bay, grant] : runtime.dispatcher) {
    (void)grant;
    all_bays.insert(bay);
  }
  for (const auto& [bay, claims] : runtime.local_claims) {
    (void)claims;
    all_bays.insert(bay);
  }

  std::string out;
  out.reserve(96U + all_bays.size() * 96U);
  out += "{\"dispatcher\":{";
  bool first_bay = true;
  for (const std::string& bay : all_bays) {
    if (!first_bay) {
      out.push_back(',');
    }
    first_bay = false;
    out.push_back('"');
    out += JsonEscapeString(bay);
    out += "\":";
    const auto it = runtime.dispatcher.find(bay);
    if (it == runtime.dispatcher.end()) {
      out += "null";
    } else {
      out += "{\"actor\":\"";
      out += JsonEscapeString(it->second.actor);
      out += "\",\"reservation_id\":\"";
      out += Int64ToDecimal(it->second.reservation_id);
      out += "\"}";
    }
  }

  out += "},\"local_claims\":{";
  first_bay = true;
  for (const std::string& bay : all_bays) {
    if (!first_bay) {
      out.push_back(',');
    }
    first_bay = false;
    out.push_back('"');
    out += JsonEscapeString(bay);
    out += "\":[";
    const auto it = runtime.local_claims.find(bay);
    if (it != runtime.local_claims.end()) {
      bool first_claim = true;
      for (const auto& [actor, res_id] : it->second) {
        if (!first_claim) {
          out.push_back(',');
        }
        first_claim = false;
        out += "{\"actor\":\"";
        out += JsonEscapeString(actor);
        out += "\",\"reservation_id\":\"";
        out += Int64ToDecimal(res_id);
        out += "\"}";
      }
    }
    out.push_back(']');
  }

  out += "},\"in_flight_release\":";
  if (!in_flight.has_value()) {
    out += "null";
  } else {
    out += "{\"release_event_id\":\"";
    out += Uint64ToDecimal(in_flight->release_event_id);
    out += "\",\"actor\":\"";
    out += JsonEscapeString(in_flight->actor);
    out += "\",\"bay\":\"";
    out += JsonEscapeString(in_flight->bay);
    out += "\",\"reservation_id\":\"";
    out += Int64ToDecimal(in_flight->reservation_id);
    out += "\",\"matched_active_res_id\":";
    out += FormatOptionalReservationIdJson(in_flight->matched_active_res_id);
    out.push_back('}');
  }
  out.push_back('}');
  return out;
}

std::vector<std::string> ComputeDispatchStateDiffKeys(const DispatchRuntimeState& faulty,
                                                      const DispatchRuntimeState& fixed) {
  std::set<std::string> bay_names;
  for (const auto& [bay, grant] : faulty.dispatcher) {
    (void)grant;
    bay_names.insert(bay);
  }
  for (const auto& [bay, grant] : fixed.dispatcher) {
    (void)grant;
    bay_names.insert(bay);
  }
  for (const auto& [bay, claims] : faulty.local_claims) {
    (void)claims;
    bay_names.insert(bay);
  }
  for (const auto& [bay, claims] : fixed.local_claims) {
    (void)claims;
    bay_names.insert(bay);
  }

  std::vector<std::string> diffs;
  for (const std::string& bay : bay_names) {
    const auto fd = faulty.dispatcher.find(bay);
    const auto xd = fixed.dispatcher.find(bay);
    const bool f_has_d = (fd != faulty.dispatcher.end());
    const bool x_has_d = (xd != fixed.dispatcher.end());
    if (f_has_d != x_has_d || (f_has_d && fd->second != xd->second)) {
      diffs.push_back("dispatcher." + bay);
    }

    const auto fc = faulty.local_claims.find(bay);
    const auto xc = fixed.local_claims.find(bay);
    const bool f_has_c = (fc != faulty.local_claims.end() && !fc->second.empty());
    const bool x_has_c = (xc != fixed.local_claims.end() && !xc->second.empty());
    if (f_has_c != x_has_c || (f_has_c && fc->second != xc->second)) {
      diffs.push_back("local_claims." + bay);
    }
  }

  if (faulty.delivered_releases != fixed.delivered_releases) {
    std::set<EventId> release_ids;
    for (const auto& [id, rec] : faulty.delivered_releases) {
      (void)rec;
      release_ids.insert(id);
    }
    for (const auto& [id, rec] : fixed.delivered_releases) {
      (void)rec;
      release_ids.insert(id);
    }
    for (const EventId id : release_ids) {
      const auto fr = faulty.delivered_releases.find(id);
      const auto xr = fixed.delivered_releases.find(id);
      const bool f_has = (fr != faulty.delivered_releases.end());
      const bool x_has = (xr != fixed.delivered_releases.end());
      if (f_has != x_has || (f_has && fr->second != xr->second)) {
        diffs.push_back("delivered_releases." + Uint64ToDecimal(id));
      }
    }
  }

  return diffs;
}

DispatchMachine::DispatchMachine(const ReplayOptions& options) : options_(options) {}

void DispatchMachine::SetKnownTraceEvents(const std::vector<Event>& sorted_events,
                                          std::size_t start_index) {
  future_release_ids_.clear();
  if (start_index >= sorted_events.size()) {
    return;
  }

  // future_release_ids_ is only consulted when handling REDELIVER.
  bool has_redeliver = false;
  for (std::size_t i = start_index; i < sorted_events.size(); ++i) {
    if (sorted_events[i].action == Action::kRedeliver) {
      has_redeliver = true;
      break;
    }
  }
  if (!has_redeliver) {
    return;
  }

  for (std::size_t i = start_index; i < sorted_events.size(); ++i) {
    const Event& ev = sorted_events[i];
    if (ev.action == Action::kRelease && !observer_.seen_event_ids.contains(ev.event_id)) {
      future_release_ids_.push_back(ev.event_id);
    }
  }
  std::sort(future_release_ids_.begin(), future_release_ids_.end());
  future_release_ids_.erase(std::unique(future_release_ids_.begin(), future_release_ids_.end()),
                            future_release_ids_.end());
}

std::string DispatchMachine::BuildStateJson(
    const std::optional<InFlightReleaseInfo>& in_flight) const {
  return SerializeDispatchStateJson(runtime_, observer_.known_bays, in_flight);
}

void DispatchMachine::SetInvalid(const Event& ev, const std::string& code,
                                 const std::string& message, FramePolicySnapshot* out_snap) {
  result_.verdict = Verdict::kInvalidHistory;
  result_.diagnostic = Diagnostic{code, message, 0U, 0U, ev.event_id};
  if (out_snap != nullptr) {
    out_snap->status = "invalid_event";
    out_snap->outcome = "invalid";
    out_snap->observer_violation = code;
    out_snap->observer_reason = message;
  }
}

void DispatchMachine::CheckConflictOnBay(const Event& ev, const std::string& bay,
                                         FramePolicySnapshot* out_snap, bool& halt_now) {
  const auto claims_it = runtime_.local_claims.find(bay);
  if (claims_it == runtime_.local_claims.end() || claims_it->second.size() < 2U) {
    return;
  }

  std::vector<ClaimPair> sorted_claims;
  sorted_claims.reserve(claims_it->second.size());
  for (const auto& [actor, res_id] : claims_it->second) {
    sorted_claims.push_back(ClaimPair{actor, res_id});
  }
  std::sort(sorted_claims.begin(), sorted_claims.end());

  if (out_snap != nullptr) {
    out_snap->observer_violation = "conflicting_local_bay_claims";
    out_snap->observer_reason = "two or more rovers hold active local claims for bay '" + bay + "'";
  }

  if (!first_violation_seen_) {
    first_violation_seen_ = true;
    FailureKey key;
    key.model = Model::kDispatch;
    key.invariant = "conflicting_local_bay_claims";
    key.trigger_event_id = ev.event_id;
    key.bay = bay;
    key.claims = sorted_claims;
    result_.failure_key = std::move(key);
    result_.verdict = Verdict::kTargetReproduced;
    result_.diagnostic = Diagnostic{
        "conflicting_local_bay_claims",
        "two or more rovers hold active local claims for bay '" + bay + "'", 0U, 0U, ev.event_id};

    // Diagnostic metadata is deliberately excluded from FailureKey equality.
    if (ev.action == Action::kRequest) {
      result_.challenger = ClaimPair{ev.actor, ev.reservation_id};
      for (const ClaimPair& pair : sorted_claims) {
        if (pair.actor != ev.actor) {
          result_.incumbent = pair;
          break;
        }
      }
    } else if (sorted_claims.size() >= 2U) {
      result_.incumbent = sorted_claims[0];
      result_.challenger = sorted_claims[1];
    }

    const auto stale_it = observer_.last_stale_clear_ref.find(bay);
    if (stale_it != observer_.last_stale_clear_ref.end()) {
      result_.stale_release_event_id = stale_it->second;
    }
  }

  if (!options_.validate_full_history) {
    if (out_snap != nullptr) {
      out_snap->status = "halted_after_violation";
    }
    halt_now = true;
  }
}

bool DispatchMachine::Step(const Event& ev, bool is_last, FramePolicySnapshot* out_snapshot) {
  if (stopped_) {
    return false;
  }

  last_in_flight_release_.reset();

  if (!observer_.known_actors.contains(ev.actor)) {
    if (observer_.known_actors.size() >= options_.max_actors) {
      result_.verdict = Verdict::kResourceExhaustion;
      result_.diagnostic = Diagnostic{
          "max_actors_exceeded", "trace exceeds configured max_actors limit", 0U, 0U, ev.event_id};
      stopped_ = true;
      return false;
    }
    observer_.known_actors.insert(ev.actor);
  }

  if (ev.action == Action::kRequest || ev.action == Action::kRelease) {
    if (!observer_.known_bays.contains(ev.bay)) {
      if (observer_.known_bays.size() >= options_.max_bays) {
        result_.verdict = Verdict::kResourceExhaustion;
        result_.diagnostic = Diagnostic{
            "max_bays_exceeded", "trace exceeds configured max_bays limit", 0U, 0U, ev.event_id};
        stopped_ = true;
        return false;
      }
      observer_.known_bays.insert(ev.bay);
    }
  }

  FramePolicySnapshot local_snap;
  FramePolicySnapshot& snap = (out_snapshot != nullptr) ? *out_snapshot : local_snap;
  if (out_snapshot != nullptr) {
    snap = FramePolicySnapshot{};
    snap.status = "running";
  }

  bool halt_now = false;
  bool stop_invalid = false;
  std::optional<InFlightReleaseInfo> frame_in_flight;

  observer_.seen_event_ids.insert(ev.event_id);

  switch (ev.action) {
    case Action::kRequest: {
      observer_.non_release_ids.insert(ev.event_id);
      if (ev.reservation_id <= 0) {
        SetInvalid(ev, "non_positive_reservation_id", "REQUEST reservation_id must be > 0",
                   out_snapshot != nullptr ? &snap : nullptr);
        stop_invalid = true;
        break;
      }
      if (observer_.seen_res_ids.contains(ev.reservation_id)) {
        SetInvalid(ev, "duplicate_reservation_id", "REQUEST reservation_id was already used",
                   out_snapshot != nullptr ? &snap : nullptr);
        stop_invalid = true;
        break;
      }
      // Record reservation_id globally even when the request is denied.
      observer_.seen_res_ids.insert(ev.reservation_id);

      const auto rt_disp_it = runtime_.dispatcher.find(ev.bay);
      bool granted = false;
      if (rt_disp_it == runtime_.dispatcher.end()) {
        granted = true;
        auto& bay_claims = runtime_.local_claims[ev.bay];
        const bool self_overwrite = bay_claims.contains(ev.actor);
        runtime_.dispatcher.emplace(ev.bay, BayGrant{ev.actor, ev.reservation_id});
        bay_claims[ev.actor] = ev.reservation_id;
        if (out_snapshot != nullptr) {
          if (self_overwrite) {
            snap.outcome = "granted_self_overwrite";
            snap.observer_reason = "self_claim_overwritten";
          } else {
            snap.outcome = "granted";
          }
        }
      } else {
        if (out_snapshot != nullptr) {
          snap.outcome = "denied";
        }
      }

      // Independent observer reference execution.
      if (!observer_.ref_dispatcher.contains(ev.bay)) {
        observer_.ref_dispatcher.emplace(ev.bay, BayGrant{ev.actor, ev.reservation_id});
      }

      CheckConflictOnBay(ev, ev.bay, out_snapshot != nullptr ? &snap : nullptr, halt_now);
      if (granted) {
        const auto claims_it = runtime_.local_claims.find(ev.bay);
        if (claims_it == runtime_.local_claims.end() || claims_it->second.size() < 2U) {
          observer_.last_stale_clear_ref.erase(ev.bay);
        }
      }
      break;
    }
    case Action::kRelease: {
      // Processed RELEASE events always land in dropped_release_ids or
      // delivered_releases (or halt on invalid), both checked before
      // future_release_ids_ during REDELIVER, so no vector erase is needed.
      if (ev.fault == FaultKind::kDrop) {
        observer_.dropped_release_ids.insert(ev.event_id);
        if (out_snapshot != nullptr) {
          snap.outcome = "dropped_release";
        }
        break;
      }

      const auto ref_it = observer_.ref_dispatcher.find(ev.bay);
      if (ref_it == observer_.ref_dispatcher.end() || ref_it->second.actor != ev.actor ||
          ref_it->second.reservation_id != ev.reservation_id) {
        SetInvalid(ev, "release_without_matching_reservation",
                   "RELEASE does not match active reference reservation on bay '" + ev.bay + "'",
                   out_snapshot != nullptr ? &snap : nullptr);
        stop_invalid = true;
        break;
      }

      observer_.ref_dispatcher.erase(ref_it);
      const ReleaseRecord rec{ev.actor, ev.bay, ev.reservation_id};
      runtime_.delivered_releases.emplace(ev.event_id, rec);
      observer_.delivered_releases.emplace(ev.event_id, rec);

      EraseLocalClaimIfMatches(runtime_, ev.bay, ev.actor, ev.reservation_id);

      const auto rt_disp_it = runtime_.dispatcher.find(ev.bay);
      if (rt_disp_it != runtime_.dispatcher.end()) {
        if (options_.policy == Policy::kFaulty) {
          if (rt_disp_it->second.actor == ev.actor) {
            if (rt_disp_it->second.reservation_id != ev.reservation_id) {
              observer_.last_stale_clear_ref[ev.bay] = ev.event_id;
              if (out_snapshot != nullptr) {
                snap.outcome = "released_stale_mismatch";
              }
            } else {
              observer_.last_stale_clear_ref.erase(ev.bay);
              if (out_snapshot != nullptr) {
                snap.outcome = "released";
              }
            }
            runtime_.dispatcher.erase(rt_disp_it);
          } else if (out_snapshot != nullptr) {
            snap.outcome = "released_dispatcher_noop";
          }
        } else {
          if (rt_disp_it->second.actor == ev.actor &&
              rt_disp_it->second.reservation_id == ev.reservation_id) {
            observer_.last_stale_clear_ref.erase(ev.bay);
            runtime_.dispatcher.erase(rt_disp_it);
            if (out_snapshot != nullptr) {
              snap.outcome = "released";
            }
          } else if (out_snapshot != nullptr) {
            snap.outcome = "released_dispatcher_noop";
          }
        }
      } else if (out_snapshot != nullptr) {
        snap.outcome = "released_dispatcher_noop";
      }

      CheckConflictOnBay(ev, ev.bay, out_snapshot != nullptr ? &snap : nullptr, halt_now);
      break;
    }
    case Action::kRedeliver: {
      observer_.non_release_ids.insert(ev.event_id);
      if (!ev.causal_ref.has_value()) {
        SetInvalid(ev, "missing_release_reference", "REDELIVER is missing causal_ref",
                   out_snapshot != nullptr ? &snap : nullptr);
        stop_invalid = true;
        break;
      }

      const EventId ref_id = *ev.causal_ref;
      const auto rel_it = observer_.delivered_releases.find(ref_id);
      if (rel_it == observer_.delivered_releases.end()) {
        if (observer_.dropped_release_ids.contains(ref_id)) {
          SetInvalid(ev, "dropped_release_reference",
                     "REDELIVER references a dropped RELEASE event",
                     out_snapshot != nullptr ? &snap : nullptr);
        } else if (observer_.non_release_ids.contains(ref_id)) {
          SetInvalid(ev, "non_release_reference", "REDELIVER references a non-RELEASE event",
                     out_snapshot != nullptr ? &snap : nullptr);
        } else if (std::binary_search(future_release_ids_.begin(), future_release_ids_.end(),
                                      ref_id)) {
          SetInvalid(ev, "future_release_reference",
                     "REDELIVER references a RELEASE event not yet delivered",
                     out_snapshot != nullptr ? &snap : nullptr);
        } else {
          SetInvalid(ev, "missing_release_reference",
                     "REDELIVER references an unknown RELEASE event",
                     out_snapshot != nullptr ? &snap : nullptr);
        }
        stop_invalid = true;
        break;
      }

      const ReleaseRecord& rec = rel_it->second;
      if (ev.actor != rec.actor) {
        SetInvalid(ev, "redeliver_actor_mismatch",
                   "REDELIVER actor does not match original sender of RELEASE",
                   out_snapshot != nullptr ? &snap : nullptr);
        stop_invalid = true;
        break;
      }

      InFlightReleaseInfo info;
      info.release_event_id = ref_id;
      info.actor = rec.actor;
      info.bay = rec.bay;
      info.reservation_id = rec.reservation_id;

      const auto rt_disp_it = runtime_.dispatcher.find(rec.bay);
      if (rt_disp_it != runtime_.dispatcher.end() && rt_disp_it->second.actor == rec.actor) {
        info.matched_active_res_id = rt_disp_it->second.reservation_id;
      }
      frame_in_flight = info;
      last_in_flight_release_ = info;

      // Deliver strictly to rt.dispatcher[bay]; never touch rt.local_claims or
      // obs.ref_dispatcher.
      if (rt_disp_it == runtime_.dispatcher.end() || rt_disp_it->second.actor != rec.actor) {
        if (out_snapshot != nullptr) {
          snap.outcome = "redeliver_noop";
        }
      } else if (options_.policy == Policy::kFaulty) {
        if (rt_disp_it->second.reservation_id != rec.reservation_id) {
          observer_.last_stale_clear_ref[rec.bay] = ref_id;
          if (out_snapshot != nullptr) {
            snap.outcome = "redeliver_stale_cleared";
          }
        } else if (out_snapshot != nullptr) {
          snap.outcome = "redeliver_matched_cleared";
        }
        runtime_.dispatcher.erase(rt_disp_it);
      } else {
        if (rt_disp_it->second.reservation_id == rec.reservation_id) {
          runtime_.dispatcher.erase(rt_disp_it);
          if (out_snapshot != nullptr) {
            snap.outcome = "redeliver_matched_cleared";
          }
        } else if (out_snapshot != nullptr) {
          snap.outcome = "redeliver_stale_ignored";
        }
      }

      CheckConflictOnBay(ev, rec.bay, out_snapshot != nullptr ? &snap : nullptr, halt_now);
      break;
    }
    case Action::kStep:
    case Action::kSave:
    case Action::kRestart: {
      result_.verdict = Verdict::kInternalError;
      result_.diagnostic =
          Diagnostic{"action_model_mismatch", "retry action received in dispatch simulator", 0U, 0U,
                     ev.event_id};
      internal_error_ = true;
      stopped_ = true;
      return false;
    }
  }

  result_.events_processed += 1ULL;

  if (out_snapshot != nullptr) {
    if (is_last && !halt_now && !stop_invalid && result_.verdict == Verdict::kClean) {
      snap.status = "clean_end";
    }
    snap.state_json = BuildStateJson(frame_in_flight);
  }

  if (halt_now || stop_invalid) {
    stopped_ = true;
  }
  return true;
}

ReplayResult ReplayDispatchTrace(const Trace& trace, const ReplayOptions& options) {
  std::vector<Event> events = trace.events;
  CanonicalizeOrder(events);

  const std::size_t effective_queue_limit = std::min(trace.header.queue_limit, options.queue_limit);
  Diagnostic queue_diag;
  if (CheckSimulatedQueueLimit(events, effective_queue_limit, queue_diag) != Verdict::kClean) {
    ReplayResult res;
    res.verdict = Verdict::kResourceExhaustion;
    res.diagnostic = std::move(queue_diag);
    return res;
  }

  DispatchMachine machine(options);
  machine.SetKnownTraceEvents(events);
  if (options.record_frames) {
    machine.mutable_result().frames.reserve(events.size());
  }

  for (std::size_t i = 0U; i < events.size(); ++i) {
    const bool is_last = (i + 1U == events.size());
    if (options.record_frames) {
      FramePolicySnapshot snap;
      if (!machine.Step(events[i], is_last, &snap)) {
        break;
      }
      machine.mutable_result().frames.push_back(std::move(snap));
    } else {
      if (!machine.Step(events[i], is_last, nullptr)) {
        break;
      }
    }
    if (machine.stopped()) {
      break;
    }
  }

  return std::move(machine.mutable_result());
}

}  // namespace replayfold
