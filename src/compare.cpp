#include "compare.hpp"

#include "dispatch.hpp"
#include "json_strict.hpp"
#include "rover.hpp"
#include "scheduler.hpp"

#include <algorithm>
#include <set>

namespace replayfold {
namespace {

std::string StringArrayToJson(const std::vector<std::string>& items) {
  std::string out = "[";
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    out.push_back('"');
    out += JsonEscapeString(items[i]);
    out.push_back('"');
  }
  out.push_back(']');
  return out;
}

std::string FramePolicySnapshotToJson(const FramePolicySnapshot& snap) {
  std::string out;
  out.reserve(160U + snap.state_json.size());
  out += "{\"status\":\"";
  out += JsonEscapeString(snap.status);
  out += "\",\"outcome\":\"";
  out += JsonEscapeString(snap.outcome);
  out += "\",\"observer_violation\":\"";
  out += JsonEscapeString(snap.observer_violation);
  out += "\",\"observer_reason\":\"";
  out += JsonEscapeString(snap.observer_reason);
  out += "\",\"state_diff_keys\":";
  out += StringArrayToJson(snap.state_diff_keys);
  out += ",\"state\":";
  out += snap.state_json.empty() ? "null" : snap.state_json;
  out.push_back('}');
  return out;
}

std::string JoinStrings(const std::vector<std::string>& items, std::string_view sep) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0U) {
      out += sep;
    }
    out += items[i];
  }
  return out;
}

FramePolicySnapshot MakeHaltedSnapshot(Verdict policy_verdict) {
  FramePolicySnapshot snap;
  if (policy_verdict == Verdict::kInvalidHistory) {
    snap.status = "invalid_event";
  } else if (policy_verdict == Verdict::kResourceExhaustion) {
    snap.status = "resource_exhaustion";
  } else {
    snap.status = "halted_after_violation";
  }
  snap.outcome = "halted";
  snap.state_json = "null";
  return snap;
}

template <typename MachineT, typename DiffFn>
void RunLockstepCompare(ComparisonResult& comp, const std::vector<Event>& sorted_events,
                        MachineT& faulty_machine, MachineT& fixed_machine, bool record_frames,
                        DiffFn&& compute_diff_keys) {
  if (record_frames) {
    comp.frames.reserve(sorted_events.size());
  }

  // Lockstep execution keeps non-frame comparisons strictly bounded in state size.
  for (std::size_t i = 0U; i < sorted_events.size(); ++i) {
    const Event& ev = sorted_events[i];
    const bool is_last = (i + 1U == sorted_events.size());

    FramePolicySnapshot faulty_snap;
    FramePolicySnapshot fixed_snap;
    const bool faulty_ran =
        faulty_machine.Step(ev, is_last, record_frames ? &faulty_snap : nullptr);
    const bool fixed_ran =
        fixed_machine.Step(ev, is_last, record_frames ? &fixed_snap : nullptr);

    if (!faulty_ran && !fixed_ran) {
      break;
    }

    std::vector<std::string> diff_keys;
    bool is_div = false;
    if (faulty_ran && fixed_ran && !faulty_machine.internal_error() &&
        !fixed_machine.internal_error()) {
      diff_keys = compute_diff_keys(faulty_machine.runtime(), fixed_machine.runtime());
      if (!diff_keys.empty()) {
        is_div = true;
        if (!comp.first_divergence.has_value()) {
          comp.first_divergence = DivergenceInfo{
              ev.event_id, ev.tick, i,
              "runtime state diverged on: " + JoinStrings(diff_keys, ", ")};
        }
      }
    }

    if (!comp.first_violation.has_value() && faulty_ran &&
        faulty_machine.result().failure_key.has_value() &&
        faulty_machine.result().failure_key->trigger_event_id == ev.event_id) {
      const std::string summary =
          record_frames && !faulty_snap.observer_violation.empty()
              ? (faulty_snap.observer_violation + ": " + faulty_snap.observer_reason)
              : faulty_machine.result().failure_key->invariant;
      comp.first_violation = DivergenceInfo{ev.event_id, ev.tick, i, summary};
    }

    if (record_frames) {
      ComparisonFrame frame;
      frame.display_index = i;
      frame.event = ev;
      frame.is_divergence = is_div;

      if (faulty_ran) {
        faulty_snap.state_diff_keys = diff_keys;
        frame.is_violation =
            !faulty_snap.observer_violation.empty() && faulty_snap.status != "invalid_event";
        frame.faulty = std::move(faulty_snap);
      } else {
        frame.faulty = MakeHaltedSnapshot(faulty_machine.result().verdict);
      }

      if (fixed_ran) {
        fixed_snap.state_diff_keys = diff_keys;
        frame.fixed = std::move(fixed_snap);
      } else {
        frame.fixed = MakeHaltedSnapshot(fixed_machine.result().verdict);
      }

      comp.frames.push_back(std::move(frame));
    }
  }

  comp.faulty_verdict = faulty_machine.result().verdict;
  comp.fixed_verdict = fixed_machine.result().verdict;
  comp.failure_key = faulty_machine.result().failure_key;
  comp.stale_release_event_id = faulty_machine.result().stale_release_event_id;
  comp.incumbent = faulty_machine.result().incumbent;
  comp.challenger = faulty_machine.result().challenger;
  if (comp.faulty_verdict == Verdict::kInternalError) {
    comp.diagnostic = faulty_machine.result().diagnostic;
  } else if (comp.fixed_verdict == Verdict::kInternalError) {
    comp.diagnostic = fixed_machine.result().diagnostic;
  } else {
    comp.diagnostic = faulty_machine.result().diagnostic;
  }
}

}  // namespace

