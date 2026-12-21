#include "scheduler.hpp"

#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace replayfold {
namespace {

struct QueueTransition {
  VirtualTick at = 0;
  bool is_emit = false;
  EventId event_id = 0;

  bool operator<(const QueueTransition& other) const noexcept {
    if (at != other.at) {
      return at < other.at;
    }
    if (is_emit != other.is_emit) {
      // Deliveries (false) run before admissions (true) at equal ticks.
      return !is_emit;
    }
    return event_id < other.event_id;
  }
};

struct NoiseActorState {
  CommandId next_cmd_id = 1;
  std::optional<CommandId> last_cmd_id;
  bool has_checkpoint = false;
  bool checkpoint_fresh = false;
  bool restarted_since_step = false;
};

struct DispatchBayState {
  std::string owner;
  ReservationId res_id = 0;
  bool occupied = false;
};

struct PastDispatchRelease {
  EventId event_id = 0;
  VirtualTick tick = 0;
  std::string actor;
  std::string bay;
  ReservationId res_id = 0;
};

constexpr std::array<std::string_view, 10> kNoiseBays = {"Y",  "Z",  "B0", "B1", "B2",
                                                         "B3", "B4", "B5", "B6", "B7"};

bool IsGoldenRetrySlot(std::uint64_t id) noexcept {
  return id == 37ULL || id == 168ULL || id == 341ULL || id == 496ULL;
}

bool ContainsSlot(const std::vector<std::uint64_t>& slots, std::uint64_t id) noexcept {
  return std::find(slots.begin(), slots.end(), id) != slots.end();
}

std::vector<std::string> MakeWarehouseRovers(std::size_t rover_count) {
  std::vector<std::string> rovers;
  rovers.reserve(rover_count);
  rovers.push_back("A");
  if (rover_count >= 2U) {
    rovers.push_back("B");
  }
  for (std::size_t i = 2U; i < rover_count; ++i) {
    rovers.push_back("R" + std::to_string(i));
  }
  return rovers;
}

std::size_t ResolveDispatchRoverCount(std::uint64_t event_count, std::size_t requested) noexcept {
  if (requested > 0U) {
    return requested;
  }
  if (event_count >= 500ULL) {
    return 100U;
  }
  const std::uint64_t scaled = event_count / 4ULL;
  if (scaled < 2ULL) {
    return 2U;
  }
  if (scaled > 100ULL) {
    return 100U;
  }
  return static_cast<std::size_t>(scaled);
}

std::vector<std::uint64_t> PickEvenlySpacedSlots(std::uint64_t event_count, std::size_t k) {
  std::vector<std::uint64_t> slots;
  slots.reserve(k);
  if (event_count == static_cast<std::uint64_t>(k)) {
    for (std::size_t i = 0U; i < k; ++i) {
      slots.push_back(static_cast<std::uint64_t>(i + 1U));
    }
    return slots;
  }
  const std::uint64_t denom = static_cast<std::uint64_t>(k + 1U);
  for (std::size_t i = 0U; i < k; ++i) {
    const std::uint64_t ideal = (event_count * static_cast<std::uint64_t>(i + 1U)) / denom;
    const std::uint64_t min_allowed = slots.empty() ? 1ULL : (slots.back() + 1ULL);
    const std::uint64_t max_allowed = event_count - static_cast<std::uint64_t>(k - 1U - i);
    const std::uint64_t chosen = std::clamp(ideal, min_allowed, max_allowed);
    slots.push_back(chosen);
  }
  return slots;
}

Event MakeStepEvent(EventId id, VirtualTick tick, std::string actor, CommandId cmd_id,
                    FaultKind fault = FaultKind::kNone,
                    std::optional<VirtualTick> emit_tick = std::nullopt) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.emit_tick = emit_tick;
  ev.actor = std::move(actor);
  ev.action = Action::kStep;
  ev.command_id = cmd_id;
  ev.fault = fault;
  return ev;
}

Event MakeSaveEvent(EventId id, VirtualTick tick, std::string actor,
                    FaultKind fault = FaultKind::kNone) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.actor = std::move(actor);
  ev.action = Action::kSave;
  ev.fault = fault;
  return ev;
}

Event MakeRestartEvent(EventId id, VirtualTick tick, std::string actor,
                       FaultKind fault = FaultKind::kNone) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.actor = std::move(actor);
  ev.action = Action::kRestart;
  ev.fault = fault;
  return ev;
}

