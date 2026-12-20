#include "rover.hpp"

#include "dispatch.hpp"
#include "json_strict.hpp"
#include "scheduler.hpp"

#include <algorithm>
#include <limits>
#include <set>

namespace replayfold {
namespace {

std::string FormatOptionalInt64Json(const std::optional<CommandId>& val) {
  if (!val.has_value()) {
    return "null";
  }
  return "\"" + Int64ToDecimal(*val) + "\"";
}

}  // namespace

std::string SerializeRetryActorsJson(const RetryActorMap& actors) {
  std::string out;
  out.reserve(32U + actors.size() * 96U);
  out += "{\"actors\":{";
  bool first = true;
  for (const auto& [actor, st] : actors) {
    if (!first) {
      out.push_back(',');
    }
    first = false;
    out.push_back('"');
    out += JsonEscapeString(actor);
    out += "\":{\"position\":\"";
    out += Uint64ToDecimal(st.position);
    out += "\",\"last_cmd_id\":";
    out += FormatOptionalInt64Json(st.last_cmd_id);
    out += ",\"checkpoint\":";
    if (!st.checkpoint.has_value()) {
      out += "null";
    } else {
      out += "{\"position\":\"";
      out += Uint64ToDecimal(st.checkpoint->position);
      out += "\",\"last_cmd_id\":";
      out += FormatOptionalInt64Json(st.checkpoint->last_cmd_id);
      out.push_back('}');
    }
    out.push_back('}');
  }
  out += "}}";
  return out;
}

std::vector<std::string> ComputeRetryStateDiffKeys(const RetryActorMap& faulty,
                                                   const RetryActorMap& fixed) {
  std::set<std::string> actor_names;
  for (const auto& [k, v] : faulty) {
    (void)v;
    actor_names.insert(k);
  }
  for (const auto& [k, v] : fixed) {
    (void)v;
    actor_names.insert(k);
  }

  std::vector<std::string> diffs;
  const RoverRuntimeState default_state{};
  for (const std::string& name : actor_names) {
    const auto fit = faulty.find(name);
    const auto xit = fixed.find(name);
    const RoverRuntimeState& f = (fit != faulty.end()) ? fit->second : default_state;
    const RoverRuntimeState& x = (xit != fixed.end()) ? xit->second : default_state;

    const std::string prefix = "actors." + name + ".";
    if (f.position != x.position) {
      diffs.push_back(prefix + "position");
    }
    if (f.last_cmd_id != x.last_cmd_id) {
      diffs.push_back(prefix + "last_cmd_id");
    }
    if (f.checkpoint != x.checkpoint) {
      diffs.push_back(prefix + "checkpoint");
    }
  }
  return diffs;
}

RetryMachine::RetryMachine(const ReplayOptions& options) : options_(options) {}

std::string RetryMachine::BuildStateJson() const {
  return SerializeRetryActorsJson(runtime_);
}

bool RetryMachine::Step(const Event& ev, bool is_last, FramePolicySnapshot* out_snapshot) {
  if (stopped_) {
    return false;
  }

  auto obs_it = observer_.find(ev.actor);
  if (obs_it == observer_.end()) {
    if (observer_.size() >= options_.max_actors) {
      result_.verdict = Verdict::kResourceExhaustion;
      result_.diagnostic = Diagnostic{"max_actors_exceeded",
                                      "trace exceeds configured max_actors limit", 0U, 0U,
                                      ev.event_id};
      stopped_ = true;
      return false;
    }
    obs_it = observer_.emplace(ev.actor, RoverObserverState{}).first;
  }

  FramePolicySnapshot local_snap;
  FramePolicySnapshot& snap = (out_snapshot != nullptr) ? *out_snapshot : local_snap;
  if (out_snapshot != nullptr) {
    snap = FramePolicySnapshot{};
    snap.status = "running";
  }

  bool halt_now = false;
  bool stop_invalid = false;
  bool stop_overflow = false;

  if (ev.fault == FaultKind::kDrop) {
    if (out_snapshot != nullptr) {
      snap.outcome = "dropped";
    }
  } else {
    RoverObserverState& obs = obs_it->second;
    RoverRuntimeState& rt = runtime_[ev.actor];

    switch (ev.action) {
      case Action::kStep: {
        if (ev.command_id <= 0) {
          result_.verdict = Verdict::kInvalidHistory;
          result_.diagnostic = Diagnostic{"non_positive_command_id", "STEP command_id must be > 0",
                                          0U, 0U, ev.event_id};
          if (out_snapshot != nullptr) {
            snap.status = "invalid_event";
            snap.outcome = "invalid";
            snap.observer_violation = "non_positive_command_id";
            snap.observer_reason = result_.diagnostic.message;
          }
          stop_invalid = true;
          break;
        }
        if (obs.last_cmd_id.has_value() && ev.command_id < *obs.last_cmd_id) {
          result_.verdict = Verdict::kInvalidHistory;
          result_.diagnostic =
              Diagnostic{"lower_command_id",
                         "STEP command_id is lower than last delivered command_id", 0U, 0U,
                         ev.event_id};
          if (out_snapshot != nullptr) {
            snap.status = "invalid_event";
            snap.outcome = "invalid";
            snap.observer_violation = "lower_command_id";
            snap.observer_reason = result_.diagnostic.message;
          }
          stop_invalid = true;
          break;
        }

        if (obs.last_cmd_id.has_value() && ev.command_id == *obs.last_cmd_id) {
          // Retry of most recent command.
          const std::uint64_t pos_before = rt.position;
          if (rt.last_cmd_id.has_value() && *rt.last_cmd_id == ev.command_id) {
            if (out_snapshot != nullptr) {
              snap.outcome = "retry_noop";
            }
          } else {
            if (rt.position == std::numeric_limits<std::uint64_t>::max()) {
              result_.verdict = Verdict::kResourceExhaustion;
              result_.diagnostic =
                  Diagnostic{"position_overflow", "rover position counter overflowed uint64", 0U,
                             0U, ev.event_id};
              if (out_snapshot != nullptr) {
                snap.status = "resource_exhaustion";
                snap.outcome = "overflow";
                snap.observer_violation = "position_overflow";
                snap.observer_reason = result_.diagnostic.message;
              }
              stop_overflow = true;
              break;
            }
            rt.position += 1ULL;
            rt.last_cmd_id = ev.command_id;
            if (out_snapshot != nullptr) {
              snap.outcome = "retry_advanced";
            }
          }

          if (rt.position != pos_before) {
            if (out_snapshot != nullptr) {
              snap.observer_violation = "duplicate_command_moved";
              snap.observer_reason = "duplicate command_id caused rover position to advance";
            }
            if (!first_violation_seen_) {
              first_violation_seen_ = true;
              FailureKey key;
              key.model = Model::kRetry;
              key.invariant = "duplicate_command_moved";
              key.trigger_event_id = ev.event_id;
              key.actor = ev.actor;
              key.command_id = ev.command_id;
              result_.failure_key = std::move(key);
              result_.verdict = Verdict::kTargetReproduced;
              result_.diagnostic = Diagnostic{"duplicate_command_moved",
                                              "duplicate command_id moved rover again", 0U, 0U,
                                              ev.event_id};
            }
            if (!options_.validate_full_history) {
              if (out_snapshot != nullptr) {
                snap.status = "halted_after_violation";
              }
              halt_now = true;
            }
          }
        } else {
          // New strictly higher command (or first command for this actor).
          if (rt.position == std::numeric_limits<std::uint64_t>::max() ||
              obs.expected_pos == std::numeric_limits<std::uint64_t>::max()) {
            result_.verdict = Verdict::kResourceExhaustion;
            result_.diagnostic =
                Diagnostic{"position_overflow", "rover position counter overflowed uint64", 0U, 0U,
                           ev.event_id};
            if (out_snapshot != nullptr) {
              snap.status = "resource_exhaustion";
              snap.outcome = "overflow";
              snap.observer_violation = "position_overflow";
              snap.observer_reason = result_.diagnostic.message;
            }
            stop_overflow = true;
            break;
          }
          rt.position += 1ULL;
          rt.last_cmd_id = ev.command_id;
          obs.last_cmd_id = ev.command_id;
          obs.expected_pos += 1ULL;
          obs.checkpoint_fresh = false;
          if (out_snapshot != nullptr) {
            snap.outcome = "step_advanced";
          }
        }
        break;
      }
      case Action::kSave: {
        if (ev.fault == FaultKind::kInterruptedWrite) {
          if (out_snapshot != nullptr) {
            snap.outcome = "save_interrupted";
          }
        } else {
          rt.checkpoint = RoverCheckpoint{rt.position, rt.last_cmd_id};
          obs.has_checkpoint = true;
          obs.checkpoint_fresh = true;
          if (out_snapshot != nullptr) {
            snap.outcome = "saved";
          }
        }
        break;
      }
      case Action::kRestart: {
        if (!obs.has_checkpoint) {
          result_.verdict = Verdict::kInvalidHistory;
          result_.diagnostic =
              Diagnostic{"restart_without_checkpoint",
                         "RESTART occurred before any completed SAVE", 0U, 0U, ev.event_id};
          if (out_snapshot != nullptr) {
            snap.status = "invalid_event";
            snap.outcome = "invalid";
            snap.observer_violation = "restart_without_checkpoint";
            snap.observer_reason = result_.diagnostic.message;
          }
          stop_invalid = true;
          break;
        }
        if (!obs.checkpoint_fresh) {
          result_.verdict = Verdict::kInvalidHistory;
          result_.diagnostic =
              Diagnostic{"stale_checkpoint",
                         "RESTART occurred after a new STEP invalidated the checkpoint", 0U, 0U,
                         ev.event_id};
          if (out_snapshot != nullptr) {
            snap.status = "invalid_event";
            snap.outcome = "invalid";
            snap.observer_violation = "stale_checkpoint";
            snap.observer_reason = result_.diagnostic.message;
          }
          stop_invalid = true;
          break;
        }
        if (!rt.checkpoint.has_value()) {
          result_.verdict = Verdict::kInternalError;
          result_.diagnostic =
              Diagnostic{"missing_runtime_checkpoint",
                         "internal mismatch: observer checkpoint exists without runtime copy", 0U,
                         0U, ev.event_id};
          internal_error_ = true;
          stopped_ = true;
          return false;
        }
        rt.position = rt.checkpoint->position;
        if (options_.policy == Policy::kFaulty) {
          rt.last_cmd_id.reset();
          if (out_snapshot != nullptr) {
            snap.outcome = "restarted_dropped_cmd_id";
          }
        } else {
          rt.last_cmd_id = rt.checkpoint->last_cmd_id;
          if (out_snapshot != nullptr) {
            snap.outcome = "restarted_restored";
          }
        }
        break;
      }
      case Action::kRequest:
      case Action::kRelease:
      case Action::kRedeliver: {
        result_.verdict = Verdict::kInternalError;
        result_.diagnostic =
            Diagnostic{"action_model_mismatch", "dispatch action received in retry simulator", 0U,
                       0U, ev.event_id};
        internal_error_ = true;
        stopped_ = true;
        return false;
      }
    }
  }

  result_.events_processed += 1ULL;

  if (out_snapshot != nullptr) {
    if (is_last && !halt_now && !stop_invalid && !stop_overflow &&
        result_.verdict == Verdict::kClean) {
      snap.status = "clean_end";
    }
    snap.state_json = SerializeRetryActorsJson(runtime_);
  }

  if (halt_now || stop_invalid || stop_overflow) {
    stopped_ = true;
  }
  return true;
}

ReplayResult ReplayTrace(const Trace& trace, const ReplayOptions& options) {
  if (trace.header.model == Model::kDispatch) {
    return ReplayDispatchTrace(trace, options);
  }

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

  RetryMachine machine(options);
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