std::string SerializeEventPayloadJson(const Event& event) {
  std::string out = "{";
  switch (event.action) {
    case Action::kStep:
      out += "\"command_id\":\"";
      out += Int64ToDecimal(event.command_id);
      out.push_back('"');
      break;
    case Action::kSave:
    case Action::kRestart:
    case Action::kRedeliver:
      break;
    case Action::kRequest:
    case Action::kRelease:
      out += "\"bay\":\"";
      out += JsonEscapeString(event.bay);
      out += "\",\"reservation_id\":\"";
      out += Int64ToDecimal(event.reservation_id);
      out.push_back('"');
      break;
  }
  out.push_back('}');
  return out;
}

std::string DivergenceInfoToJson(const std::optional<DivergenceInfo>& info) {
  if (!info.has_value()) {
    return "null";
  }
  std::string out;
  out.reserve(128U);
  out += "{\"event_id\":\"";
  out += Uint64ToDecimal(info->event_id);
  out += "\",\"tick\":\"";
  out += Uint64ToDecimal(info->tick);
  out += "\",\"frame_index\":";
  out += Uint64ToDecimal(static_cast<std::uint64_t>(info->frame_index));
  out += ",\"summary\":\"";
  out += JsonEscapeString(info->summary);
  out += "\"}";
  return out;
}

std::string DiagnosticToJson(const Diagnostic& diag) {
  if (diag.code.empty()) {
    return "null";
  }
  std::string out;
  out.reserve(128U);
  out += "{\"code\":\"";
  out += JsonEscapeString(diag.code);
  out += "\",\"message\":\"";
  out += JsonEscapeString(diag.message);
  out += "\",\"line\":";
  out += Uint64ToDecimal(static_cast<std::uint64_t>(diag.line));
  out += ",\"col\":";
  out += Uint64ToDecimal(static_cast<std::uint64_t>(diag.col));
  out += ",\"event_id\":\"";
  out += Uint64ToDecimal(diag.event_id);
  out += "\"}";
  return out;
}

std::string OptionalEventIdToJson(const std::optional<EventId>& id) {
  if (!id.has_value()) {
    return "null";
  }
  return "\"" + Uint64ToDecimal(*id) + "\"";
}

std::string OptionalClaimPairToJson(const std::optional<ClaimPair>& claim) {
  if (!claim.has_value()) {
    return "null";
  }
  std::string out = "{\"actor\":\"";
  out += JsonEscapeString(claim->actor);
  out += "\",\"reservation_id\":\"";
  out += Int64ToDecimal(claim->reservation_id);
  out += "\"}";
  return out;
}

