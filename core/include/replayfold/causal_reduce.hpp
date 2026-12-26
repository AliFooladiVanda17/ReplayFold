/**
 * @file causal_reduce.hpp
 * @brief Happens-before-preserving causal-slice and hierarchical delta-debugging (`ddmin`) reducer.
 *
 * Every candidate evaluated obeys `ClosureMode` so reducers never emit impossible schedules.
 * Functions are stateless; `options.folded_hint` (if supplied) is borrowed for the call duration.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

enum class ClosureMode : std::uint8_t {
  kCausalDepsOnly,
  kCausalAndProgramOrder,
};

std::string_view ToString(ClosureMode mode) noexcept;

struct CausalPredicateResult {
  Verdict verdict = Verdict::kClean;
  std::string failure_signature;
  EventId trigger_event_id = 0ULL;
  std::string reason;
};

// Zero-copy primary predicate interface (preferred for large traces).
using CausalIndexPredicate =
    std::function<CausalPredicateResult(std::span<const std::size_t> kept_indices)>;

// Convenience wrapper materializing retained events into a reusable buffer.
using CausalPredicate = std::function<CausalPredicateResult(std::span<const CpgEvent> candidate)>;

struct CausalTrialRecord {
  std::size_t eval_index = 0U;
  std::string stage;
  std::size_t candidate_size = 0U;
  bool accepted = false;
  bool cache_hit = false;
  Verdict verdict = Verdict::kClean;
  std::string failure_signature;
};

struct CausalReduceOptions {
  ClosureMode closure_mode = ClosureMode::kCausalAndProgramOrder;
  std::size_t eval_budget = 10000U;
  std::size_t max_events = 1000000U;
  std::size_t min_hdd_block = 4U;
  bool allow_invalid_baseline = false;
  EventId trigger_event_id_override = 0ULL;
  std::size_t max_cache_entries = 4096U;
  std::size_t max_cache_indices = 262144U;
  std::size_t max_log_entries = 2000U;
  std::function<bool()> is_cancelled;
  const FoldedTrace* folded_hint = nullptr;  // Optional block-granularity HDD hint
  CpgLimits cpg_limits{};
};

/**
 * @brief Dual CSR happens-before graph over a `CpgEvent` sequence.
 *
 * `kCausalAndProgramOrder` enforces explicit `causal_deps` and contiguous intra-actor program-order
 * prefixes in O(V + E), not implicit pairwise clock edges without an explicit dependency.
 */
struct CausalClosureGraph {
  std::size_t node_count = 0U;
  ClosureMode closure_mode = ClosureMode::kCausalAndProgramOrder;
  std::size_t missing_dep_count = 0U;
  std::vector<std::size_t> parent_offsets;
  std::vector<std::size_t> parents;
  std::vector<std::size_t> child_offsets;
  std::vector<std::size_t> children;
};

struct CausalReduceResult {
  Verdict verdict = Verdict::kClean;
  Diagnostic error;
  std::vector<std::size_t> retained_indices;
  std::vector<CpgEvent> retained_events;  // Populated by ReduceCausalTrace()
  std::string target_signature;
  EventId target_trigger_event_id = 0ULL;
  bool baseline_dag_valid = false;
  bool input_had_gaps = false;
  bool retained_has_gaps = false;
  std::size_t missing_dep_count = 0U;
  bool provenance_incomplete = false;
  bool slice_fallback = false;
  std::size_t slice_removed = 0U;
  std::size_t hdd_removed = 0U;
  std::size_t ddmin_removed = 0U;
  std::size_t evals = 0U;
  std::size_t cache_hits = 0U;
  std::size_t clean_candidates = 0U;
  std::size_t different_failure_candidates = 0U;
  std::size_t invalid_candidates = 0U;
  std::size_t malformed_candidates = 0U;
  std::size_t resource_exhaustion_candidates = 0U;
  std::size_t frontier_events_checked = 0U;
  std::size_t interior_events_checked = 0U;
  bool frontier_one_minimal = false;
  // True iff removing any event e in R together with Forward*_R(e) stops
  // reproducing target_signature (verified without hitting budget/cancel/error).
  bool causal_one_minimal = false;
  bool cold_replay_verified = false;  // Set by caller after cold replay
  std::vector<CausalTrialRecord> trials;
  bool trials_truncated = false;
};

CausalClosureGraph BuildCausalClosureGraph(std::span<const CpgEvent> events,
                                           ClosureMode mode = ClosureMode::kCausalAndProgramOrder);

/** @brief Returns sorted ascending indices: `seed U transitive parents` (O(V + E), cycle-safe). */
std::vector<std::size_t> ComputeBackwardCausalSlice(const CausalClosureGraph& graph,
                                                    std::span<const std::size_t> seed_indices);

/**
 * @brief Returns sorted ascending indices: `cur_keep \ (drop_seeds U transitive children in
 * cur_keep)`.
 *
 * Preserves happens-before closure in O(V + E) and handles cyclic corrupted graphs safely.
 */
std::vector<std::size_t> ComputeForwardDependentRemoval(const CausalClosureGraph& graph,
                                                        std::span<const std::size_t> cur_keep,
                                                        std::span<const std::size_t> drop_seeds);

/**
 * @brief Zero-copy trace-aware reducer: trigger slice, optional folded-block HDD, causal ddmin, and
 * 1-minimality check.
 *
 * Never mutates `events`. `causal_one_minimal` is set true only after an uninterrupted exhaustive
 * check.
 */
CausalReduceResult ReduceCausalTraceIndices(std::span<const CpgEvent> events,
                                            const CausalIndexPredicate& predicate,
                                            const CausalReduceOptions& options = {});

/** @brief Convenience wrapper materializing candidates for `CausalPredicate` and populating
 * `retained_events`. */
CausalReduceResult ReduceCausalTrace(std::span<const CpgEvent> events,
                                     const CausalPredicate& predicate,
                                     const CausalReduceOptions& options = {});

}  // namespace replayfold
