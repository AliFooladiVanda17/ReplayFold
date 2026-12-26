/**
 * @file engine.hpp
 * @brief Deterministic replay, lockstep policy comparison, and synthetic trace generation for Case
 * A/B.
 *
 * All entry points are pure over their inputs (no wall clock, ambient RNG, or shared mutable state)
 * and return owned results.
 */
#pragma once

#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace replayfold {

struct ReplayOptions {
  Policy policy = Policy::kFaulty;
  // When validate_full_history == true, a later invalid event updates verdict
  // to kInvalidHistory (and diagnostic) while preserving the first failure_key.
  bool validate_full_history = false;
  bool record_frames = false;
  std::size_t queue_limit = 4096U;
  std::size_t max_actors = 4096U;
  std::size_t max_bays = 4096U;
};

struct DivergenceInfo {
  EventId event_id = 0;
  VirtualTick tick = 0;
  std::size_t frame_index = 0;
  std::string summary;
};

struct FramePolicySnapshot {
  std::string status;              // running | halted_after_violation | invalid_event | clean_end
  std::string outcome;             // model-specific transition outcome label
  std::string observer_violation;  // empty when valid/clean
  std::string observer_reason;     // diagnostic explanation when invalid/violated
  std::vector<std::string> state_diff_keys;
  std::string state_json;  // pre-serialized RFC 8259 JSON object
};

struct ComparisonFrame {
  std::size_t display_index = 0;
  Event event;
  bool is_divergence = false;
  bool is_violation = false;
  FramePolicySnapshot faulty;
  FramePolicySnapshot fixed;
};

struct ReplayResult {
  Verdict verdict = Verdict::kClean;
  std::optional<FailureKey> failure_key;
  Diagnostic diagnostic;
  std::uint64_t events_processed = 0;
  std::optional<EventId> stale_release_event_id;
  std::optional<ClaimPair> incumbent;
  std::optional<ClaimPair> challenger;
  std::vector<FramePolicySnapshot> frames;
};

struct ComparisonResult {
  Verdict faulty_verdict = Verdict::kClean;
  Verdict fixed_verdict = Verdict::kClean;
  std::optional<FailureKey> failure_key;
  std::optional<DivergenceInfo> first_divergence;
  std::optional<DivergenceInfo> first_violation;
  Diagnostic diagnostic;
  std::vector<std::string> actors;
  std::vector<std::string> bays;
  std::string initial_faulty_json = "{}";
  std::string initial_fixed_json = "{}";
  std::vector<ComparisonFrame> frames;
  std::optional<EventId> stale_release_event_id;
  std::optional<ClaimPair> incumbent;
  std::optional<ClaimPair> challenger;
};

struct GenerateResult {
  Verdict verdict = Verdict::kClean;
  std::optional<Trace> trace;
  Diagnostic error;
};

/** @brief Replays `trace` deterministically under `options.policy` and returns verdicts and
 * optional frames. */
ReplayResult ReplayTrace(const Trace& trace, const ReplayOptions& options = {});
/** @brief Lockstep-compares faulty vs. fixed policies over `trace` to locate first divergence and
 * violation. */
ComparisonResult CompareTrace(const Trace& trace, bool record_frames = true,
                              bool validate_full_history = false);

/** @brief Generates a deterministic synthetic trace using SplitMix64 with all faults persisted in
 * the output. */
GenerateResult GenerateTrace(Model model, std::uint64_t seed, std::uint64_t event_count);
/** @brief Returns the canonical minimal golden regression trace for `model`. */
Trace GenerateGoldenTrace(Model model);

/** @brief Serializes a `ReplayResult` as deterministic JSON. */
std::string SerializeReplayJson(const ReplayResult& result, Model model, Policy policy);
/** @brief Serializes a `ComparisonResult` as a `report.v1` JSON document. */
std::string SerializeComparisonJson(const ComparisonResult& result, const Trace& trace,
                                    const std::string& reduction_json = "null",
                                    bool static_precomputed = true);

}  // namespace replayfold
