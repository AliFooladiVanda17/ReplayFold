#include "scheduler.hpp"

#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace replayfold {
namespace {

struct NoiseActorState {
  CommandId next_cmd_id = 1;
  std::optional<CommandId> last_cmd_id;
  bool has_checkpoint = false;
  bool checkpoint_fresh = false;
  bool restarted_since_step = false;
};

bool IsGoldenRetrySlot(std::uint64_t id) noexcept {
  return id == 37ULL || id == 168ULL || id == 341ULL || id == 496ULL;
}

std::vector<Event> MakeGoldenRetryEvents() {
  std::vector<Event> events;
  events.reserve(4U);

  Event e1;
  e1.event_id = 37ULL;
  e1.tick = 37ULL;
  e1.actor = "0";
  e1.action = Action::kStep;
  e1.command_id = 42;
  events.push_back(std::move(e1));

  Event e2;
  e2.event_id = 168ULL;
  e2.tick = 168ULL;
  e2.actor = "0";
  e2.action = Action::kSave;
  events.push_back(std::move(e2));

  Event e3;
  e3.event_id = 341ULL;
  e3.tick = 341ULL;
  e3.actor = "0";
  e3.action = Action::kRestart;
  events.push_back(std::move(e3));

  Event e4;
  e4.event_id = 496ULL;
  e4.tick = 496ULL;
  e4.actor = "0";
  e4.action = Action::kStep;
  e4.command_id = 42;
  events.push_back(std::move(e4));

  return events;
}

Event MakeNoiseEvent(std::uint64_t id, std::size_t actor_idx, NoiseActorState& st,
                     SplitMix64& rng) {
  Event ev;
  ev.event_id = id;
  ev.tick = id;
  ev.actor = std::to_string(actor_idx + 1U);

  const std::uint64_t roll = rng.NextBounded(100ULL);
  if (st.checkpoint_fresh && roll < 12ULL) {
    ev.action = Action::kRestart;
    st.restarted_since_step = true;
    if (roll == 0ULL) {
      ev.fault = FaultKind::kDrop;
      st.restarted_since_step = false;
    }
    return ev;
  }

  if (roll < 28ULL) {
    ev.action = Action::kSave;
    if (rng.NextBounded(10ULL) == 0ULL) {
      ev.fault = FaultKind::kInterruptedWrite;
    } else if (rng.NextBounded(20ULL) == 0ULL) {
      ev.fault = FaultKind::kDrop;
    } else {
      st.has_checkpoint = true;
      st.checkpoint_fresh = true;
    }
    return ev;
  }

  // Only emit a retry STEP when the actor has not restarted since its last advancing STEP,
  // keeping all noise streams strictly legal and violation-free under both policies.
  if (st.last_cmd_id.has_value() && !st.restarted_since_step && roll < 40ULL) {
    ev.action = Action::kStep;
    ev.command_id = *st.last_cmd_id;
    if (rng.NextBounded(20ULL) == 0ULL) {
      ev.fault = FaultKind::kDrop;
    }
    return ev;
  }

  ev.action = Action::kStep;
  ev.command_id = st.next_cmd_id;
  if (rng.NextBounded(20ULL) == 0ULL) {
    ev.fault = FaultKind::kDrop;
  } else {
    st.last_cmd_id = ev.command_id;
    st.next_cmd_id += 1;
    st.checkpoint_fresh = false;
    st.restarted_since_step = false;
  }
  return ev;
}

}  // namespace

Trace GenerateGoldenRetryTrace() {
  Trace trace;
  trace.header.schema_version = kTraceSchemaVersion;
  trace.header.model = Model::kRetry;
  trace.header.seed = 17ULL;
  trace.header.event_count = 4ULL;
  trace.header.generator = "golden-retry-v1";
  trace.header.queue_limit = Limits{}.default_queue_limit;
  trace.header.ordered = true;
  trace.events = MakeGoldenRetryEvents();
  return trace;
}

GenerateResult GenerateRetryTrace(std::uint64_t seed, std::uint64_t event_count) {
  GenerateResult res;
  if (event_count < 4ULL) {
    res.verdict = Verdict::kMalformedInput;
    res.error = Diagnostic{"event_count_too_small",
                           "retry trace generator requires at least 4 events", 0U, 0U, 0U};
    return res;
  }
  const Limits defaults;
  if (event_count > static_cast<std::uint64_t>(defaults.max_events)) {
    res.verdict = Verdict::kResourceExhaustion;
    res.error = Diagnostic{"max_events_exceeded",
                           "requested event_count exceeds default max_events (100000)", 0U, 0U, 0U};
    return res;
  }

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
    events.push_back(MakeNoiseEvent(next_id, actor_idx, actors[actor_idx], rng));
    ++noise_added;
    ++next_id;
  }

  CanonicalizeOrder(events);

  Trace trace;
  trace.header.schema_version = kTraceSchemaVersion;
  trace.header.model = Model::kRetry;
  trace.header.seed = seed;
  trace.header.event_count = static_cast<std::uint64_t>(events.size());
  trace.header.generator = "retry-noise-v1";
  trace.header.queue_limit = defaults.default_queue_limit;
  trace.header.ordered = true;
  trace.events = std::move(events);

  res.verdict = Verdict::kClean;
  res.trace = std::move(trace);
  return res;
}

GenerateResult GenerateTrace(Model model, std::uint64_t seed, std::uint64_t event_count) {
  if (model == Model::kDispatch) {
    GenerateResult res;
    res.verdict = Verdict::kInternalError;
    res.error = Diagnostic{"dispatch_not_implemented", "dispatch model scheduled for Milestone 2",
                           0U, 0U, 0U};
    return res;
  }
  return GenerateRetryTrace(seed, event_count);
}

Trace GenerateGoldenTrace(Model model) {
  if (model == Model::kRetry) {
    return GenerateGoldenRetryTrace();
  }
  Trace empty;
  empty.header.schema_version = kTraceSchemaVersion;
  empty.header.model = Model::kDispatch;
  empty.header.seed = 0ULL;
  empty.header.event_count = 0ULL;
  empty.header.generator = "dispatch-unimplemented-m1";
  empty.header.queue_limit = Limits{}.default_queue_limit;
  empty.header.ordered = true;
  return empty;
}

}  // namespace replayfold