Event MakeRequestEvent(EventId id, VirtualTick tick, std::string actor, std::string bay,
                       ReservationId res_id, std::optional<VirtualTick> emit_tick = std::nullopt) {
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

Event MakeReleaseEvent(EventId id, VirtualTick tick, std::string actor, std::string bay,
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

Event MakeRedeliverEvent(EventId id, VirtualTick tick, std::string actor, EventId causal_ref,
                         std::optional<VirtualTick> emit_tick = std::nullopt) {
  Event ev;
  ev.event_id = id;
  ev.tick = tick;
  ev.emit_tick = emit_tick;
  ev.actor = std::move(actor);
  ev.action = Action::kRedeliver;
  ev.causal_ref = causal_ref;
  return ev;
}

std::vector<Event> MakeGoldenRetryEvents() {
  return {
      MakeStepEvent(37ULL, 37ULL, "0", 42LL),
      MakeSaveEvent(168ULL, 168ULL, "0"),
      MakeRestartEvent(341ULL, 341ULL, "0"),
      MakeStepEvent(496ULL, 496ULL, "0", 42LL),
  };
}

std::vector<Event> MakeGoldenDispatchEvents(const std::vector<std::uint64_t>& slots) {
  return {
      MakeRequestEvent(slots[0], slots[0], "A", "X", 11LL),
      MakeReleaseEvent(slots[1], slots[1], "A", "X", 11LL),
      MakeRequestEvent(slots[2], slots[2], "A", "X", 12LL),
      MakeRedeliverEvent(slots[3], slots[3], "A", slots[1], slots[1]),
      MakeRequestEvent(slots[4], slots[4], "B", "X", 21LL),
  };
}

Event MakeRetryNoiseEvent(std::uint64_t id, std::size_t actor_idx, NoiseActorState& st,
                          SplitMix64& rng, std::size_t actor_id_offset = 1U) {
  std::string actor = std::to_string(actor_idx + actor_id_offset);
  const std::uint64_t roll = rng.NextBounded(100ULL);
  if (st.checkpoint_fresh && roll < 12ULL) {
    FaultKind fault = FaultKind::kNone;
    if (roll == 0ULL) {
      fault = FaultKind::kDrop;
    } else {
      st.restarted_since_step = true;
    }
    return MakeRestartEvent(id, id, std::move(actor), fault);
  }

  if (roll < 28ULL) {
    FaultKind fault = FaultKind::kNone;
    if (rng.NextBounded(10ULL) == 0ULL) {
      fault = FaultKind::kInterruptedWrite;
    } else if (rng.NextBounded(20ULL) == 0ULL) {
      fault = FaultKind::kDrop;
    } else {
      st.has_checkpoint = true;
      st.checkpoint_fresh = true;
    }
    return MakeSaveEvent(id, id, std::move(actor), fault);
  }

  // Only emit a retry STEP when the actor has not restarted since its last advancing STEP,
  // keeping all noise streams strictly legal and violation-free under both policies.
  if (st.last_cmd_id.has_value() && !st.restarted_since_step && roll < 40ULL) {
    FaultKind fault = FaultKind::kNone;
    if (rng.NextBounded(20ULL) == 0ULL) {
      fault = FaultKind::kDrop;
    }
    return MakeStepEvent(id, id, std::move(actor), *st.last_cmd_id, fault);
  }

  const CommandId cmd = st.next_cmd_id;
  FaultKind fault = FaultKind::kNone;
  if (rng.NextBounded(20ULL) == 0ULL) {
    fault = FaultKind::kDrop;
  } else {
    st.last_cmd_id = cmd;
    st.next_cmd_id += 1;
    st.checkpoint_fresh = false;
    st.restarted_since_step = false;
  }
  return MakeStepEvent(id, id, std::move(actor), cmd, fault);
}

// Emits legal, conflict-free dispatch warehouse noise on bays distinct from "X",
// optionally interleaving pre-sorted golden events at `reserved_slots` so output
// is strictly monotonic in (tick, event_id).
// Guarantees every rover in `rovers` participates when enough noise slots exist.
bool EmitDispatchNoiseEvents(std::uint64_t event_count,
                             const std::vector<std::uint64_t>& reserved_slots,
                             const std::vector<Event>& golden_events,
                             const std::vector<std::string>& rovers, SplitMix64& rng,
                             ReservationId& next_res_id, bool allow_drop, bool allow_redeliver,
                             bool allow_redeliver_emit_tick, StreamEventSink sink, void* ctx) {
  std::vector<DispatchBayState> bays(kNoiseBays.size());
  std::vector<PastDispatchRelease> past_releases;
  std::size_t rr_index = 0U;
  std::size_t golden_idx = 0U;

  auto bay_index_of = [](std::string_view bay_name) -> std::size_t {
    for (std::size_t i = 0U; i < kNoiseBays.size(); ++i) {
      if (kNoiseBays[i] == bay_name) {
        return i;
      }
    }
    return 0U;
  };

  for (std::uint64_t id = 1ULL; id <= event_count; ++id) {
    if (ContainsSlot(reserved_slots, id)) {
      if (golden_idx < golden_events.size() && golden_events[golden_idx].event_id == id) {
        if (!sink(ctx, golden_events[golden_idx++])) {
          return false;
        }
      }
      continue;
    }

    // Visit every rover in round-robin order first so all warehouse rovers appear.
    const std::string& chosen_actor =
        (rr_index < rovers.size())
            ? rovers[rr_index++]
            : rovers[static_cast<std::size_t>(rng.NextBounded(rovers.size()))];

    // Occasionally emit a strictly safe REDELIVER (only when the bay is free or held
    // by a different actor, so noise never causes divergence or competing conflict).
    if (allow_redeliver && rr_index >= rovers.size() && !past_releases.empty() &&
        rng.NextBounded(12ULL) == 0ULL) {
      const std::size_t rel_idx = static_cast<std::size_t>(rng.NextBounded(past_releases.size()));
      const PastDispatchRelease& rel = past_releases[rel_idx];
      const std::size_t b_idx = bay_index_of(rel.bay);
      if (rel.tick < id && (!bays[b_idx].occupied || bays[b_idx].owner != rel.actor)) {
        std::optional<VirtualTick> emit_tick;
        if (allow_redeliver_emit_tick) {
          const std::uint64_t delay = 1ULL + rng.NextBounded(4ULL);
          const VirtualTick earliest = (id > delay) ? (id - delay) : 0ULL;
          emit_tick = std::max(rel.tick, earliest);
        }
        if (!sink(ctx, MakeRedeliverEvent(id, id, rel.actor, rel.event_id, emit_tick))) {
          return false;
        }
        continue;
      }
    }

    const std::size_t bay_idx = static_cast<std::size_t>(rng.NextBounded(bays.size()));
    DispatchBayState& bst = bays[bay_idx];
    const std::string bay_name(kNoiseBays[bay_idx]);

    if (!bst.occupied) {
      const ReservationId res_id = next_res_id++;
      bst.owner = chosen_actor;
      bst.res_id = res_id;
      bst.occupied = true;
      if (!sink(ctx, MakeRequestEvent(id, id, chosen_actor, bay_name, res_id))) {
        return false;
      }
      continue;
    }

    // Bay is occupied: either emit a valid denied REQUEST or release it.
    // While walking initial round-robin coverage, prefer denied REQUEST so every rover
    // gets credited with participating immediately.
    const bool force_rover_participation = (rr_index <= rovers.size());
    const std::uint64_t roll = rng.NextBounded(100ULL);
    if (force_rover_participation || roll < 30ULL) {
      const ReservationId res_id = next_res_id++;
      if (!sink(ctx, MakeRequestEvent(id, id, chosen_actor, bay_name, res_id))) {
        return false;
      }
      continue;
    }

    const bool dropped = allow_drop && (rng.NextBounded(20ULL) == 0ULL);
    if (!sink(ctx, MakeReleaseEvent(id, id, bst.owner, bay_name, bst.res_id,
                                    dropped ? FaultKind::kDrop : FaultKind::kNone))) {
      return false;
    }
    if (!dropped) {
      if (past_releases.size() < 256U) {
        past_releases.push_back(PastDispatchRelease{id, id, bst.owner, bay_name, bst.res_id});
      } else {
        past_releases[static_cast<std::size_t>(rng.NextBounded(past_releases.size()))] =
            PastDispatchRelease{id, id, bst.owner, bay_name, bst.res_id};
      }
      bst.occupied = false;
      bst.owner.clear();
      bst.res_id = 0;
    }
  }
  return true;
}

bool PushBackEventSink(void* ctx, const Event& ev) {
  auto* events = static_cast<std::vector<Event>*>(ctx);
  events->push_back(ev);
  return true;
}

void AppendDispatchNoiseEvents(std::vector<Event>& events, std::uint64_t event_count,
                               const std::vector<std::uint64_t>& reserved_slots,
                               const std::vector<std::string>& rovers, SplitMix64& rng,
                               ReservationId& next_res_id, bool allow_drop = true,
                               bool allow_redeliver = true) {
  const std::vector<Event> no_golden;
  (void)EmitDispatchNoiseEvents(event_count, reserved_slots, no_golden, rovers, rng, next_res_id,
                                allow_drop, allow_redeliver, /*allow_redeliver_emit_tick=*/true,
                                &PushBackEventSink, &events);
}

Trace FinalizeTrace(Model model, std::uint64_t seed, std::string generator, std::size_t queue_limit,
                    std::vector<Event> events) {
  CanonicalizeOrder(events);
  Trace trace;
  trace.header.schema_version = kTraceSchemaVersion;
  trace.header.model = model;
  trace.header.seed = seed;
  trace.header.event_count = static_cast<std::uint64_t>(events.size());
  trace.header.generator = std::move(generator);
  trace.header.queue_limit = queue_limit;
  trace.header.ordered = true;
  trace.events = std::move(events);
  return trace;
}

GenerateResult ValidateEventCount(std::uint64_t event_count, std::uint64_t min_events,
                                  const char* small_msg) {
  GenerateResult res;
  if (event_count < min_events) {
    res.verdict = Verdict::kMalformedInput;
    res.error = Diagnostic{"event_count_too_small", small_msg, 0U, 0U, 0U};
    return res;
  }
  const Limits defaults;
  if (event_count > static_cast<std::uint64_t>(defaults.max_events)) {
    res.verdict = Verdict::kResourceExhaustion;
    res.error = Diagnostic{"max_events_exceeded",
                           "requested event_count exceeds default max_events (100000)", 0U, 0U, 0U};
    return res;
  }
  res.verdict = Verdict::kClean;
  return res;
}

GenerateResult MakeDispatchCompeting(std::uint64_t seed, std::uint64_t event_count,
                                     std::size_t rover_count) {
  GenerateResult check = ValidateEventCount(
      event_count, 7ULL, "dispatch competing profile requires at least 7 events");
  if (check.verdict != Verdict::kClean) {
    return check;
  }
  const Limits defaults;
  const std::size_t effective_rovers = ResolveDispatchRoverCount(event_count, rover_count);
  if (effective_rovers < 2U) {
    GenerateResult res;
    res.verdict = Verdict::kMalformedInput;
    res.error = Diagnostic{"rover_count_too_small",
                           "dispatch trace generator requires at least 2 rovers", 0U, 0U, 0U};
    return res;
  }
  if (effective_rovers > defaults.max_actors) {
    GenerateResult res;
    res.verdict = Verdict::kResourceExhaustion;
    res.error = Diagnostic{"max_actors_exceeded",
                           "requested rover_count exceeds default max_actors (4096)", 0U, 0U, 0U};
    return res;
  }

  SplitMix64 rng(seed);
  const std::vector<std::uint64_t> slots = PickEvenlySpacedSlots(event_count, 7U);
  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(event_count));

  // Case B Counterexample #2: deleting slots[3] (REL A X 12) keeps the trace valid
  // and leaves the exact same trigger_event_id, bay, and challenger (B/21), while
  // changing the incumbent from A/13 to A/12.
  events.push_back(MakeRequestEvent(slots[0], slots[0], "A", "X", 11LL));
  events.push_back(MakeReleaseEvent(slots[1], slots[1], "A", "X", 11LL));
  events.push_back(MakeRequestEvent(slots[2], slots[2], "A", "X", 12LL));
  events.push_back(MakeReleaseEvent(slots[3], slots[3], "A", "X", 12LL));
  events.push_back(MakeRequestEvent(slots[4], slots[4], "A", "X", 13LL));
  events.push_back(MakeRedeliverEvent(slots[5], slots[5], "A", slots[1], slots[1]));
  events.push_back(MakeRequestEvent(slots[6], slots[6], "B", "X", 21LL));

  if (event_count > 7ULL) {
    const std::vector<std::string> rovers = MakeWarehouseRovers(effective_rovers);
    ReservationId next_res_id = 1000LL;
    AppendDispatchNoiseEvents(events, event_count, slots, rovers, rng, next_res_id);
  }

  GenerateResult res;
  res.verdict = Verdict::kClean;
  res.trace = FinalizeTrace(Model::kDispatch, seed, "dispatch-competing-v1",
                            defaults.default_queue_limit, std::move(events));
  return res;
}

GenerateResult MakeRetryCompeting(std::uint64_t seed, std::uint64_t event_count) {
  GenerateResult check =
      ValidateEventCount(event_count, 8ULL, "retry competing profile requires at least 8 events");
  if (check.verdict != Verdict::kClean) {
    return check;
  }
  const Limits defaults;
  SplitMix64 rng(seed);
  const std::vector<std::uint64_t> slots = PickEvenlySpacedSlots(event_count, 8U);

  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(event_count));

  // Earlier failure on actor "1"; deleting it exposes a distinct failure on actor "0".
  events.push_back(MakeStepEvent(slots[0], slots[0], "1", 10LL));
  events.push_back(MakeSaveEvent(slots[1], slots[1], "1"));
  events.push_back(MakeRestartEvent(slots[2], slots[2], "1"));
  events.push_back(MakeStepEvent(slots[3], slots[3], "1", 10LL));

  events.push_back(MakeStepEvent(slots[4], slots[4], "0", 42LL));
  events.push_back(MakeSaveEvent(slots[5], slots[5], "0"));
  events.push_back(MakeRestartEvent(slots[6], slots[6], "0"));
  events.push_back(MakeStepEvent(slots[7], slots[7], "0", 42LL));

  constexpr std::size_t kExtraActors = 6U;
  std::array<NoiseActorState, kExtraActors> actors{};
  for (NoiseActorState& st : actors) {
    st.next_cmd_id = static_cast<CommandId>(1ULL + rng.NextBounded(1000ULL));
  }
  for (std::uint64_t id = 1ULL; id <= event_count; ++id) {
    if (ContainsSlot(slots, id)) {
      continue;
    }
    const auto idx = static_cast<std::size_t>(rng.NextBounded(kExtraActors));
    events.push_back(MakeRetryNoiseEvent(id, idx, actors[idx], rng, 2U));
  }

  GenerateResult res;
  res.verdict = Verdict::kClean;
  res.trace = FinalizeTrace(Model::kRetry, seed, "retry-competing-v1", defaults.default_queue_limit,
                            std::move(events));
  return res;
}

