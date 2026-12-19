#pragma once

#include "replayfold/types.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

enum class Action : std::uint8_t {
  kStep,
  kSave,
  kRestart,
  kRequest,
  kRelease,
  kRedeliver,
};

enum class FaultKind : std::uint8_t {
  kNone,
  kInterruptedWrite,
  kDrop,
};

struct TraceHeader {
  std::uint32_t schema_version = kTraceSchemaVersion;
  Model model = Model::kRetry;
  std::uint64_t seed = 0;
  std::uint64_t event_count = 0;
  std::string generator;
  std::size_t queue_limit = 4096U;
  bool ordered = true;
};

struct Event {
  EventId event_id = 0;
  VirtualTick tick = 0;
  std::optional<VirtualTick> emit_tick;
  std::string actor;
  Action action = Action::kStep;
  CommandId command_id = 0;             // STEP
  std::string bay;                      // REQUEST, RELEASE
  ReservationId reservation_id = 0;     // REQUEST, RELEASE
  std::optional<EventId> causal_ref;    // REDELIVER
  FaultKind fault = FaultKind::kNone;

  bool operator==(const Event&) const = default;
};

struct Trace {
  TraceHeader header;
  std::vector<Event> events;
};

struct ParseResult {
  Verdict verdict = Verdict::kMalformedInput;
  std::optional<Trace> trace;
  Diagnostic error;
};

std::string_view ToString(Action action) noexcept;
std::string_view ToString(FaultKind fault) noexcept;

// Strictly validates UTF-8, RFC 8259 syntax, duplicate keys after unescaping,
// schema version, canonical 64-bit decimal strings, unique event IDs, exact
// event_count, trailing newline, and documented resource limits.
ParseResult ParseTraceJsonl(std::string_view content, const Limits& limits = {});
ParseResult ParseTraceFile(const std::filesystem::path& path, const Limits& limits = {});

// Serializes trace with header and events using LF line endings.
std::string SerializeTraceJsonl(const Trace& trace);

// Orders events strictly by numeric (tick, event_id).
void CanonicalizeOrder(std::vector<Event>& events);

// Writes content atomically (temp file in destination dir + rename) in binary
// LF mode. Refuses to overwrite an existing destination unless force == true.
Verdict WriteFileAtomic(const std::filesystem::path& path, std::string_view content, bool force,
                        Diagnostic& error);

}  // namespace replayfold