ComparisonResult CompareTrace(const Trace& trace, bool record_frames, bool validate_full_history) {
  ComparisonResult comp;

  std::vector<Event> sorted_events = trace.events;
  CanonicalizeOrder(sorted_events);

  std::set<std::string> actor_set;
  std::set<std::string> bay_set;
  for (const Event& ev : sorted_events) {
    actor_set.insert(ev.actor);
    if (trace.header.model == Model::kDispatch &&
        (ev.action == Action::kRequest || ev.action == Action::kRelease)) {
      bay_set.insert(ev.bay);
    }
  }
  comp.actors.assign(actor_set.begin(), actor_set.end());
  comp.bays.assign(bay_set.begin(), bay_set.end());

  if (trace.header.model == Model::kDispatch) {
    comp.initial_faulty_json = R"({"dispatcher":{},"local_claims":{},"in_flight_release":null})";
    comp.initial_fixed_json = R"({"dispatcher":{},"local_claims":{},"in_flight_release":null})";
  } else {
    comp.initial_faulty_json = R"({"actors":{}})";
    comp.initial_fixed_json = R"({"actors":{}})";
  }

  const Limits defaults;
  const std::size_t effective_queue_limit =
      std::min(trace.header.queue_limit, defaults.max_queue_limit);
  Diagnostic queue_diag;
  if (CheckSimulatedQueueLimit(sorted_events, effective_queue_limit, queue_diag) !=
      Verdict::kClean) {
    comp.faulty_verdict = Verdict::kResourceExhaustion;
    comp.fixed_verdict = Verdict::kResourceExhaustion;
    comp.diagnostic = std::move(queue_diag);
    return comp;
  }

  ReplayOptions faulty_opts;
  faulty_opts.policy = Policy::kFaulty;
  faulty_opts.validate_full_history = validate_full_history;
  faulty_opts.record_frames = record_frames;
  faulty_opts.queue_limit = effective_queue_limit;
  faulty_opts.max_actors = defaults.max_actors;
  faulty_opts.max_bays = defaults.max_bays;

  ReplayOptions fixed_opts = faulty_opts;
  fixed_opts.policy = Policy::kFixed;

  if (trace.header.model == Model::kDispatch) {
    DispatchMachine faulty_machine(faulty_opts);
    DispatchMachine fixed_machine(fixed_opts);
    faulty_machine.SetKnownTraceEvents(sorted_events);
    fixed_machine.SetKnownTraceEvents(sorted_events);
    RunLockstepCompare(comp, sorted_events, faulty_machine, fixed_machine, record_frames,
                       ComputeDispatchStateDiffKeys);
  } else {
    RetryMachine faulty_machine(faulty_opts);
    RetryMachine fixed_machine(fixed_opts);
    RunLockstepCompare(comp, sorted_events, faulty_machine, fixed_machine, record_frames,
                       ComputeRetryStateDiffKeys);
  }

  return comp;
}

std::string SerializeReplayJson(const ReplayResult& result, Model model, Policy policy) {
  std::string out;
  out.reserve(320U);
  out += "{\"model\":\"";
  out += JsonEscapeString(ToString(model));
  out += "\",\"policy\":\"";
  out += JsonEscapeString(ToString(policy));
  out += "\",\"verdict\":\"";
  out += JsonEscapeString(ToString(result.verdict));
  out += "\",\"exit_code\":";
  out += Int64ToDecimal(static_cast<std::int64_t>(ReplayExitCode(result.verdict)));
  out += ",\"events_processed\":\"";
  out += Uint64ToDecimal(result.events_processed);
  out += "\",\"failure_key\":";
  out += result.failure_key.has_value() ? FailureKeyToJson(*result.failure_key) : "null";
  out += ",\"stale_release_event_id\":";
  out += OptionalEventIdToJson(result.stale_release_event_id);
  out += ",\"incumbent\":";
  out += OptionalClaimPairToJson(result.incumbent);
  out += ",\"challenger\":";
  out += OptionalClaimPairToJson(result.challenger);
  out += ",\"diagnostic\":";
  out += DiagnosticToJson(result.diagnostic);
  out.push_back('}');
  return out;
}