GenerateResult MakeCleanProfile(Model model, std::uint64_t seed, std::uint64_t event_count,
                                std::size_t rover_count) {
  GenerateResult check = ValidateEventCount(event_count, 0ULL, "");
  if (check.verdict != Verdict::kClean) {
    return check;
  }
  const Limits defaults;
  SplitMix64 rng(seed);
  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(event_count));

  if (model == Model::kRetry) {
    const std::size_t actor_count =
        (rover_count > 0U) ? std::min(rover_count, defaults.max_actors) : 8U;
    std::vector<NoiseActorState> actors(actor_count);
    for (NoiseActorState& st : actors) {
      st.next_cmd_id = static_cast<CommandId>(1ULL + rng.NextBounded(1000ULL));
    }
    for (std::uint64_t id = 1ULL; id <= event_count; ++id) {
      const auto idx = static_cast<std::size_t>(rng.NextBounded(actor_count));
      events.push_back(MakeRetryNoiseEvent(id, idx, actors[idx], rng, 0U));
    }
    GenerateResult res;
    res.verdict = Verdict::kClean;
    res.trace = FinalizeTrace(Model::kRetry, seed, "retry-clean-v1", defaults.default_queue_limit,
                              std::move(events));
    return res;
  }

  const std::size_t effective_rovers = ResolveDispatchRoverCount(event_count, rover_count);
  if (effective_rovers > defaults.max_actors) {
    GenerateResult res;
    res.verdict = Verdict::kResourceExhaustion;
    res.error = Diagnostic{"max_actors_exceeded",
                           "requested rover_count exceeds default max_actors (4096)", 0U, 0U, 0U};
    return res;
  }
  const std::vector<std::string> rovers = MakeWarehouseRovers(effective_rovers);
  const std::vector<std::uint64_t> no_slots;
  ReservationId next_res_id = 1LL;
  AppendDispatchNoiseEvents(events, event_count, no_slots, rovers, rng, next_res_id);

  GenerateResult res;
  res.verdict = Verdict::kClean;
  res.trace = FinalizeTrace(Model::kDispatch, seed, "dispatch-clean-v1",
                            defaults.default_queue_limit, std::move(events));
  return res;
}

