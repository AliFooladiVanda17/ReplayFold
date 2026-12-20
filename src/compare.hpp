#pragma once

#include "replayfold/engine.hpp"

#include <optional>
#include <string>

namespace replayfold {

// Helper to serialize an event's JSON payload object (e.g. {"command_id":"42"}).
std::string SerializeEventPayloadJson(const Event& event);

// Helper to serialize a DivergenceInfo struct (or "null" when absent).
std::string DivergenceInfoToJson(const std::optional<DivergenceInfo>& info);

// Helper to serialize a Diagnostic struct (or "null" when code is empty).
std::string DiagnosticToJson(const Diagnostic& diag);

// Helpers to serialize optional Case B diagnostic metadata (outside FailureKey).
std::string OptionalEventIdToJson(const std::optional<EventId>& id);
std::string OptionalClaimPairToJson(const std::optional<ClaimPair>& claim);

}  // namespace replayfold
