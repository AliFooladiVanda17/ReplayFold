/**
 * @file chaos_explore.hpp
 * @brief Deterministic PCT-inspired concurrency & chaos schedule explorer (`replayfold explore`).
 *
 * Systematically drives synthetic target workloads (`bounded_queue` or `distributed_exchange`)
 * across deterministic `SplitMix64` seeded schedules with configurable preemption depth `d` and
 * fault probabilities (reorder, drop, duplicate, clock skew). Tracks unique state-hash coverage,
 * automatically minimizes the first violating trace via causal `ddmin`, and emits a self-contained
 * failing `.rfbundle` v1 plus deterministic `explore_report.json`.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace replayfold {

enum class ExploreWorkload : std::uint8_t {
  kBoundedQueue = 0U,
  kDistributedExchange = 1U,
};

std::string_view ToString(ExploreWorkload w) noexcept;

struct ChaosExploreConfig {
  ExploreWorkload workload = ExploreWorkload::kBoundedQueue;
  std::uint64_t seed_start = 1ULL;
  std::uint64_t seed_end = 50ULL;  // inclusive
  std::uint32_t preemption_depth = 2U;
  std::uint32_t reorder_pct = 15U;
  std::uint32_t drop_pct = 5U;
  std::uint32_t dup_pct = 10U;
  std::uint32_t skew_pct = 10U;
  std::uint32_t max_skew_ms = 50U;
  std::size_t ops_per_trial = 24U;
  bool stop_on_first = true;
  bool minimize_failure = true;
  bool inject_bug = true;  // Disable for clean negative-control runs
};

struct ChaosTrialPoint {
  std::uint64_t trial_index = 0ULL;
  std::uint64_t seed = 0ULL;
  std::size_t event_count = 0U;
  std::uint64_t unique_states_total = 0ULL;
  MonitorStatus status = MonitorStatus::kSatisfied;
  bool saw_gap = false;
  std::string state_digest_hex;
  EventId violating_event_id = 0ULL;
  std::string violating_rule_id;
  std::size_t minimized_events = 0U;
};

struct ChaosExploreReport {
  ExploreWorkload workload = ExploreWorkload::kBoundedQueue;
  ChaosExploreConfig config;
  std::uint64_t trials_run = 0ULL;
  std::uint64_t unique_states_total = 0ULL;
  std::uint64_t violations_found = 0ULL;
  std::uint64_t gap_inconclusive = 0ULL;
  std::uint64_t clean_trials = 0ULL;
  bool found_violation = false;
  std::uint64_t winning_seed = 0ULL;
  std::string winning_rule_id;
  EventId winning_event_id = 0ULL;
  std::size_t original_failing_events = 0U;
  std::size_t minimized_failing_events = 0U;
  bool causal_one_minimal = false;
  Digest256 original_merkle_root{};
  Digest256 minimized_merkle_root{};
  std::vector<ChaosTrialPoint> trials;
  std::vector<CpgEvent> winning_original_trace;
  std::vector<CpgEvent> winning_minimized_trace;
  MonitorSpec effective_spec;
};

/**
 * @brief Executes deterministic seeded exploration; optionally uses `custom_spec` when provided.
 */
Verdict RunChaosExplore(const ChaosExploreConfig& config, const MonitorSpec* custom_spec,
                        ChaosExploreReport& out_report, Diagnostic& error);

/**
 * @brief Replays a single deterministic seed schedule (used for 100% seed reproducibility checks).
 */
Verdict GenerateChaosScheduleTrace(const ChaosExploreConfig& config, std::uint64_t seed,
                                   std::vector<CpgEvent>& out_events,
                                   std::string& out_state_digest_hex, Diagnostic& error);

/**
 * @brief Returns the built-in default `MonitorSpec` matching `workload`.
 */
MonitorSpec DefaultExploreSpec(ExploreWorkload workload);

/**
 * @brief Serializes `ChaosExploreReport` to deterministic JSON (`explore_report.json`).
 */
std::string SerializeChaosExploreJson(const ChaosExploreReport& report,
                                      std::string_view bundle_rel_path = "");

}  // namespace replayfold