GenerateResult MakeDropProfile(Model model, std::uint64_t seed, std::uint64_t event_count,
                               std::size_t rover_count) {
  const Limits defaults;
  SplitMix64 rng(seed);
  if (model == Model::kRetry) {
    GenerateResult check =
        ValidateEventCount(event_count, 5ULL, "retry drop profile requires at least 5 events");
    if (check.verdict != Verdict::kClean) {
      return check;
    }
    const std::vector<std::uint64_t> slots = PickEvenlySpacedSlots(event_count, 5U);
    std::vector<Event> events;
    events.reserve(static_cast<std::size_t>(event_count));
    events.push_back(MakeStepEvent(slots[0], slots[0], "0", 10LL));
    events.push_back(MakeStepEvent(slots[1], slots[1], "0", 11LL, FaultKind::kDrop));
    events.push_back(MakeSaveEvent(slots[2], slots[2], "0"));
    events.push_back(MakeRestartEvent(slots[3], slots[3], "0"));
    events.push_back(MakeStepEvent(slots[4], slots[4], "0", 10LL));

    constexpr std::size_t kNoiseActors = 7U;
    std::array<NoiseActorState, kNoiseActors> actors{};
    for (NoiseActorState& st : actors) {
      st.next_cmd_id = static_cast<CommandId>(1ULL + rng.NextBounded(1000ULL));
    }
    for (std::uint64_t id = 1ULL; id <= event_count; ++id) {
      if (ContainsSlot(slots, id)) {
        continue;
      }
      const auto idx = static_cast<std::size_t>(rng.NextBounded(kNoiseActors));
      events.push_back(MakeRetryNoiseEvent(id, idx, actors[idx], rng, 1U));
    }

    GenerateResult res;
    res.verdict = Verdict::kClean;
    res.trace = FinalizeTrace(Model::kRetry, seed, "retry-drop-v1", defaults.default_queue_limit,
                              std::move(events));
    return res;
  }

  GenerateResult check =
      ValidateEventCount(event_count, 3ULL, "dispatch drop profile requires at least 3 events");
  if (check.verdict != Verdict::kClean) {
    return check;
  }
  const std::size_t effective_rovers = ResolveDispatchRoverCount(event_count, rover_count);
  if (effective_rovers < 2U) {
    GenerateResult res;
    res.verdict = Verdict::kMalformedInput;
    res.error = Diagnostic{"rover_count_too_small",
                           "dispatch trace generator requires at least 2 rovers", 0U, 0U, 0U};
    return res;
  }
  if (effective_rovers > defaults.max_actors) {
    GenerateResult res;
    res.verdict = Verdict::kResourceExhaustion;
    res.error = Diagnostic{"max_actors_exceeded",
                           "requested rover_count exceeds default max_actors (4096)", 0U, 0U, 0U};
    return res;
  }
  const std::vector<std::uint64_t> slots = PickEvenlySpacedSlots(event_count, 3U);
  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(event_count));
  events.push_back(MakeRequestEvent(slots[0], slots[0], "A", "X", 11LL));
  events.push_back(MakeReleaseEvent(slots[1], slots[1], "A", "X", 11LL, FaultKind::kDrop));
  events.push_back(MakeRequestEvent(slots[2], slots[2], "B", "X", 21LL));

  if (event_count > 3ULL) {
    const std::vector<std::string> rovers = MakeWarehouseRovers(effective_rovers);
    ReservationId next_res_id = 1000LL;
    AppendDispatchNoiseEvents(events, event_count, slots, rovers, rng, next_res_id);
  }

  GenerateResult res;
  res.verdict = Verdict::kClean;
  res.trace = FinalizeTrace(Model::kDispatch, seed, "dispatch-drop-v1",
                            defaults.default_queue_limit, std::move(events));
  return res;
}

