/**
 * @file time_travel.hpp
 * @brief Bidirectional indexed time-travel state stepping and counterfactual "What-If" seam
 *        patching over immutable CPG traces.
 *
 * Neither operation ever mutates the input trace. All JSON parsing uses strict RFC 8259
 * validation (`ParseStrictJson`), all 64-bit IDs serialize as canonical decimal strings, and
 * counterfactual diffs compute real RFC 6962 Merkle roots and Monitor verdicts on both branches.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::size_t kMaxCounterfactualPatches = 64U;

struct StateKeyDelta {
  std::string key;
  std::string kind;    // "added" | "changed" | "removed"
  std::string before;  // JSON literal or empty for added
  std::string after;   // JSON literal or empty for removed
};

struct WatchEntry {
  std::string key;
  bool present = false;
  std::string value;
  bool changed = false;
};

struct TimeTravelStepResult {
  std::uint64_t total_events = 0ULL;
  std::uint64_t step_index = 0ULL;
  std::uint64_t checkpoint_stride = 16U;
  std::uint64_t checkpoint_index = 0ULL;
  bool has_prev = false;
  bool has_next = false;
  bool has_event = false;
  CpgEvent event;
  std::string prev_state_json;
  std::string cur_state_json;
  std::vector<StateKeyDelta> deltas;
  std::vector<WatchEntry> watches;
  bool saw_gap_up_to_step = false;
};

/**
 * @brief Computes exact key-level state diff between two flat JSON objects (`prev` -> `cur`).
 *
 * Missing or non-JSON snapshots produce an empty delta list (never fabricated diffs).
 */
std::vector<StateKeyDelta> ComputeStateJsonDeltas(std::string_view prev_json,
                                                  std::string_view cur_json);

/**
 * @brief Computes a bidirectional time-travel snapshot at 0-based `step_index` with key-level
 *        state diffs and watch-key evaluations.
 */
Verdict ComputeTimeTravelStep(const std::vector<CpgEvent>& events, std::uint64_t step_index,
                              std::size_t checkpoint_stride,
                              const std::vector<std::string>& watch_keys, TimeTravelStepResult& out,
                              Diagnostic& error);

enum class SeamPatchAction : std::uint8_t {
  kDrop = 1U,
  kDuplicate = 2U,
  kDelaySkewMs = 3U,
  kInjectError = 4U,
  kOverrideRng = 5U,
  kMutatePayload = 6U,
};

struct CounterfactualPatch {
  EventId target_event_id = 0ULL;
  SeamPatchAction action = SeamPatchAction::kDrop;
  std::int64_t int_value = 0;  // delay/skew ms or RNG value
  std::string error_code;      // e.g. "EIO"
  std::string payload_json;    // replacement input/state JSON
  std::string target_field;    // "input" | "output" | "state" (default auto)
};

struct AppliedPatchRecord {
  EventId target_event_id = 0ULL;
  std::string action;
  bool matched = false;
  std::string detail;
};

struct CounterfactualComparison {
  bool identical_merkle = false;
  std::uint64_t baseline_events = 0ULL;
  std::uint64_t counterfactual_events = 0ULL;
  std::string baseline_merkle_root;
  std::string counterfactual_merkle_root;
  std::optional<std::uint64_t> first_divergence_step;
  std::uint64_t subtrees_pruned = 0ULL;
  std::vector<LeafDiffRange> diff_ranges;
  bool has_monitor = false;
  MonitorStatus original_verdict = MonitorStatus::kSatisfied;
  MonitorStatus counterfactual_verdict = MonitorStatus::kSatisfied;
  std::string original_rule_id;
  std::string counterfactual_rule_id;
  EventId original_violating_event_id = 0ULL;
  EventId counterfactual_violating_event_id = 0ULL;
  bool original_saw_gap = false;
  bool counterfactual_saw_gap = false;
  std::vector<AppliedPatchRecord> applied_patches;
  std::vector<CpgEvent> counterfactual_trace;
};

/** @brief Strictly parses `{"patches":[...]}` JSON into validated `CounterfactualPatch` entries.
 */
Verdict ParseCounterfactualPatchesJson(std::string_view json,
                                       std::vector<CounterfactualPatch>& out_patches,
                                       Diagnostic& error);

/**
 * @brief Applies patches to a copy of `original_events`, folds both branches to RFC 6962 `RFTF`
 *        in memory, runs `FoldedTrace::Diff`, and optionally evaluates `monitor_spec` on both.
 */
Verdict RunCounterfactualComparison(const std::vector<CpgEvent>& original_events,
                                    const std::vector<CounterfactualPatch>& patches,
                                    std::uint64_t trace_id, const MonitorSpec* monitor_spec,
                                    CounterfactualComparison& out, Diagnostic& error);

std::string TimeTravelStepToJson(const TimeTravelStepResult& step);
std::string CounterfactualComparisonToJson(const CounterfactualComparison& cmp);

}  // namespace replayfold