std::string SerializeComparisonJson(const ComparisonResult& result, const Trace& trace,
                                    const std::string& reduction_json, bool static_precomputed) {
  std::string out;
  out.reserve(512U + result.frames.size() * 384U);

  const std::size_t total_events = trace.events.size();
  const std::size_t omitted_count =
      (total_events > result.frames.size()) ? (total_events - result.frames.size()) : 0U;
  const bool windowed = (omitted_count > 0U);

  out += "{\"schema\":\"replayfold.report\",\"schema_version\":";
  out += Uint64ToDecimal(kReportSchemaVersion);
  out += ",\"metadata\":{\"tool_version\":\"";
  out += JsonEscapeString(kToolVersion);
  out += "\",\"model\":\"";
  out += JsonEscapeString(ToString(trace.header.model));
  out += "\",\"trace_schema_version\":";
  out += Uint64ToDecimal(kTraceSchemaVersion);
  out += ",\"seed\":\"";
  out += Uint64ToDecimal(trace.header.seed);
  out += "\",\"policies\":[\"faulty\",\"fixed\"],\"original_event_count\":";
  out += Uint64ToDecimal(static_cast<std::uint64_t>(total_events));
  out += ",\"reduced_event_count\":";
  out += Uint64ToDecimal(static_cast<std::uint64_t>(total_events));
  out += ",\"static_precomputed\":";
  out += static_precomputed ? "true" : "false";
  out += ",\"sampling\":{\"windowed\":";
  out += windowed ? "true" : "false";
  out += ",\"strategy\":\"";
  out += windowed ? "partial" : "full";
  out += "\",\"omitted_count\":";
  out += Uint64ToDecimal(static_cast<std::uint64_t>(omitted_count));
  std::vector<Event> canonical_events = trace.events;
  CanonicalizeOrder(canonical_events);
  out += ",\"preserved_event_ids\":[";
  for (std::size_t i = 0; i < canonical_events.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    out.push_back('"');
    out += Uint64ToDecimal(canonical_events[i].event_id);
    out.push_back('"');
  }
  out += "]}}";

  out += ",\"verdict\":{\"faulty_verdict\":\"";
  out += JsonEscapeString(ToString(result.faulty_verdict));
  out += "\",\"fixed_verdict\":\"";
  out += JsonEscapeString(ToString(result.fixed_verdict));
  out += "\",\"failure_key\":";
  out += result.failure_key.has_value() ? FailureKeyToJson(*result.failure_key) : "null";
  out += ",\"stale_release_event_id\":";
  out += OptionalEventIdToJson(result.stale_release_event_id);
  out += ",\"incumbent\":";
  out += OptionalClaimPairToJson(result.incumbent);
  out += ",\"challenger\":";
  out += OptionalClaimPairToJson(result.challenger);
  out += ",\"first_divergence\":";
  out += DivergenceInfoToJson(result.first_divergence);
  out += ",\"first_violation\":";
  out += DivergenceInfoToJson(result.first_violation);
  out.push_back('}');

  out += ",\"entities\":{\"actors\":";
  out += StringArrayToJson(result.actors);
  out += ",\"bays\":";
  out += StringArrayToJson(result.bays);
  out.push_back('}');

  out += ",\"initial_state\":{\"faulty\":";
  out += result.initial_faulty_json.empty() ? "{}" : result.initial_faulty_json;
  out += ",\"fixed\":";
  out += result.initial_fixed_json.empty() ? "{}" : result.initial_fixed_json;
  out.push_back('}');

  out += ",\"frames\":[";
  for (std::size_t i = 0; i < result.frames.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    const ComparisonFrame& fr = result.frames[i];
    out += "{\"display_index\":";
    out += Uint64ToDecimal(static_cast<std::uint64_t>(fr.display_index));
    out += ",\"event_id\":\"";
    out += Uint64ToDecimal(fr.event.event_id);
    out += "\",\"tick\":\"";
    out += Uint64ToDecimal(fr.event.tick);
    out += "\",\"emit_tick\":";
    if (fr.event.emit_tick.has_value()) {
      out.push_back('"');
      out += Uint64ToDecimal(*fr.event.emit_tick);
      out.push_back('"');
    } else {
      out += "null";
    }
    out += ",\"actor\":\"";
    out += JsonEscapeString(fr.event.actor);
    out += "\",\"action\":\"";
    out += JsonEscapeString(ToString(fr.event.action));
    out += "\",\"payload\":";
    out += SerializeEventPayloadJson(fr.event);
    out += ",\"causal_ref\":";
    if (fr.event.causal_ref.has_value()) {
      out.push_back('"');
      out += Uint64ToDecimal(*fr.event.causal_ref);
      out.push_back('"');
    } else {
      out += "null";
    }
    out += ",\"fault\":";
    if (fr.event.fault != FaultKind::kNone) {
      out.push_back('"');
      out += JsonEscapeString(ToString(fr.event.fault));
      out.push_back('"');
    } else {
      out += "null";
    }
    out += ",\"is_divergence\":";
    out += fr.is_divergence ? "true" : "false";
    out += ",\"is_violation\":";
    out += fr.is_violation ? "true" : "false";
    out += ",\"faulty\":";
    out += FramePolicySnapshotToJson(fr.faulty);
    out += ",\"fixed\":";
    out += FramePolicySnapshotToJson(fr.fixed);
    out.push_back('}');
  }
  out.push_back(']');

  out += ",\"reduction\":";
  out += reduction_json.empty() ? "null" : reduction_json;
  out.push_back('}');
  return out;
}

}  // namespace replayfold