GenerateResult MakeInterruptedProfile(Model model, std::uint64_t seed, std::uint64_t event_count) {
  if (model != Model::kRetry) {
    GenerateResult res;
    res.verdict = Verdict::kMalformedInput;
    res.error = Diagnostic{"profile_model_mismatch",
                           "profile 'interrupted' is only supported for model 'retry'", 0U, 0U, 0U};
    return res;
  }
  GenerateResult check =
      ValidateEventCount(event_count, 5ULL, "retry interrupted profile requires at least 5 events");
  if (check.verdict != Verdict::kClean) {
    return check;
  }
  const Limits defaults;
  SplitMix64 rng(seed);
  const std::vector<std::uint64_t> slots = PickEvenlySpacedSlots(event_count, 5U);
  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(event_count));
  events.push_back(MakeStepEvent(slots[0], slots[0], "0", 42LL));
  events.push_back(MakeSaveEvent(slots[1], slots[1], "0"));
  events.push_back(MakeSaveEvent(slots[2], slots[2], "0", FaultKind::kInterruptedWrite));
  events.push_back(MakeRestartEvent(slots[3], slots[3], "0"));
  events.push_back(MakeStepEvent(slots[4], slots[4], "0", 42LL));

  constexpr std::size_t kNoiseActors = 7U;
  std::array<NoiseActorState, kNoiseActors> actors{};
  for (NoiseActorState& st : actors) {
    st.next_cmd_id = static_cast<CommandId>(1ULL + rng.NextBounded(1000ULL));
  }
  for (std::uint64_t id = 1ULL; id <= event_count; ++id) {
    if (ContainsSlot(slots, id)) {
      continue;
    }
    const auto idx = static_cast<std::size_t>(rng.NextBounded(kNoiseActors));
    events.push_back(MakeRetryNoiseEvent(id, idx, actors[idx], rng, 1U));
  }

  GenerateResult res;
  res.verdict = Verdict::kClean;
  res.trace = FinalizeTrace(Model::kRetry, seed, "retry-interrupted-v1",
                            defaults.default_queue_limit, std::move(events));
  return res;
}

GenerateResult MakeOverflowProfile(Model model, std::uint64_t seed, std::uint64_t event_count) {
  GenerateResult check =
      ValidateEventCount(event_count, 3ULL, "overflow profile requires at least 3 events");
  if (check.verdict != Verdict::kClean) {
    return check;
  }
  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(event_count));
  for (std::uint64_t i = 0ULL; i < event_count; ++i) {
    const EventId id = i + 1ULL;
    const VirtualTick tick = 10ULL + i;
    if (model == Model::kRetry) {
      events.push_back(
          MakeStepEvent(id, tick, "0", static_cast<CommandId>(id), FaultKind::kNone, 1ULL));
    } else {
      events.push_back(MakeRequestEvent(id, tick, "A", "X", static_cast<ReservationId>(id), 1ULL));
    }
  }

  GenerateResult res;
  res.verdict = Verdict::kClean;
  res.trace = FinalizeTrace(model, seed,
                            model == Model::kRetry ? "retry-overflow-v1" : "dispatch-overflow-v1",
                            /*queue_limit=*/2U, std::move(events));
  return res;
}

}  // namespace

Verdict CheckSimulatedQueueLimit(const std::vector<Event>& events,
                                 std::size_t effective_queue_limit, Diagnostic& out_diag) {
  std::vector<QueueTransition> transitions;
  for (const Event& ev : events) {
    if (ev.emit_tick.has_value() && *ev.emit_tick < ev.tick) {
      transitions.push_back(QueueTransition{*ev.emit_tick, true, ev.event_id});
      transitions.push_back(QueueTransition{ev.tick, false, ev.event_id});
    }
  }
  if (transitions.empty()) {
    return Verdict::kClean;
  }

  std::sort(transitions.begin(), transitions.end());

  std::size_t in_flight = 0U;
  for (const QueueTransition& tr : transitions) {
    if (!tr.is_emit) {
      if (in_flight > 0U) {
        --in_flight;
      }
      continue;
    }
    ++in_flight;
    if (in_flight > effective_queue_limit) {
      out_diag = Diagnostic{"simulated_queue_overflow",
                            "simulated in-flight queue exceeded queue_limit (" +
                                std::to_string(effective_queue_limit) + ")",
                            0U, 0U, tr.event_id};
      return Verdict::kResourceExhaustion;
    }
  }
  return Verdict::kClean;
}

Trace GenerateGoldenRetryTrace() {
  return FinalizeTrace(Model::kRetry, 17ULL, "golden-retry-v1", Limits{}.default_queue_limit,
                       MakeGoldenRetryEvents());
}

Trace GenerateGoldenDispatchTrace() {
  return FinalizeTrace(Model::kDispatch, 17ULL, "golden-dispatch-v1", Limits{}.default_queue_limit,
                       MakeGoldenDispatchEvents({1ULL, 2ULL, 3ULL, 4ULL, 5ULL}));
}

GenerateResult GenerateRetryTrace(std::uint64_t seed, std::uint64_t event_count) {
  GenerateResult check =
      ValidateEventCount(event_count, 4ULL, "retry trace generator requires at least 4 events");
  if (check.verdict != Verdict::kClean) {
    return check;
  }
  const Limits defaults;

  SplitMix64 rng(seed);
  constexpr std::size_t kNoiseActors = 7U;
  std::array<NoiseActorState, kNoiseActors> actors{};
  for (NoiseActorState& st : actors) {
    st.next_cmd_id = static_cast<CommandId>(1ULL + rng.NextBounded(1000ULL));
  }

  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(event_count));

  for (Event& g : MakeGoldenRetryEvents()) {
    events.push_back(std::move(g));
  }

  const std::uint64_t noise_needed = event_count - 4ULL;
  std::uint64_t noise_added = 0ULL;
  std::uint64_t next_id = 1ULL;
  while (noise_added < noise_needed) {
    if (IsGoldenRetrySlot(next_id)) {
      ++next_id;
      continue;
    }
    const auto actor_idx = static_cast<std::size_t>(rng.NextBounded(kNoiseActors));
    events.push_back(MakeRetryNoiseEvent(next_id, actor_idx, actors[actor_idx], rng, 1U));
    ++noise_added;
    ++next_id;
  }

  GenerateResult res;
  res.verdict = Verdict::kClean;
  res.trace = FinalizeTrace(Model::kRetry, seed, "retry-noise-v1", defaults.default_queue_limit,
                            std::move(events));
  return res;
}

GenerateResult GenerateDispatchTrace(std::uint64_t seed, std::uint64_t event_count,
                                     std::size_t rover_count) {
  GenerateResult check =
      ValidateEventCount(event_count, 5ULL, "dispatch trace generator requires at least 5 events");
  if (check.verdict != Verdict::kClean) {
    return check;
  }
  const Limits defaults;
  const std::size_t effective_rovers = ResolveDispatchRoverCount(event_count, rover_count);
  if (effective_rovers < 2U) {
    GenerateResult res;
    res.verdict = Verdict::kMalformedInput;
    res.error = Diagnostic{"rover_count_too_small",
                           "dispatch trace generator requires at least 2 rovers", 0U, 0U, 0U};
    return res;
  }
  if (effective_rovers > defaults.max_actors) {
    GenerateResult res;
    res.verdict = Verdict::kResourceExhaustion;
    res.error = Diagnostic{"max_actors_exceeded",
                           "requested rover_count exceeds default max_actors (4096)", 0U, 0U, 0U};
    return res;
  }

  SplitMix64 rng(seed);
  const std::vector<std::uint64_t> slots = PickEvenlySpacedSlots(event_count, 5U);
  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(event_count));

  for (Event& g : MakeGoldenDispatchEvents(slots)) {
    events.push_back(std::move(g));
  }

  if (event_count > 5ULL) {
    const std::vector<std::string> rovers = MakeWarehouseRovers(effective_rovers);
    ReservationId next_res_id = 1000LL;
    AppendDispatchNoiseEvents(events, event_count, slots, rovers, rng, next_res_id);
  }

  GenerateResult res;
  res.verdict = Verdict::kClean;
  res.trace = FinalizeTrace(Model::kDispatch, seed, "dispatch-warehouse-v1",
                            defaults.default_queue_limit, std::move(events));
  return res;
}

GenerateResult GenerateWithProfile(Model model, std::uint64_t seed, std::uint64_t event_count,
                                   std::size_t rover_count, std::string_view profile) {
  if (profile.empty() || profile == "standard") {
    if (model == Model::kDispatch) {
      return GenerateDispatchTrace(seed, event_count, rover_count);
    }
    return GenerateRetryTrace(seed, event_count);
  }
  if (profile == "competing") {
    if (model == Model::kDispatch) {
      return MakeDispatchCompeting(seed, event_count, rover_count);
    }
    return MakeRetryCompeting(seed, event_count);
  }
  if (profile == "clean") {
    return MakeCleanProfile(model, seed, event_count, rover_count);
  }
  if (profile == "drop") {
    return MakeDropProfile(model, seed, event_count, rover_count);
  }
  if (profile == "interrupted") {
    return MakeInterruptedProfile(model, seed, event_count);
  }
  if (profile == "overflow") {
    return MakeOverflowProfile(model, seed, event_count);
  }

  GenerateResult res;
  res.verdict = Verdict::kMalformedInput;
  res.error =
      Diagnostic{"invalid_profile",
                 "expected --profile standard|competing|clean|drop|interrupted|overflow, got: " +
                     std::string(profile),
                 0U, 0U, 0U};
  return res;
}

GenerateResult GenerateTrace(Model model, std::uint64_t seed, std::uint64_t event_count) {
  if (model == Model::kDispatch) {
    return GenerateDispatchTrace(seed, event_count, 0U);
  }
  return GenerateRetryTrace(seed, event_count);
}

Trace GenerateGoldenTrace(Model model) {
  if (model == Model::kDispatch) {
    return GenerateGoldenDispatchTrace();
  }
  return GenerateGoldenRetryTrace();
}

Verdict PrepareStreamTraceHeader(const StreamGenerateParams& params, TraceHeader& out_header,
                                 Diagnostic& out_error) {
  const std::string_view profile = params.profile.empty() ? "standard" : params.profile;
  const bool is_clean = (profile == "clean");
  const bool is_standard = (profile == "standard");
  if (!is_clean && !is_standard) {
    out_error = Diagnostic{
        "unsupported_stream_profile",
        "streaming generate supports only --profile clean|standard, got: " + std::string(profile),
        0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }

  if (params.event_count > static_cast<std::uint64_t>(params.max_events)) {
    out_error = Diagnostic{"max_events_exceeded",
                           "requested event_count exceeds streaming max_events (" +
                               std::to_string(params.max_events) + ")",
                           0U, 0U, 0U};
    return Verdict::kResourceExhaustion;
  }

  if (is_standard) {
    const std::uint64_t min_events = (params.model == Model::kDispatch) ? 5ULL : 4ULL;
    if (params.event_count < min_events) {
      out_error = Diagnostic{"event_count_too_small",
                             (params.model == Model::kDispatch)
                                 ? "dispatch trace generator requires at least 5 events"
                                 : "retry trace generator requires at least 4 events",
                             0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
  }

  const Limits defaults;
  if (params.model == Model::kDispatch) {
    const std::size_t effective_rovers =
        ResolveDispatchRoverCount(params.event_count, params.rover_count);
    if (is_standard && effective_rovers < 2U) {
      out_error = Diagnostic{"rover_count_too_small",
                             "dispatch trace generator requires at least 2 rovers", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    if (effective_rovers > defaults.max_actors) {
      out_error = Diagnostic{"max_actors_exceeded",
                             "requested rover_count exceeds default max_actors (4096)", 0U, 0U, 0U};
      return Verdict::kResourceExhaustion;
    }
  } else if (params.rover_count > defaults.max_actors) {
    out_error = Diagnostic{"max_actors_exceeded",
                           "requested rover_count exceeds default max_actors (4096)", 0U, 0U, 0U};
    return Verdict::kResourceExhaustion;
  }

  out_header = TraceHeader{};
  out_header.schema_version = kTraceSchemaVersion;
  out_header.model = params.model;
  out_header.seed = params.seed;
  out_header.event_count = params.event_count;
  out_header.queue_limit = defaults.default_queue_limit;
  out_header.ordered = true;
  if (params.model == Model::kRetry) {
    out_header.generator = is_clean ? "retry-clean-v1" : "retry-noise-v1";
  } else {
    out_header.generator = is_clean ? "dispatch-clean-v1" : "dispatch-warehouse-v1";
  }
  return Verdict::kClean;
}

Verdict StreamGenerateEvents(const StreamGenerateParams& params, StreamEventSink sink, void* ctx,
                             Diagnostic& out_error) {
  if (sink == nullptr) {
    out_error = Diagnostic{"null_stream_sink", "streaming event sink must not be null", 0U, 0U, 0U};
    return Verdict::kInternalError;
  }

  TraceHeader header;
  const Verdict hv = PrepareStreamTraceHeader(params, header, out_error);
  if (hv != Verdict::kClean) {
    return hv;
  }

  const std::string_view profile = params.profile.empty() ? "standard" : params.profile;
  const bool is_clean = (profile == "clean");
  const Limits defaults;
  SplitMix64 rng(params.seed);

  if (params.model == Model::kRetry) {
    if (is_clean) {
      const std::size_t actor_count =
          (params.rover_count > 0U) ? std::min(params.rover_count, defaults.max_actors) : 8U;
      std::vector<NoiseActorState> actors(actor_count);
      for (NoiseActorState& st : actors) {
        st.next_cmd_id = static_cast<CommandId>(1ULL + rng.NextBounded(1000ULL));
      }
      for (std::uint64_t id = 1ULL; id <= params.event_count; ++id) {
        const auto idx = static_cast<std::size_t>(rng.NextBounded(actor_count));
        if (!sink(ctx, MakeRetryNoiseEvent(id, idx, actors[idx], rng, 0U))) {
          return Verdict::kInternalError;
        }
      }
      return Verdict::kClean;
    }

    constexpr std::size_t kNoiseActors = 7U;
    std::array<NoiseActorState, kNoiseActors> actors{};
    for (NoiseActorState& st : actors) {
      st.next_cmd_id = static_cast<CommandId>(1ULL + rng.NextBounded(1000ULL));
    }
    const std::vector<Event> golden = MakeGoldenRetryEvents();
    const std::uint64_t noise_needed = params.event_count - 4ULL;
    std::uint64_t noise_added = 0ULL;
    std::uint64_t next_id = 1ULL;
    std::size_t golden_idx = 0U;

    while (noise_added < noise_needed || golden_idx < golden.size()) {
      if (golden_idx < golden.size() &&
          (noise_added >= noise_needed || next_id == golden[golden_idx].event_id)) {
        const Event& g = golden[golden_idx];
        if (!sink(ctx, g)) {
          return Verdict::kInternalError;
        }
        if (next_id == g.event_id) {
          ++next_id;
        }
        ++golden_idx;
        continue;
      }
      const auto actor_idx = static_cast<std::size_t>(rng.NextBounded(kNoiseActors));
      if (!sink(ctx, MakeRetryNoiseEvent(next_id, actor_idx, actors[actor_idx], rng, 1U))) {
        return Verdict::kInternalError;
      }
      ++noise_added;
      ++next_id;
    }
    return Verdict::kClean;
  }

  const std::size_t effective_rovers =
      ResolveDispatchRoverCount(params.event_count, params.rover_count);
  const std::vector<std::string> rovers = MakeWarehouseRovers(effective_rovers);
  if (is_clean) {
    const std::vector<std::uint64_t> no_slots;
    const std::vector<Event> no_golden;
    ReservationId next_res_id = 1LL;
    if (!EmitDispatchNoiseEvents(params.event_count, no_slots, no_golden, rovers, rng, next_res_id,
                                 /*allow_drop=*/true, /*allow_redeliver=*/true,
                                 /*allow_redeliver_emit_tick=*/true, sink, ctx)) {
      return Verdict::kInternalError;
    }
    return Verdict::kClean;
  }

  const std::vector<std::uint64_t> slots = PickEvenlySpacedSlots(params.event_count, 5U);
  const std::vector<Event> golden = MakeGoldenDispatchEvents(slots);
  ReservationId next_res_id = 1000LL;
  if (!EmitDispatchNoiseEvents(params.event_count, slots, golden, rovers, rng, next_res_id,
                               /*allow_drop=*/true, /*allow_redeliver=*/true,
                               /*allow_redeliver_emit_tick=*/true, sink, ctx)) {
    return Verdict::kInternalError;
  }
  return Verdict::kClean;
}

}  // namespace replayfold
