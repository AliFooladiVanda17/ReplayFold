#pragma once

#include "replayfold/types.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace replayfold {

// Generic, model-independent ordered subsequence reduction library.
//
// Contract & preconditions:
// - Zero dependencies on rover, bay, dispatch, or trace-file types.
// - Works strictly on ordered subsequences of `input`, preserving source order
//   and immutable source EventIds returned by `id_of`.
// - `predicate(candidate)` should be a pure deterministic function of the
//   ordered candidate subsequence under a fixed initial state, policy, fault
//   configuration, and `baseline_target`. Never cache results across different
//   initial states, policies, or targets.
// - Trial validity: every candidate passed to `predicate` is a strictly ordered
//   subsequence of `input`. Only `status == Verdict::kTargetReproduced &&
//   failure_key.has_value() && *failure_key == baseline_target` is accepted.
//   Parse errors (`kMalformedInput`), invalid histories (`kInvalidHistory`),
//   competing failures (`kDifferentFailure` or mismatched `failure_key`),
//   resource exhaustion (`kResourceExhaustion`), and missing keys are rejected.
//   `kInternalError`, `kCancelled`, and `kBudgetExhausted` abort immediately.
// - `PredicateResult::eval_cost` is optional informational metadata; budget
//   enforcement counts 1 evaluation per predicate invocation.
// - Every accepted reduction is confirmed by replaying that exact candidate.
// - `one_minimal_verified = true` is set ONLY after an uninterrupted exhaustive
//   final single-deletion pass over every element in the exact returned
//   `reduced_items` finds zero accepted deletions. This guarantees 1-minimality,
//   NOT globally shortest output.
// - `cold_replay_verified` is always left `false` by `ReduceSequence`; callers
//   must set it only after writing, re-parsing from disk, and replaying cold.
//
// Termination, complexity, and memory (N = input.size(), E = sanitized unique
// advisory edges <= input hint size):
// - Termination:
//   * `kSingleDelete` repeats passes while `m = current.size()` strictly
//     decreases; a pass with zero accepted deletions terminates immediately.
//   * `kDdmin` uses lexicographic variant `(m, m - n)` with `m >= 2` and
//     `2 <= n <= m`: accepted complements strictly decrease `m`; rejected
//     passes with `n < m` strictly increase `n`; rejected passes with `n == m`
//     exit the loop. The follow-up final verification pass strictly decreases
//     `m` on any accepted deletion and exits when a full pass accepts none.
//   * `kHierarchical` executes:
//     (1) Top-down halving sweeps with `chunk_size = LargestPow2AtMost(m / 2)`
//         strictly halving down to `2` (`<= floor(log2(N))` levels, never
//         repeating a level),
//     (2) An adjacent-pair sweep (even-aligned then odd-aligned right-to-left)
//         that repeats only when `m` strictly decreases by at least 2, and
//     (3) The explicit exhaustive `final_verify` single-deletion pass (repeats
//         only when `m` strictly decreases).
//   * `kDependency` executes strictly terminating bounded stages:
//     (1) Optional backward-cone unreached slice reduction over a fixed subset
//         of size `U < m` (`chunk_size = U`, then powers of two down to `1`),
//     (2) Optional single pass over disjoint weakly connected components of
//         size `2 <= |C| < m` and a finite list (`<= m`) of forward-closed
//         dependent subsets `F(u)` with capped graph-visit work,
//     (3) Right-to-left `ddmin` fallback (`(m, m - n)` variant; unconditionally
//         when no advisory hints are present, else when `m > 16`), plus an
//         adjacent-pair sweep on the no-hint path, and
//     (4) The explicit exhaustive `final_verify` single-deletion pass ordered
//         by ascending `(removal_priority, -orig_index)` (restarting only when
//         `m` strictly decreases).
//   * `kProbdd` (Wang et al., ESEC/FSE 2021) and `kWprobdd` (Zhou et al., ICSE
//     2025) sanitize `probdd_initial_prob` into `p_0 in [0.01, 0.99]` (non-finite
//     -> `0.1`) and positive finite weights (missing/non-positive/non-finite ->
//     `1.0`). Each loop iteration either permanently removes `>= 1` item from
//     `current_indices` (accepted), sets a single rejected item to `p = 1.0`,
//     or strictly increases `>= 2` items' probabilities via Bayes posterior
//     `p[j] / (1 - prod(1 - p[k]))` with a minimum step floor of `1e-6`
//     (snapping to `1.0` within `1e-12`). A `best_s == m` full-sequence drop is
//     attempted at most once per run (handling always-failing traces cleanly).
//     Because prefix optimality implies `sum_{j in D} p[j] < 1` for `|D| >= 2`
//     (when `p_0 >= 0.5`, `|D| == 1` always; for `p_0 < 0.5`, `denom <= 1 -
//     p_0 * (1 - p_0)`), every non-capping multi-item rejection strictly drops
//     the potential `sum -log(p[j])` by at least `2 * p_0 * (1 - p_0)`. Even
//     under extreme IEEE-754 rounding, the `1e-6` step floor guarantees finite
//     termination. Afterward, the explicit exhaustive `final_verify`
//     single-deletion pass guarantees 1-minimality (restarting only when `m`
//     strictly decreases).
// - Cost per check: `O(m)` candidate materialization + 1 predicate call +
//   `O(N)` bounded monotonicity bookkeeping while `!non_monotonic_observed`
//   (plus `O(m log m)` candidate sorting per iteration for `kProbdd`/`kWprobdd`).
// - Worst-case predicate calls (excluding early budget/cancel/error exits):
//   * `kSingleDelete`: at most `1 + N(N + 1)/2` (`O(N^2)`). Its terminating
//     pass already exhaustively tests every item in the final `reduced_items`.
//   * `kDdmin`: baseline (`1`) + ddmin loop (at most `N^2 + 2N - 4` for `N >= 2`,
//     proved via telescoping step costs across failing `2n <= m`, failing
//     `n < m < 2n`, succeeding, and terminal `n == m` passes) + explicit
//     `final_verify` pass (`<= N` if no further deletions succeed,
//     `<= N(N + 1)/2` if deletions/non-monotonicity cause restarts), i.e.,
//     `O(N^2)` worst case. Typical monotone case with minimal interaction size
//     `k`: `O(k log(N/k))`.
//   * `kHierarchical`: baseline (`1`) + halving sweeps (`< N + floor(log2(N))`
//     for `N >= 4`; `0` for `N <= 3`) + adjacent-pair sweeps (`<= floor(N^2/4)`
//     for `N >= 3`, because each pass tests `<= m - 1` pairs and any repeat
//     drops `m` by `>= 2`) + `final_verify` (`<= N` when irreducible,
//     `<= N(N + 1)/2` with restarts), i.e., `O(N^2)` worst case.
//   * `kDependency`:
//     - With advisory hints: baseline (`1`) + slice sweep
//       (`<= 2N + floor(log2(max(N, 1)))`) + components & forward closures
//       (`<= floor(N/2) + N`) + optional `ddmin` fallback (`<= N^2 + 2N - 4`) +
//       priority-ordered `final_verify` (`<= N` when irreducible,
//       `<= N(N + 1)/2` with restarts), i.e., `O(N^2)` worst case.
//     - Without advisory hints: baseline (`1`) + right-to-left `ddmin`
//       (`<= N^2 + 2N - 4`) + adjacent-pair sweeps (`<= floor(N^2/4)`) +
//       reverse-order `final_verify` (`<= N(N + 1)/2`), i.e., `O(N^2)` worst
//       case.
//     (Typical case with truthful hints: disconnected low-priority noise is
//     dropped in 1 trial, redundant co-dependent groups in 1 trial each.)
//   * `kProbdd` / `kWprobdd`: baseline (`1`) + loop (`O(N)` expected on
//     monotone sparse/dense traces; in exact arithmetic for fixed
//     `p_0 in [0.01, 0.99]`, at most `3N + N * log(1 / p_0) / (2 * p_0 * (1 - p_0))`
//     loop trials for `p_0 < 0.5` and `<= N` single-item rejections plus `<= N`
//     accepts for `p_0 >= 0.5`) + `final_verify` (`<= N` when irreducible,
//     `<= N(N + 1)/2` with non-monotonic restarts), i.e., `O(N^2)` worst case.
//     Under extreme IEEE-754 rounding stalls, the `1e-6` minimum probability
//     bump still strictly bounds loop steps finitely.
//     When `element_weights` is empty (or all entries default to `1.0`),
//     `kWprobdd` makes identical decisions and trial counts to `kProbdd`.
// - Memory use:
//   * Working index lists, masks & reusable candidate buffer: `O(N)`.
//   * `kProbdd` / `kWprobdd`: `O(N)` for per-item probabilities, optional
//     sanitized weights, candidate list, and drop buffers.
//   * `kDependency` advisory graph (only when hints are supplied): `O(N + E)`
//     for sanitized edges, adjacency lists, union-find, and BFS buffers, plus
//     capped exact closure deduplication (`<= 256` sets, `<= 32768` indices).
//   * `single_deletion_checks`: `O(reduced_count)` (`<= N`).
//   * `non_monotonic_observed` tracker: `O(N)` bytes for all single-element
//     removals plus capped multi-element removal history (<= 4096 sets and
//     <= 262144 indices, stopping once non-monotonicity is witnessed).
//   * `trials`: capped at `options.max_trial_log_entries` entries; per-trial
//     `removed_event_ids` is only allocated for logged entries so logged records
//     remain exact.

enum class ReductionStrategy : std::uint8_t {
  kSingleDelete,
  kDdmin,
  kHierarchical,
  kDependency,
  kProbdd,
  kWprobdd,
};

inline std::string_view ToString(ReductionStrategy strategy) noexcept {
  switch (strategy) {
    case ReductionStrategy::kSingleDelete:
      return "single_delete";
    case ReductionStrategy::kDdmin:
      return "ddmin";
    case ReductionStrategy::kHierarchical:
      return "hierarchical";
    case ReductionStrategy::kDependency:
      return "dependency";
    case ReductionStrategy::kProbdd:
      return "probdd";
    case ReductionStrategy::kWprobdd:
      return "wprobdd";
  }
  return "unknown";
}

inline std::optional<ReductionStrategy> ParseReductionStrategy(std::string_view text) noexcept {
  if (text == "single_delete") {
    return ReductionStrategy::kSingleDelete;
  }
  if (text == "ddmin") {
    return ReductionStrategy::kDdmin;
  }
  if (text == "hierarchical") {
    return ReductionStrategy::kHierarchical;
  }
  if (text == "dependency") {
    return ReductionStrategy::kDependency;
  }
  if (text == "probdd") {
    return ReductionStrategy::kProbdd;
  }
  if (text == "wprobdd") {
    return ReductionStrategy::kWprobdd;
  }
  return std::nullopt;
}

enum class ReductionOutcome : std::uint8_t {
  kVerified1Minimal,
  kEmptyTrace,
  kBaselineNotReproduced,
  kBudgetExhausted,
  kCancelled,
  kInternalError,
  kColdReplayMismatch,
};

inline std::string_view ToString(ReductionOutcome outcome) noexcept {
  switch (outcome) {
    case ReductionOutcome::kVerified1Minimal:
      return "verified_1_minimal";
    case ReductionOutcome::kEmptyTrace:
      return "empty_trace";
    case ReductionOutcome::kBaselineNotReproduced:
      return "baseline_not_reproduced";
    case ReductionOutcome::kBudgetExhausted:
      return "budget_exhausted";
    case ReductionOutcome::kCancelled:
      return "cancelled";
    case ReductionOutcome::kInternalError:
      return "internal_error";
    case ReductionOutcome::kColdReplayMismatch:
      return "cold_replay_mismatch";
  }
  return "internal_error";
}

template <typename FailureKeyT>
struct PredicateResult {
  Verdict status = Verdict::kClean;
  std::optional<FailureKeyT> failure_key;
  std::uint64_t eval_cost = 1;
  std::string reason;
};

struct SingleDeletionCheck {
  EventId retained_event_id = 0;
  Verdict removal_status = Verdict::kClean;
  std::string removal_failure_key_json = "null";
  std::string removal_reason;
};

struct TrialRecord {
  std::uint64_t trial_index = 0;
  std::string phase;
  std::size_t candidate_size = 0;
  std::vector<EventId> removed_event_ids;
  Verdict status = Verdict::kClean;
  std::string failure_key_json = "null";
  bool accepted = false;
};

// Optional advisory dependency hints indexed over the original `input`
// sequence passed to `ReduceSequence*`.
//
// Safety invariant: strictly advisory. Out-of-bounds indices, self-loops, and
// duplicate edges are ignored safely. Every accepted deletion is confirmed by
// replay against exact `baseline_target`, and `one_minimal_verified = true` is
// set only after an uninterrupted exhaustive `final_verify` single-deletion
// pass over every element in the exact returned `reduced_items`.
struct DependencyHint {
  // Source-index edges: `{from_idx, to_idx}` means `from_idx` causally depends
  // on `to_idx` (both indices refer to positions in the original `input`).
  std::vector<std::pair<std::size_t, std::size_t>> edges;
  // Optional priority score per original `input` index (lower = try removing
  // earlier; higher = likely relevant to the target failure, try later).
  // Missing trailing entries default to 0.
  std::vector<std::uint32_t> removal_priority;
};

struct ReduceOptions {
  ReductionStrategy strategy = ReductionStrategy::kDdmin;
  std::optional<std::uint64_t> max_evaluations;
  std::size_t max_trial_log_entries = 2000U;
  std::function<bool()> is_cancelled;
  std::optional<DependencyHint> dependency_hint;
  double probdd_initial_prob = 0.1;
  std::vector<double> element_weights;
};

inline ReduceOptions DefaultDependencyReduceOptions() {
  ReduceOptions opts;
  opts.strategy = ReductionStrategy::kDependency;
  return opts;
}

template <typename ItemT, typename FailureKeyT>
struct ReductionResult {
  ReductionStrategy strategy = ReductionStrategy::kDdmin;
  ReductionOutcome outcome = ReductionOutcome::kInternalError;
  bool one_minimal_verified = false;
  bool cold_replay_verified = false;
  bool non_monotonic_observed = false;
  std::size_t original_count = 0;
  std::size_t reduced_count = 0;
  std::uint64_t evaluations_used = 0;
  std::uint64_t invalid_candidates = 0;
  std::optional<std::uint64_t> budget_limit;
  std::optional<FailureKeyT> baseline_target;
  std::vector<ItemT> reduced_items;
  std::vector<SingleDeletionCheck> single_deletion_checks;
  bool trials_truncated = false;
  std::vector<TrialRecord> trials;
};

namespace detail {

inline constexpr std::size_t kMaxTrackedRejectedSets = 4096U;
inline constexpr std::size_t kMaxTrackedRejectedIndices = 262144U;
inline constexpr std::size_t kMaxClosureDedupEntries = 256U;
inline constexpr std::size_t kMaxClosureDedupIndices = 32768U;
inline constexpr std::size_t kDependencyFallbackThreshold = 16U;
inline constexpr std::size_t kMinClosureEdgeBudget = 4096U;
inline constexpr double kProbddDefaultProb = 0.1;
inline constexpr double kProbddMinProb = 0.01;
inline constexpr double kProbddMaxProb = 0.99;
inline constexpr double kProbddEpsilon = 1e-12;
inline constexpr double kProbddMinStep = 1e-6;

inline double SanitizeProbddInitialProb(double raw) noexcept {
  if (!std::isfinite(raw)) {
    return kProbddDefaultProb;
  }
  return std::clamp(raw, kProbddMinProb, kProbddMaxProb);
}

inline double SanitizeElementWeight(const std::vector<double>& weights,
                                    std::size_t orig_idx) noexcept {
  if (orig_idx >= weights.size()) {
    return 1.0;
  }
  const double weight = weights[orig_idx];
  if (!std::isfinite(weight) || !(weight > 0.0)) {
    return 1.0;
  }
  return weight;
}

template <typename T>
struct IsStdFunction : std::false_type {};

template <typename Signature>
struct IsStdFunction<std::function<Signature>> : std::true_type {};

inline std::size_t LargestPow2AtMost(std::size_t value) noexcept {
  if (value <= 1U) {
    return value;
  }
  std::size_t power = 1U;
  while (power <= value / 2U) {
    power *= 2U;
  }
  return power;
}

struct SanitizedDependencyHint {
  std::vector<std::pair<std::size_t, std::size_t>> edges;
  std::vector<std::uint32_t> priority;
  std::uint32_t min_priority = 0U;
  std::uint32_t max_priority = 0U;
  bool has_priority_spread = false;
  bool has_hints = false;
};

inline SanitizedDependencyHint SanitizeDependencyHint(const DependencyHint& raw,
                                                      std::size_t input_size) {
  SanitizedDependencyHint clean;
  clean.priority.assign(input_size, 0U);
  if (input_size == 0U) {
    return clean;
  }

  const std::size_t copy_count = std::min(input_size, raw.removal_priority.size());
  for (std::size_t idx = 0U; idx < copy_count; ++idx) {
    clean.priority[idx] = raw.removal_priority[idx];
  }
  if (!raw.removal_priority.empty()) {
    clean.min_priority = clean.priority[0];
    clean.max_priority = clean.priority[0];
    for (std::size_t idx = 1U; idx < input_size; ++idx) {
      clean.min_priority = std::min(clean.min_priority, clean.priority[idx]);
      clean.max_priority = std::max(clean.max_priority, clean.priority[idx]);
    }
    clean.has_priority_spread = (clean.max_priority > clean.min_priority);
  }

  clean.edges.reserve(raw.edges.size());
  for (const auto& edge : raw.edges) {
    if (edge.first < input_size && edge.second < input_size && edge.first != edge.second) {
      clean.edges.push_back(edge);
    }
  }
  std::sort(clean.edges.begin(), clean.edges.end());
  clean.edges.erase(std::unique(clean.edges.begin(), clean.edges.end()), clean.edges.end());

  clean.has_hints = (!clean.edges.empty() || clean.has_priority_spread);
  return clean;
}

class DeterministicDisjointSet {
public:
  explicit DeterministicDisjointSet(std::size_t count) : parent_(count, 0U) {
    for (std::size_t idx = 0U; idx < count; ++idx) {
      parent_[idx] = idx;
    }
  }

  [[nodiscard]] std::size_t Find(std::size_t node) noexcept {
    std::size_t root = node;
    while (parent_[root] != root) {
      root = parent_[root];
    }
    while (parent_[node] != root) {
      const std::size_t next = parent_[node];
      parent_[node] = root;
      node = next;
    }
    return root;
  }

  void Unite(std::size_t lhs, std::size_t rhs) noexcept {
    const std::size_t lhs_root = Find(lhs);
    const std::size_t rhs_root = Find(rhs);
    if (lhs_root == rhs_root) {
      return;
    }
    if (lhs_root < rhs_root) {
      parent_[rhs_root] = lhs_root;
    } else {
      parent_[lhs_root] = rhs_root;
    }
  }

private:
  std::vector<std::size_t> parent_;
};

// CSR-style adjacency list for deterministic zero-recursion graph traversals.
struct CompactGraph {
  std::vector<std::size_t> offsets;
  std::vector<std::size_t> targets;
};

inline CompactGraph BuildCompactGraph(std::size_t node_count,
                                      const std::vector<std::pair<std::size_t, std::size_t>>& edges,
                                      bool reverse_edges) {
  CompactGraph graph;
  graph.offsets.assign(node_count + 1U, 0U);
  for (const auto& edge : edges) {
    const std::size_t src = reverse_edges ? edge.second : edge.first;
    ++graph.offsets[src + 1U];
  }
  for (std::size_t node = 0U; node < node_count; ++node) {
    graph.offsets[node + 1U] += graph.offsets[node];
  }
  std::vector<std::size_t> cursor = graph.offsets;
  graph.targets.assign(edges.size(), 0U);
  for (const auto& edge : edges) {
    const std::size_t src = reverse_edges ? edge.second : edge.first;
    const std::size_t dst = reverse_edges ? edge.first : edge.second;
    graph.targets[cursor[src]++] = dst;
  }
  return graph;
}

class ExactSetDedup {
public:
  [[nodiscard]] bool ContainsOrInsert(const std::vector<std::size_t>& sorted_items) {
    for (const std::vector<std::size_t>& existing : sets_) {
      if (existing == sorted_items) {
        return true;
      }
    }
    if (sets_.size() < kMaxClosureDedupEntries &&
        sorted_items.size() <= kMaxClosureDedupIndices - total_indices_) {
      total_indices_ += sorted_items.size();
      sets_.push_back(sorted_items);
    }
    return false;
  }

private:
  std::vector<std::vector<std::size_t>> sets_;
  std::size_t total_indices_ = 0U;
};

inline void AppendDecimalU64(std::string& out, std::uint64_t value) {
  std::array<char, 24> buffer{};
  const std::to_chars_result conv =
      std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  if (conv.ec == std::errc{}) {
    out.append(buffer.data(), static_cast<std::size_t>(conv.ptr - buffer.data()));
  }
}

inline void AppendJsonString(std::string& out, std::string_view text) {
  out.push_back('"');
  out.append(JsonEscapeString(text));
  out.push_back('"');
}

inline void AppendJsonIdString(std::string& out, EventId id) {
  out.push_back('"');
  AppendDecimalU64(out, id);
  out.push_back('"');
}

inline std::vector<std::size_t> MergeDisjointSorted(const std::vector<std::size_t>& lhs,
                                                    const std::vector<std::size_t>& rhs) {
  std::vector<std::size_t> merged;
  merged.reserve(lhs.size() + rhs.size());
  std::size_t left_idx = 0U;
  std::size_t right_idx = 0U;
  while (left_idx < lhs.size() && right_idx < rhs.size()) {
    if (lhs[left_idx] < rhs[right_idx]) {
      merged.push_back(lhs[left_idx]);
      ++left_idx;
    } else {
      merged.push_back(rhs[right_idx]);
      ++right_idx;
    }
  }
  while (left_idx < lhs.size()) {
    merged.push_back(lhs[left_idx]);
    ++left_idx;
  }
  while (right_idx < rhs.size()) {
    merged.push_back(rhs[right_idx]);
    ++right_idx;
  }
  return merged;
}

// Tracks previously rejected candidates (represented by sorted indices removed
// from `input`) to detect witnesses of non-monotonicity: an accepted candidate
// A and a previously rejected candidate B with A ⊆ B (equivalently
// Removed(B) ⊆ Removed(A)). Single-element removals are tracked unboundedly in
// O(N) bytes; multi-element removals are capped to bound memory use.
// Detection is sound (never false-positive) but not exhaustive past the cap or
// across unevaluated subsequences.
class NonMonotonicityTracker {
public:
  explicit NonMonotonicityTracker(std::size_t input_size)
      : rejected_single_removal_(input_size, 0U) {}

  [[nodiscard]] bool CanRecordMulti(std::size_t removed_count) const noexcept {
    return removed_count > 1U && rejected_multi_removals_.size() < kMaxTrackedRejectedSets &&
           removed_count <= kMaxTrackedRejectedIndices - tracked_indices_;
  }

  void RecordRejectedSingle(std::size_t orig_index) noexcept {
    rejected_single_removal_[orig_index] = 1U;
  }

  void RecordRejectedMulti(std::vector<std::size_t> full_removed) {
    if (!CanRecordMulti(full_removed.size())) {
      return;
    }
    tracked_indices_ += full_removed.size();
    rejected_multi_removals_.push_back(std::move(full_removed));
  }

  [[nodiscard]] bool WitnessedByAccepted(const std::vector<std::size_t>& full_removed) const {
    for (const std::size_t idx : full_removed) {
      if (rejected_single_removal_[idx] != 0U) {
        return true;
      }
    }
    for (const std::vector<std::size_t>& rejected : rejected_multi_removals_) {
      if (rejected.size() <= full_removed.size() &&
          std::includes(full_removed.begin(), full_removed.end(), rejected.begin(),
                        rejected.end())) {
        return true;
      }
    }
    return false;
  }

private:
  std::vector<std::uint8_t> rejected_single_removal_;
  std::vector<std::vector<std::size_t>> rejected_multi_removals_;
  std::size_t tracked_indices_ = 0U;
};

enum class EvalStatus : std::uint8_t {
  kAccepted,
  kRejected,
  kBudgetExhausted,
  kCancelled,
  kInternalError,
};

struct EvalOutcome {
  EvalStatus status = EvalStatus::kRejected;
  Verdict recorded_verdict = Verdict::kClean;
  std::string failure_key_json = "null";
  std::string reason;
};

template <typename ItemT>
std::vector<ItemT> MaterializeItems(const std::vector<ItemT>& input,
                                    const std::vector<std::size_t>& indices) {
  std::vector<ItemT> items;
  items.reserve(indices.size());
  for (const std::size_t idx : indices) {
    items.push_back(input[idx]);
  }
  return items;
}

inline ReductionOutcome ToReductionOutcome(EvalStatus status) noexcept {
  switch (status) {
    case EvalStatus::kBudgetExhausted:
      return ReductionOutcome::kBudgetExhausted;
    case EvalStatus::kCancelled:
      return ReductionOutcome::kCancelled;
    case EvalStatus::kInternalError:
    case EvalStatus::kAccepted:
    case EvalStatus::kRejected:
      return ReductionOutcome::kInternalError;
  }
  return ReductionOutcome::kInternalError;
}

// Deterministic Probabilistic Delta Debugging (Wang et al., ESEC/FSE 2021) and
// Weighted Probabilistic Delta Debugging (Zhou et al., ICSE 2025).
//
// Soundness: every accepted deletion is confirmed by replay via `evaluate`.
// Callers must run the exhaustive `final_verify` single-deletion pass after
// this loop completes before claiming 1-minimality.
template <typename ItemT, typename EvaluateFn>
std::optional<ReductionOutcome> RunProbdd(bool use_weights, const std::vector<ItemT>& input,
                                          std::vector<std::size_t>& current_indices,
                                          std::vector<std::size_t>& removed_from_input,
                                          std::vector<ItemT>& candidate_buffer,
                                          const ReduceOptions& options, EvaluateFn&& evaluate) {
  if (current_indices.empty()) {
    return std::nullopt;
  }

  const std::string_view phase = use_weights ? "wprobdd" : "probdd";
  const double initial_prob = SanitizeProbddInitialProb(options.probdd_initial_prob);

  std::vector<double> probs(input.size(), initial_prob);
  std::vector<double> weights;
  if (use_weights) {
    weights.assign(input.size(), 1.0);
    for (const std::size_t orig_idx : current_indices) {
      weights[orig_idx] = SanitizeElementWeight(options.element_weights, orig_idx);
    }
  }

  std::vector<std::uint8_t> drop_mask(input.size(), 0U);
  std::vector<std::size_t> cand;
  cand.reserve(current_indices.size());
  std::vector<std::size_t> drop_sorted;
  drop_sorted.reserve(current_indices.size());
  bool empty_trace_tried = false;

  while (!current_indices.empty()) {
    cand.clear();
    for (const std::size_t orig_idx : current_indices) {
      if (probs[orig_idx] < 1.0 - kProbddEpsilon) {
        cand.push_back(orig_idx);
      }
    }
    if (cand.empty()) {
      break;
    }

    if (use_weights) {
      std::sort(cand.begin(), cand.end(), [&](std::size_t lhs, std::size_t rhs) {
        const double lhs_ratio = probs[lhs] / weights[lhs];
        const double rhs_ratio = probs[rhs] / weights[rhs];
        if (lhs_ratio < rhs_ratio) {
          return true;
        }
        if (rhs_ratio < lhs_ratio) {
          return false;
        }
        if (weights[lhs] > weights[rhs]) {
          return true;
        }
        if (weights[rhs] > weights[lhs]) {
          return false;
        }
        return lhs > rhs;
      });
    } else {
      std::sort(cand.begin(), cand.end(), [&](std::size_t lhs, std::size_t rhs) {
        if (probs[lhs] < probs[rhs]) {
          return true;
        }
        if (probs[rhs] < probs[lhs]) {
          return false;
        }
        return lhs > rhs;
      });
    }

    double keep_prob = 1.0;
    double sum_w = 0.0;
    std::size_t best_s = 1U;
    double best_gain = -1.0;
    for (std::size_t idx = 0U; idx < cand.size(); ++idx) {
      const std::size_t orig_idx = cand[idx];
      const double item_weight = use_weights ? weights[orig_idx] : 1.0;
      const double next_sum_w = sum_w + item_weight;
      if (idx > 0U && !std::isfinite(next_sum_w)) {
        break;
      }
      sum_w = next_sum_w;
      keep_prob *= (1.0 - probs[orig_idx]);
      const double gain = sum_w * keep_prob;
      if (idx > 0U && !std::isfinite(gain)) {
        break;
      }
      if (idx == 0U || gain > best_gain + kProbddEpsilon * best_gain) {
        best_gain = gain;
        best_s = idx + 1U;
      }
      if (keep_prob < kProbddEpsilon) {
        break;
      }
    }

    // Allow trying the empty subsequence at most once (handles always-failing traces).
    if (best_s == current_indices.size() && empty_trace_tried) {
      if (best_s > 1U) {
        --best_s;
      } else {
        probs[cand[0]] = 1.0;
        continue;
      }
    }
    if (best_s == current_indices.size()) {
      empty_trace_tried = true;
    }

    drop_sorted.clear();
    for (std::size_t idx = 0U; idx < best_s; ++idx) {
      drop_sorted.push_back(cand[idx]);
    }
    std::sort(drop_sorted.begin(), drop_sorted.end());

    for (const std::size_t orig_idx : drop_sorted) {
      drop_mask[orig_idx] = 1U;
    }
    candidate_buffer.clear();
    for (const std::size_t orig_idx : current_indices) {
      if (drop_mask[orig_idx] == 0U) {
        candidate_buffer.push_back(input[orig_idx]);
      }
    }

    const EvalOutcome eval = evaluate(candidate_buffer, phase, drop_sorted);
    if (eval.status == EvalStatus::kBudgetExhausted || eval.status == EvalStatus::kCancelled ||
        eval.status == EvalStatus::kInternalError) {
      for (const std::size_t orig_idx : drop_sorted) {
        drop_mask[orig_idx] = 0U;
      }
      return ToReductionOutcome(eval.status);
    }

    if (eval.status == EvalStatus::kAccepted) {
      removed_from_input = MergeDisjointSorted(removed_from_input, drop_sorted);
      std::size_t write_pos = 0U;
      for (std::size_t read_pos = 0U; read_pos < current_indices.size(); ++read_pos) {
        const std::size_t orig_idx = current_indices[read_pos];
        if (drop_mask[orig_idx] == 0U) {
          current_indices[write_pos++] = orig_idx;
        }
      }
      current_indices.resize(write_pos);
      for (const std::size_t orig_idx : drop_sorted) {
        drop_mask[orig_idx] = 0U;
      }
      continue;
    }

    for (const std::size_t orig_idx : drop_sorted) {
      drop_mask[orig_idx] = 0U;
    }

    if (drop_sorted.size() == 1U) {
      probs[drop_sorted[0]] = 1.0;
    } else {
      double all_irrelevant_prob = 1.0;
      for (std::size_t idx = 0U; idx < best_s; ++idx) {
        all_irrelevant_prob *= (1.0 - probs[cand[idx]]);
      }
      const double denom = 1.0 - all_irrelevant_prob;
      if (denom > kProbddEpsilon) {
        for (const std::size_t orig_idx : drop_sorted) {
          const double cur_p = probs[orig_idx];
          const double updated = cur_p / denom;
          const double bumped = std::max(updated, cur_p + kProbddMinStep);
          probs[orig_idx] = (bumped >= 1.0 - kProbddEpsilon) ? 1.0 : bumped;
        }
      } else {
        for (const std::size_t orig_idx : drop_sorted) {
          const double cur_p = probs[orig_idx];
          const double bumped = std::max(cur_p * 2.0, cur_p + kProbddMinStep);
          probs[orig_idx] = (bumped >= 1.0 - kProbddEpsilon) ? 1.0 : bumped;
        }
      }
    }
  }

  return std::nullopt;
}

}  // namespace detail

namespace detail {

template <typename ItemT, typename FailureKeyT, typename PredicateFn, typename KeyToJsonFn,
          typename IdFn, typename DependencyFn>
ReductionResult<ItemT, FailureKeyT> ReduceSequenceImpl(
    const std::vector<ItemT>& input, const FailureKeyT& baseline_target,
    const PredicateResult<FailureKeyT>* preverified_baseline, PredicateFn&& predicate,
    KeyToJsonFn&& key_to_json, IdFn&& id_of, [[maybe_unused]] DependencyFn&& dependency_provider,
    const ReduceOptions& options) {
  ReductionResult<ItemT, FailureKeyT> result;
  result.strategy = options.strategy;
  result.budget_limit = options.max_evaluations;
  result.original_count = input.size();

  if (options.strategy != ReductionStrategy::kSingleDelete &&
      options.strategy != ReductionStrategy::kDdmin &&
      options.strategy != ReductionStrategy::kHierarchical &&
      options.strategy != ReductionStrategy::kDependency &&
      options.strategy != ReductionStrategy::kProbdd &&
      options.strategy != ReductionStrategy::kWprobdd) {
    result.outcome = ReductionOutcome::kInternalError;
    result.one_minimal_verified = false;
    result.reduced_items = input;
    result.reduced_count = input.size();
    return result;
  }

  if (input.empty()) {
    result.outcome = ReductionOutcome::kEmptyTrace;
    result.one_minimal_verified = false;
    result.reduced_count = 0U;
    return result;
  }

  std::vector<std::size_t> current_indices;
  current_indices.reserve(input.size());
  for (std::size_t idx = 0U; idx < input.size(); ++idx) {
    current_indices.push_back(idx);
  }
  std::vector<std::size_t> removed_from_input;
  std::vector<ItemT> candidate_buffer;
  candidate_buffer.reserve(input.size());
  detail::NonMonotonicityTracker tracker(input.size());

  const auto finalize_partial = [&](ReductionOutcome outcome) {
    result.outcome = outcome;
    result.one_minimal_verified = false;
    result.cold_replay_verified = false;
    result.reduced_items = detail::MaterializeItems(input, current_indices);
    result.reduced_count = result.reduced_items.size();
    return result;
  };

  const auto record_evaluation =
      [&](const PredicateResult<FailureKeyT>& pred, std::size_t candidate_size,
          std::string_view phase,
          const std::vector<std::size_t>& trial_drop) -> detail::EvalOutcome {
    detail::EvalOutcome eval;
    ++result.evaluations_used;

    if (pred.status == Verdict::kInvalidHistory || pred.status == Verdict::kMalformedInput) {
      ++result.invalid_candidates;
    }

    const bool key_present = pred.failure_key.has_value();
    const bool matches_target = (pred.status == Verdict::kTargetReproduced) && key_present &&
                                (*pred.failure_key == baseline_target);

    eval.recorded_verdict = pred.status;
    if (pred.status == Verdict::kTargetReproduced && key_present && !matches_target) {
      eval.recorded_verdict = Verdict::kDifferentFailure;
    }
    eval.failure_key_json =
        key_present ? std::invoke(key_to_json, *pred.failure_key) : std::string("null");
    eval.reason = pred.reason;
    if (pred.status == Verdict::kTargetReproduced && !key_present && eval.reason.empty()) {
      eval.reason = "target_reproduced missing failure_key";
    }

    if (pred.status == Verdict::kInternalError) {
      eval.status = detail::EvalStatus::kInternalError;
    } else if (pred.status == Verdict::kCancelled) {
      eval.status = detail::EvalStatus::kCancelled;
    } else if (pred.status == Verdict::kBudgetExhausted) {
      eval.status = detail::EvalStatus::kBudgetExhausted;
    } else if (matches_target) {
      eval.status = detail::EvalStatus::kAccepted;
      if (!result.non_monotonic_observed && !trial_drop.empty()) {
        const std::vector<std::size_t> full_removed =
            detail::MergeDisjointSorted(removed_from_input, trial_drop);
        if (tracker.WitnessedByAccepted(full_removed)) {
          result.non_monotonic_observed = true;
        }
      }
    } else {
      eval.status = detail::EvalStatus::kRejected;
      if (!result.non_monotonic_observed && !trial_drop.empty()) {
        if (removed_from_input.empty() && trial_drop.size() == 1U) {
          tracker.RecordRejectedSingle(trial_drop[0]);
        } else if (tracker.CanRecordMulti(removed_from_input.size() + trial_drop.size())) {
          tracker.RecordRejectedMulti(detail::MergeDisjointSorted(removed_from_input, trial_drop));
        }
      }
    }

    if (result.trials.size() < options.max_trial_log_entries) {
      TrialRecord record;
      record.trial_index = result.evaluations_used - 1U;
      record.phase = std::string(phase);
      record.candidate_size = candidate_size;
      record.removed_event_ids.reserve(trial_drop.size());
      for (const std::size_t idx : trial_drop) {
        record.removed_event_ids.push_back(static_cast<EventId>(std::invoke(id_of, input[idx])));
      }
      record.status = eval.recorded_verdict;
      record.failure_key_json = eval.failure_key_json;
      record.accepted = (eval.status == detail::EvalStatus::kAccepted);
      result.trials.push_back(std::move(record));
    } else {
      result.trials_truncated = true;
    }

    return eval;
  };

  // Single evaluation gate: enforces cooperative cancellation, evaluation budget,
  // invalid-candidate accounting, strict target-key matching, internal-error
  // abort, non-monotonicity tracking, and bounded trial logging.
  const auto evaluate = [&](const std::vector<ItemT>& candidate, std::string_view phase,
                            const std::vector<std::size_t>& trial_drop) -> detail::EvalOutcome {
    detail::EvalOutcome eval;
    if (options.is_cancelled && options.is_cancelled()) {
      eval.status = detail::EvalStatus::kCancelled;
      eval.recorded_verdict = Verdict::kCancelled;
      return eval;
    }
    if (options.max_evaluations.has_value() &&
        result.evaluations_used >= *options.max_evaluations) {
      eval.status = detail::EvalStatus::kBudgetExhausted;
      eval.recorded_verdict = Verdict::kBudgetExhausted;
      return eval;
    }

    const PredicateResult<FailureKeyT> pred = std::invoke(predicate, candidate);
    return record_evaluation(pred, candidate.size(), phase, trial_drop);
  };

  // Exhaustive single-deletion pass over every element in `current_indices`.
  // Repeats from index 0 if any deletion is unexpectedly accepted so that
  // `single_deletion_checks` matches the exact final `current_indices` 1:1.
  const auto run_exhaustive_single_delete =
      [&](std::string_view phase) -> std::optional<ReductionOutcome> {
    std::vector<std::size_t> single_drop(1U, 0U);
    while (true) {
      result.single_deletion_checks.clear();
      result.single_deletion_checks.reserve(current_indices.size());
      bool accepted_any = false;
      std::size_t pos = 0U;
      while (pos < current_indices.size()) {
        candidate_buffer.clear();
        for (std::size_t keep_pos = 0U; keep_pos < current_indices.size(); ++keep_pos) {
          if (keep_pos != pos) {
            candidate_buffer.push_back(input[current_indices[keep_pos]]);
          }
        }
        single_drop[0] = current_indices[pos];
        const detail::EvalOutcome eval = evaluate(candidate_buffer, phase, single_drop);
        if (eval.status == detail::EvalStatus::kBudgetExhausted ||
            eval.status == detail::EvalStatus::kCancelled ||
            eval.status == detail::EvalStatus::kInternalError) {
          return detail::ToReductionOutcome(eval.status);
        }
        if (eval.status == detail::EvalStatus::kAccepted) {
          removed_from_input = detail::MergeDisjointSorted(removed_from_input, single_drop);
          current_indices.erase(current_indices.begin() + static_cast<std::ptrdiff_t>(pos));
          accepted_any = true;
          result.single_deletion_checks.clear();
        } else {
          SingleDeletionCheck check;
          check.retained_event_id =
              static_cast<EventId>(std::invoke(id_of, input[current_indices[pos]]));
          check.removal_status = eval.recorded_verdict;
          check.removal_failure_key_json = eval.failure_key_json;
          check.removal_reason = eval.reason;
          result.single_deletion_checks.push_back(std::move(check));
          ++pos;
        }
      }
      if (!accepted_any) {
        return std::nullopt;
      }
    }
  };

  // Record the pre-verified baseline (counting it as evaluation #1 without
  // replaying it twice) or evaluate the unmodified baseline trace first.
  const std::vector<std::size_t> empty_drop;
  detail::EvalOutcome baseline_eval;
  if (preverified_baseline != nullptr) {
    if (options.max_evaluations.has_value() && *options.max_evaluations == 0U) {
      return finalize_partial(ReductionOutcome::kBudgetExhausted);
    }
    baseline_eval = record_evaluation(*preverified_baseline, input.size(), "baseline", empty_drop);
  } else {
    baseline_eval = evaluate(input, "baseline", empty_drop);
  }
  if (baseline_eval.status == detail::EvalStatus::kBudgetExhausted ||
      baseline_eval.status == detail::EvalStatus::kCancelled ||
      baseline_eval.status == detail::EvalStatus::kInternalError) {
    return finalize_partial(detail::ToReductionOutcome(baseline_eval.status));
  }
  if (baseline_eval.status != detail::EvalStatus::kAccepted) {
    return finalize_partial(ReductionOutcome::kBaselineNotReproduced);
  }
  result.baseline_target = baseline_target;
  if (preverified_baseline != nullptr && options.max_evaluations.has_value() &&
      *options.max_evaluations == 1U) {
    return finalize_partial(ReductionOutcome::kBudgetExhausted);
  }

  // Ordered complement-based delta debugging (Zeller / Debugging Book).
  // When `reverse_order` is true, complements are tried from right to left so
  // trailing irrelevant events are pruned earlier.
  const auto run_ddmin_loop = [&](std::string_view phase,
                                  bool reverse_order) -> std::optional<ReductionOutcome> {
    std::size_t chunk_count = 2U;
    std::vector<std::size_t> chunk_drop;
    while (current_indices.size() >= 2U) {
      const std::size_t cur_size = current_indices.size();
      const std::size_t clamped_chunks = std::min(chunk_count, cur_size);
      const std::size_t base_chunk_size = cur_size / clamped_chunks;
      const std::size_t remainder = cur_size % clamped_chunks;

      bool reduced = false;
      for (std::size_t step = 0U; step < clamped_chunks; ++step) {
        const std::size_t chunk_idx = reverse_order ? (clamped_chunks - 1U - step) : step;
        const std::size_t chunk_start =
            chunk_idx * base_chunk_size + std::min(chunk_idx, remainder);
        const std::size_t chunk_len = base_chunk_size + (chunk_idx < remainder ? 1U : 0U);
        const std::size_t chunk_end = chunk_start + chunk_len;

        candidate_buffer.clear();
        for (std::size_t keep_pos = 0U; keep_pos < chunk_start; ++keep_pos) {
          candidate_buffer.push_back(input[current_indices[keep_pos]]);
        }
        for (std::size_t keep_pos = chunk_end; keep_pos < cur_size; ++keep_pos) {
          candidate_buffer.push_back(input[current_indices[keep_pos]]);
        }
        chunk_drop.clear();
        chunk_drop.reserve(chunk_len);
        for (std::size_t drop_pos = chunk_start; drop_pos < chunk_end; ++drop_pos) {
          chunk_drop.push_back(current_indices[drop_pos]);
        }

        const detail::EvalOutcome eval = evaluate(candidate_buffer, phase, chunk_drop);
        if (eval.status == detail::EvalStatus::kBudgetExhausted ||
            eval.status == detail::EvalStatus::kCancelled ||
            eval.status == detail::EvalStatus::kInternalError) {
          return detail::ToReductionOutcome(eval.status);
        }
        if (eval.status == detail::EvalStatus::kAccepted) {
          removed_from_input = detail::MergeDisjointSorted(removed_from_input, chunk_drop);
          current_indices.erase(current_indices.begin() + static_cast<std::ptrdiff_t>(chunk_start),
                                current_indices.begin() + static_cast<std::ptrdiff_t>(chunk_end));
          chunk_count =
              std::min(std::max<std::size_t>(clamped_chunks - 1U, 2U), current_indices.size());
          reduced = true;
          break;
        }
      }

      if (!reduced) {
        if (clamped_chunks < cur_size) {
          chunk_count = (clamped_chunks > cur_size / 2U) ? cur_size : clamped_chunks * 2U;
        } else {
          break;
        }
      }
    }
    return std::nullopt;
  };

  // Repeats right-to-left adjacent-pair sweeps (even-aligned then odd-aligned)
  // until no adjacent pair can be deleted, catching coupled pairs (e.g., setup
  // and teardown) and nested pairs. At most `floor(N^2 / 4)` evaluations total.
  const auto run_adjacent_pair_sweeps =
      [&](std::string_view phase, bool skip_initial_even) -> std::optional<ReductionOutcome> {
    std::vector<std::size_t> pair_drop(2U, 0U);
    bool first_pass = true;
    while (current_indices.size() >= 3U) {
      bool accepted_any = false;

      if (!(first_pass && skip_initial_even)) {
        std::size_t block_end = current_indices.size();
        while (block_end >= 2U) {
          const std::size_t block_start = block_end - 2U;
          candidate_buffer.clear();
          for (std::size_t keep_pos = 0U; keep_pos < block_start; ++keep_pos) {
            candidate_buffer.push_back(input[current_indices[keep_pos]]);
          }
          for (std::size_t keep_pos = block_end; keep_pos < current_indices.size(); ++keep_pos) {
            candidate_buffer.push_back(input[current_indices[keep_pos]]);
          }
          pair_drop[0] = current_indices[block_start];
          pair_drop[1] = current_indices[block_start + 1U];

          const detail::EvalOutcome eval = evaluate(candidate_buffer, phase, pair_drop);
          if (eval.status == detail::EvalStatus::kBudgetExhausted ||
              eval.status == detail::EvalStatus::kCancelled ||
              eval.status == detail::EvalStatus::kInternalError) {
            return detail::ToReductionOutcome(eval.status);
          }
          if (eval.status == detail::EvalStatus::kAccepted) {
            removed_from_input = detail::MergeDisjointSorted(removed_from_input, pair_drop);
            current_indices.erase(
                current_indices.begin() + static_cast<std::ptrdiff_t>(block_start),
                current_indices.begin() + static_cast<std::ptrdiff_t>(block_end));
            accepted_any = true;
          }
          block_end = block_start;
        }
      }

      if (current_indices.size() >= 3U) {
        std::size_t block_end = current_indices.size() - 1U;
        while (block_end >= 2U) {
          const std::size_t block_start = block_end - 2U;
          candidate_buffer.clear();
          for (std::size_t keep_pos = 0U; keep_pos < block_start; ++keep_pos) {
            candidate_buffer.push_back(input[current_indices[keep_pos]]);
          }
          for (std::size_t keep_pos = block_end; keep_pos < current_indices.size(); ++keep_pos) {
            candidate_buffer.push_back(input[current_indices[keep_pos]]);
          }
          pair_drop[0] = current_indices[block_start];
          pair_drop[1] = current_indices[block_start + 1U];

          const detail::EvalOutcome eval = evaluate(candidate_buffer, phase, pair_drop);
          if (eval.status == detail::EvalStatus::kBudgetExhausted ||
              eval.status == detail::EvalStatus::kCancelled ||
              eval.status == detail::EvalStatus::kInternalError) {
            return detail::ToReductionOutcome(eval.status);
          }
          if (eval.status == detail::EvalStatus::kAccepted) {
            removed_from_input = detail::MergeDisjointSorted(removed_from_input, pair_drop);
            current_indices.erase(
                current_indices.begin() + static_cast<std::ptrdiff_t>(block_start),
                current_indices.begin() + static_cast<std::ptrdiff_t>(block_end));
            accepted_any = true;
          }
          block_end = block_start;
        }
      }

      first_pass = false;
      if (!accepted_any) {
        break;
      }
    }
    return std::nullopt;
  };

  // Exhaustive single-deletion pass testing retained positions in caller-given
  // priority order while recording `single_deletion_checks` in canonical source
  // order. Restarts immediately if any deletion is accepted so the returned
  // checks correspond 1:1 to the exact final `reduced_items`.
  const auto run_ordered_exhaustive_single_delete =
      [&](std::string_view phase,
          const std::vector<std::uint32_t>* priority) -> std::optional<ReductionOutcome> {
    std::vector<std::size_t> single_drop(1U, 0U);
    std::vector<std::size_t> visit_positions;
    std::vector<SingleDeletionCheck> checks;
    std::vector<std::uint8_t> check_done;

    const auto commit_partial_checks = [&]() {
      result.single_deletion_checks.clear();
      for (std::size_t idx = 0U; idx < check_done.size(); ++idx) {
        if (check_done[idx] != 0U) {
          result.single_deletion_checks.push_back(std::move(checks[idx]));
        }
      }
    };

    while (true) {
      const std::size_t cur_size = current_indices.size();
      visit_positions.clear();
      visit_positions.reserve(cur_size);
      for (std::size_t pos = 0U; pos < cur_size; ++pos) {
        visit_positions.push_back(pos);
      }
      if (priority != nullptr) {
        std::sort(visit_positions.begin(), visit_positions.end(),
                  [&](std::size_t lhs_pos, std::size_t rhs_pos) {
                    const std::size_t lhs_orig = current_indices[lhs_pos];
                    const std::size_t rhs_orig = current_indices[rhs_pos];
                    if ((*priority)[lhs_orig] != (*priority)[rhs_orig]) {
                      return (*priority)[lhs_orig] < (*priority)[rhs_orig];
                    }
                    return lhs_orig > rhs_orig;
                  });
      } else {
        std::reverse(visit_positions.begin(), visit_positions.end());
      }

      checks.assign(cur_size, SingleDeletionCheck{});
      check_done.assign(cur_size, 0U);
      result.single_deletion_checks.clear();
      bool accepted_any = false;

      for (const std::size_t pos : visit_positions) {
        candidate_buffer.clear();
        for (std::size_t keep_pos = 0U; keep_pos < cur_size; ++keep_pos) {
          if (keep_pos != pos) {
            candidate_buffer.push_back(input[current_indices[keep_pos]]);
          }
        }
        single_drop[0] = current_indices[pos];
        const detail::EvalOutcome eval = evaluate(candidate_buffer, phase, single_drop);
        if (eval.status == detail::EvalStatus::kBudgetExhausted ||
            eval.status == detail::EvalStatus::kCancelled ||
            eval.status == detail::EvalStatus::kInternalError) {
          commit_partial_checks();
          return detail::ToReductionOutcome(eval.status);
        }
        if (eval.status == detail::EvalStatus::kAccepted) {
          removed_from_input = detail::MergeDisjointSorted(removed_from_input, single_drop);
          current_indices.erase(current_indices.begin() + static_cast<std::ptrdiff_t>(pos));
          accepted_any = true;
          break;
        }
        SingleDeletionCheck check;
        check.retained_event_id =
            static_cast<EventId>(std::invoke(id_of, input[current_indices[pos]]));
        check.removal_status = eval.recorded_verdict;
        check.removal_failure_key_json = eval.failure_key_json;
        check.removal_reason = eval.reason;
        checks[pos] = std::move(check);
        check_done[pos] = 1U;
      }

      if (!accepted_any) {
        result.single_deletion_checks = std::move(checks);
        return std::nullopt;
      }
    }
  };

  if (options.strategy == ReductionStrategy::kSingleDelete) {
    // For kSingleDelete, the terminating pass with zero accepted deletions is
    // itself an uninterrupted exhaustive single-deletion check over every item
    // in the exact final `reduced_items` (avoids duplicating the final N checks).
    if (const std::optional<ReductionOutcome> abort_outcome =
            run_exhaustive_single_delete("single_delete");
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
    }
  } else if (options.strategy == ReductionStrategy::kDdmin) {
    if (const std::optional<ReductionOutcome> abort_outcome =
            run_ddmin_loop("ddmin", /*reverse_order=*/false);
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
    }
    // Explicit uninterrupted final exhaustive single-deletion verification pass.
    if (const std::optional<ReductionOutcome> abort_outcome =
            run_exhaustive_single_delete("final_verify");
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
    }
  } else if (options.strategy == ReductionStrategy::kHierarchical) {
    bool ran_chunk2_no_accept = false;
    if (current_indices.size() >= 4U) {
      std::size_t chunk_size = detail::LargestPow2AtMost(current_indices.size() / 2U);
      std::vector<std::size_t> chunk_drop;
      while (chunk_size >= 2U && current_indices.size() >= 4U) {
        bool level_accepted = false;
        std::size_t block_end = current_indices.size();
        while (block_end > 0U) {
          const std::size_t block_len = std::min(chunk_size, block_end);
          const std::size_t block_start = block_end - block_len;
          const bool skip_full_drop = (block_start == 0U && block_end == current_indices.size());
          const bool skip_pair_tail = (chunk_size == 2U && block_len < 2U);
          if (!skip_full_drop && !skip_pair_tail) {
            candidate_buffer.clear();
            for (std::size_t keep_pos = 0U; keep_pos < block_start; ++keep_pos) {
              candidate_buffer.push_back(input[current_indices[keep_pos]]);
            }
            for (std::size_t keep_pos = block_end; keep_pos < current_indices.size(); ++keep_pos) {
              candidate_buffer.push_back(input[current_indices[keep_pos]]);
            }
            chunk_drop.clear();
            chunk_drop.reserve(block_len);
            for (std::size_t drop_pos = block_start; drop_pos < block_end; ++drop_pos) {
              chunk_drop.push_back(current_indices[drop_pos]);
            }
            const detail::EvalOutcome eval = evaluate(candidate_buffer, "hierarchical", chunk_drop);
            if (eval.status == detail::EvalStatus::kBudgetExhausted ||
                eval.status == detail::EvalStatus::kCancelled ||
                eval.status == detail::EvalStatus::kInternalError) {
              return finalize_partial(detail::ToReductionOutcome(eval.status));
            }
            if (eval.status == detail::EvalStatus::kAccepted) {
              removed_from_input = detail::MergeDisjointSorted(removed_from_input, chunk_drop);
              current_indices.erase(
                  current_indices.begin() + static_cast<std::ptrdiff_t>(block_start),
                  current_indices.begin() + static_cast<std::ptrdiff_t>(block_end));
              level_accepted = true;
            }
          }
          block_end = block_start;
        }
        if (chunk_size == 2U && !level_accepted) {
          ran_chunk2_no_accept = true;
        }
        if (current_indices.size() < 4U) {
          break;
        }
        const std::size_t next_cap = detail::LargestPow2AtMost(current_indices.size() / 2U);
        chunk_size = std::min(chunk_size / 2U, next_cap);
      }
    }

    if (const std::optional<ReductionOutcome> abort_outcome =
            run_adjacent_pair_sweeps("hierarchical_pair", ran_chunk2_no_accept);
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
    }

    // Explicit uninterrupted final exhaustive single-deletion verification pass.
    if (const std::optional<ReductionOutcome> abort_outcome =
            run_exhaustive_single_delete("final_verify");
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
    }
  } else if (options.strategy == ReductionStrategy::kProbdd ||
             options.strategy == ReductionStrategy::kWprobdd) {
    const bool use_weights = (options.strategy == ReductionStrategy::kWprobdd);
    if (const std::optional<ReductionOutcome> abort_outcome =
            detail::RunProbdd(use_weights, input, current_indices, removed_from_input,
                              candidate_buffer, options, evaluate);
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
    }
    // Explicit uninterrupted final exhaustive single-deletion verification pass.
    if (const std::optional<ReductionOutcome> abort_outcome =
            run_exhaustive_single_delete("final_verify");
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
    }
  } else {
    // ReductionStrategy::kDependency.
    if (options.is_cancelled && options.is_cancelled()) {
      return finalize_partial(ReductionOutcome::kCancelled);
    }
    detail::SanitizedDependencyHint hints;
    if (current_indices.size() >= 2U) {
      bool loaded_from_provider = false;
      using DecayedDependencyFn = std::decay_t<DependencyFn>;
      if constexpr (!std::is_same_v<DecayedDependencyFn, std::nullptr_t>) {
        if constexpr (std::is_pointer_v<DecayedDependencyFn> ||
                      detail::IsStdFunction<DecayedDependencyFn>::value) {
          if (dependency_provider != nullptr) {
            const DependencyHint raw = std::invoke(dependency_provider, input, baseline_target);
            hints = detail::SanitizeDependencyHint(raw, input.size());
            loaded_from_provider = true;
          }
        } else {
          const DependencyHint raw = std::invoke(dependency_provider, input, baseline_target);
          hints = detail::SanitizeDependencyHint(raw, input.size());
          loaded_from_provider = true;
        }
      }
      if (!loaded_from_provider && options.dependency_hint.has_value()) {
        hints = detail::SanitizeDependencyHint(*options.dependency_hint, input.size());
      }
    }

    if (!hints.has_hints) {
      // No advisory hints: deterministic reverse-index complement ddmin,
      // adjacent-pair sweep, and reverse-order exhaustive final_verify.
      if (const std::optional<ReductionOutcome> abort_outcome =
              run_ddmin_loop("dependency_fallback", /*reverse_order=*/true);
          abort_outcome.has_value()) {
        return finalize_partial(*abort_outcome);
      }
      if (const std::optional<ReductionOutcome> abort_outcome =
              run_adjacent_pair_sweeps("dependency_group", /*skip_initial_even=*/false);
          abort_outcome.has_value()) {
        return finalize_partial(*abort_outcome);
      }
      if (const std::optional<ReductionOutcome> abort_outcome =
              run_ordered_exhaustive_single_delete("final_verify", nullptr);
          abort_outcome.has_value()) {
        return finalize_partial(*abort_outcome);
      }
    } else {
      std::vector<std::uint8_t> active_mask(input.size(), 0U);
      for (const std::size_t orig_idx : current_indices) {
        active_mask[orig_idx] = 1U;
      }
      std::vector<std::uint8_t> drop_mask(input.size(), 0U);

      // Applies a strictly sorted list of active original indices to drop.
      // Returns `{accepted, abort_outcome}`.
      const auto try_drop_sorted = [&](const std::vector<std::size_t>& drop_sorted,
                                       std::string_view phase,
                                       bool& accepted_out) -> std::optional<ReductionOutcome> {
        accepted_out = false;
        if (drop_sorted.empty() || drop_sorted.size() >= current_indices.size()) {
          return std::nullopt;
        }
        for (const std::size_t orig_idx : drop_sorted) {
          drop_mask[orig_idx] = 1U;
        }
        candidate_buffer.clear();
        for (const std::size_t orig_idx : current_indices) {
          if (drop_mask[orig_idx] == 0U) {
            candidate_buffer.push_back(input[orig_idx]);
          }
        }
        const detail::EvalOutcome eval = evaluate(candidate_buffer, phase, drop_sorted);
        if (eval.status == detail::EvalStatus::kBudgetExhausted ||
            eval.status == detail::EvalStatus::kCancelled ||
            eval.status == detail::EvalStatus::kInternalError) {
          for (const std::size_t orig_idx : drop_sorted) {
            drop_mask[orig_idx] = 0U;
          }
          return detail::ToReductionOutcome(eval.status);
        }
        if (eval.status == detail::EvalStatus::kAccepted) {
          accepted_out = true;
          removed_from_input = detail::MergeDisjointSorted(removed_from_input, drop_sorted);
          std::size_t write_pos = 0U;
          for (std::size_t read_pos = 0U; read_pos < current_indices.size(); ++read_pos) {
            const std::size_t orig_idx = current_indices[read_pos];
            if (drop_mask[orig_idx] == 0U) {
              current_indices[write_pos++] = orig_idx;
            } else {
              active_mask[orig_idx] = 0U;
            }
          }
          current_indices.resize(write_pos);
        }
        for (const std::size_t orig_idx : drop_sorted) {
          drop_mask[orig_idx] = 0U;
        }
        return std::nullopt;
      };

      // Stage 1: coarse-to-fine removal of items outside the backward
      // dependency cone of any priority > min_priority seed.
      if (hints.has_priority_spread && current_indices.size() >= 2U) {
        const detail::CompactGraph dep_graph =
            detail::BuildCompactGraph(input.size(), hints.edges, /*reverse_edges=*/false);
        std::vector<std::uint8_t> in_cone(input.size(), 0U);
        std::vector<std::size_t> stack;
        for (const std::size_t orig_idx : current_indices) {
          if (hints.priority[orig_idx] > hints.min_priority) {
            in_cone[orig_idx] = 1U;
            stack.push_back(orig_idx);
          }
        }
        while (!stack.empty()) {
          const std::size_t node = stack.back();
          stack.pop_back();
          const std::size_t begin = dep_graph.offsets[node];
          const std::size_t end = dep_graph.offsets[node + 1U];
          for (std::size_t edge_idx = begin; edge_idx < end; ++edge_idx) {
            const std::size_t dep = dep_graph.targets[edge_idx];
            if (in_cone[dep] == 0U) {
              in_cone[dep] = 1U;
              stack.push_back(dep);
            }
          }
        }

        std::vector<std::size_t> unreached;
        for (const std::size_t orig_idx : current_indices) {
          if (in_cone[orig_idx] == 0U) {
            unreached.push_back(orig_idx);
          }
        }

        if (!unreached.empty() && unreached.size() < current_indices.size()) {
          bool all_dropped = false;
          if (const std::optional<ReductionOutcome> abort_outcome =
                  try_drop_sorted(unreached, "dependency_slice", all_dropped);
              abort_outcome.has_value()) {
            return finalize_partial(*abort_outcome);
          }
          if (!all_dropped && unreached.size() >= 2U) {
            std::vector<std::size_t> slice_drop;
            std::size_t slice_chunk = detail::LargestPow2AtMost(unreached.size() - 1U);
            while (slice_chunk >= 1U && current_indices.size() >= 2U) {
              std::size_t block_end = unreached.size();
              while (block_end > 0U && current_indices.size() >= 2U) {
                const std::size_t block_len = std::min(slice_chunk, block_end);
                const std::size_t block_start = block_end - block_len;
                slice_drop.clear();
                slice_drop.reserve(block_len);
                for (std::size_t pos = block_start; pos < block_end; ++pos) {
                  const std::size_t orig_idx = unreached[pos];
                  if (active_mask[orig_idx] != 0U) {
                    slice_drop.push_back(orig_idx);
                  }
                }
                if (!slice_drop.empty() && slice_drop.size() < current_indices.size()) {
                  bool chunk_accepted = false;
                  if (const std::optional<ReductionOutcome> abort_outcome =
                          try_drop_sorted(slice_drop, "dependency_slice", chunk_accepted);
                      abort_outcome.has_value()) {
                    return finalize_partial(*abort_outcome);
                  }
                }
                block_end = block_start;
              }
              if (slice_chunk == 1U) {
                break;
              }
              slice_chunk /= 2U;
            }
          }
        }
      }

      // Stage 2: remove closed co-dependent groups (weakly connected components
      // first, then bounded forward-closed dependent subsets).
      if (!hints.edges.empty() && current_indices.size() >= 3U) {
        // Stage 2a: weakly connected components restricted to active nodes.
        detail::DeterministicDisjointSet dsu(input.size());
        for (const auto& edge : hints.edges) {
          if (active_mask[edge.first] != 0U && active_mask[edge.second] != 0U) {
            dsu.Unite(edge.first, edge.second);
          }
        }
        std::vector<std::size_t> comp_slot(input.size(), input.size());
        struct GroupCandidate {
          std::uint32_t max_prio = 0U;
          std::size_t min_orig = 0U;
          std::vector<std::size_t> members;
        };
        std::vector<GroupCandidate> components;
        for (const std::size_t orig_idx : current_indices) {
          const std::size_t root = dsu.Find(orig_idx);
          if (comp_slot[root] == input.size()) {
            comp_slot[root] = components.size();
            GroupCandidate comp;
            comp.max_prio = hints.priority[orig_idx];
            comp.min_orig = orig_idx;
            comp.members.push_back(orig_idx);
            components.push_back(std::move(comp));
          } else {
            GroupCandidate& comp = components[comp_slot[root]];
            comp.max_prio = std::max(comp.max_prio, hints.priority[orig_idx]);
            comp.members.push_back(orig_idx);
          }
        }
        std::vector<std::size_t> comp_order;
        comp_order.reserve(components.size());
        for (std::size_t c_idx = 0U; c_idx < components.size(); ++c_idx) {
          if (components[c_idx].members.size() >= 2U &&
              components[c_idx].members.size() < current_indices.size()) {
            comp_order.push_back(c_idx);
          }
        }
        std::sort(comp_order.begin(), comp_order.end(), [&](std::size_t lhs, std::size_t rhs) {
          const GroupCandidate& a = components[lhs];
          const GroupCandidate& b = components[rhs];
          if (a.max_prio != b.max_prio) {
            return a.max_prio < b.max_prio;
          }
          return a.min_orig > b.min_orig;
        });
        std::vector<std::size_t> active_group;
        for (const std::size_t c_idx : comp_order) {
          if (current_indices.size() < 3U) {
            break;
          }
          active_group.clear();
          for (const std::size_t orig_idx : components[c_idx].members) {
            if (active_mask[orig_idx] != 0U) {
              active_group.push_back(orig_idx);
            }
          }
          if (active_group.size() >= 2U && active_group.size() < current_indices.size()) {
            bool group_accepted = false;
            if (const std::optional<ReductionOutcome> abort_outcome =
                    try_drop_sorted(active_group, "dependency_group", group_accepted);
                abort_outcome.has_value()) {
              return finalize_partial(*abort_outcome);
            }
          }
        }

        // Stage 2b: forward-closed dependent subsets `F(u)` computed on the fly
        // along reverse edges `to -> from` with bounded total edge visits.
        if (current_indices.size() >= 3U) {
          const detail::CompactGraph rev_graph =
              detail::BuildCompactGraph(input.size(), hints.edges, /*reverse_edges=*/true);
          std::vector<std::size_t> roots = current_indices;
          std::sort(roots.begin(), roots.end(), [&](std::size_t lhs, std::size_t rhs) {
            if (hints.priority[lhs] != hints.priority[rhs]) {
              return hints.priority[lhs] < hints.priority[rhs];
            }
            return lhs < rhs;
          });
          std::vector<std::uint32_t> visit_stamp(input.size(), 0U);
          std::uint32_t current_stamp = 0U;
          std::vector<std::size_t> queue;
          std::vector<std::size_t> closure;
          detail::ExactSetDedup dedup;
          const std::size_t edge_visit_budget = std::max(
              detail::kMinClosureEdgeBudget, 16U * (current_indices.size() + hints.edges.size()));
          std::size_t edge_visits = 0U;

          for (const std::size_t root : roots) {
            if (current_indices.size() < 3U || edge_visits >= edge_visit_budget) {
              break;
            }
            if (active_mask[root] == 0U) {
              continue;
            }
            if (hints.has_priority_spread && hints.priority[root] == hints.max_priority) {
              continue;
            }
            ++current_stamp;
            if (current_stamp == 0U) {
              visit_stamp.assign(input.size(), 0U);
              current_stamp = 1U;
            }
            queue.clear();
            closure.clear();
            visit_stamp[root] = current_stamp;
            queue.push_back(root);
            bool touches_max_prio = false;
            bool aborted_bfs = false;
            for (std::size_t q_pos = 0U; q_pos < queue.size(); ++q_pos) {
              const std::size_t node = queue[q_pos];
              closure.push_back(node);
              const std::size_t begin = rev_graph.offsets[node];
              const std::size_t end = rev_graph.offsets[node + 1U];
              for (std::size_t edge_idx = begin; edge_idx < end; ++edge_idx) {
                ++edge_visits;
                if (edge_visits > edge_visit_budget) {
                  aborted_bfs = true;
                  break;
                }
                const std::size_t dependent = rev_graph.targets[edge_idx];
                if (active_mask[dependent] != 0U && visit_stamp[dependent] != current_stamp) {
                  visit_stamp[dependent] = current_stamp;
                  if (hints.has_priority_spread &&
                      hints.priority[dependent] == hints.max_priority) {
                    touches_max_prio = true;
                  }
                  queue.push_back(dependent);
                }
              }
              if (aborted_bfs || touches_max_prio) {
                break;
              }
            }
            if (aborted_bfs || touches_max_prio || closure.size() < 2U ||
                closure.size() >= current_indices.size()) {
              continue;
            }
            std::sort(closure.begin(), closure.end());
            if (dedup.ContainsOrInsert(closure)) {
              continue;
            }
            bool closure_accepted = false;
            if (const std::optional<ReductionOutcome> abort_outcome =
                    try_drop_sorted(closure, "dependency_group", closure_accepted);
                abort_outcome.has_value()) {
              return finalize_partial(*abort_outcome);
            }
          }
        }
      }

      // Stage 3: if hints were incomplete or adversarial and the trace is still
      // large, fall back to right-to-left complement ddmin (`O(k log(N/k))`).
      if (current_indices.size() > detail::kDependencyFallbackThreshold) {
        if (const std::optional<ReductionOutcome> abort_outcome =
                run_ddmin_loop("dependency_fallback", /*reverse_order=*/true);
            abort_outcome.has_value()) {
          return finalize_partial(*abort_outcome);
        }
      }

      // Stage 4: explicit uninterrupted exhaustive single-deletion verification
      // ordered by ascending `(removal_priority, -orig_index)` while emitting
      // `single_deletion_checks` in canonical source order.
      if (const std::optional<ReductionOutcome> abort_outcome =
              run_ordered_exhaustive_single_delete("final_verify", &hints.priority);
          abort_outcome.has_value()) {
        return finalize_partial(*abort_outcome);
      }
    }
  }

  result.outcome = ReductionOutcome::kVerified1Minimal;
  result.one_minimal_verified = true;
  result.cold_replay_verified = false;
  result.reduced_items = detail::MaterializeItems(input, current_indices);
  result.reduced_count = result.reduced_items.size();
  return result;
}

}  // namespace detail

template <typename ItemT, typename FailureKeyT, typename PredicateFn, typename KeyToJsonFn,
          typename IdFn>
ReductionResult<ItemT, FailureKeyT> ReduceSequence(const std::vector<ItemT>& input,
                                                   const FailureKeyT& baseline_target,
                                                   PredicateFn&& predicate,
                                                   KeyToJsonFn&& key_to_json, IdFn&& id_of,
                                                   const ReduceOptions& options = {}) {
  return detail::ReduceSequenceImpl(
      input, baseline_target, static_cast<const PredicateResult<FailureKeyT>*>(nullptr),
      std::forward<PredicateFn>(predicate), std::forward<KeyToJsonFn>(key_to_json),
      std::forward<IdFn>(id_of), nullptr, options);
}

// Reuses a caller-executed baseline evaluation as `evaluations_used = 1` so
// `options.max_evaluations` is honored without replaying `input` a second time.
template <typename ItemT, typename FailureKeyT, typename PredicateFn, typename KeyToJsonFn,
          typename IdFn>
ReductionResult<ItemT, FailureKeyT> ReduceSequenceWithBaseline(
    const std::vector<ItemT>& input, const FailureKeyT& baseline_target,
    const PredicateResult<FailureKeyT>& preverified_baseline, PredicateFn&& predicate,
    KeyToJsonFn&& key_to_json, IdFn&& id_of, const ReduceOptions& options = {}) {
  return detail::ReduceSequenceImpl(
      input, baseline_target, &preverified_baseline, std::forward<PredicateFn>(predicate),
      std::forward<KeyToJsonFn>(key_to_json), std::forward<IdFn>(id_of), nullptr, options);
}

// Invokes `dependency_provider(input, baseline_target)` once after the baseline
// check succeeds (when `options.strategy == kDependency` and `input.size() >= 2`)
// to obtain strictly advisory source-index causal edges and removal priorities.
template <typename ItemT, typename FailureKeyT, typename PredicateFn, typename KeyToJsonFn,
          typename IdFn, typename DependencyFn>
ReductionResult<ItemT, FailureKeyT> ReduceSequenceWithDependencies(
    const std::vector<ItemT>& input, const FailureKeyT& baseline_target, PredicateFn&& predicate,
    KeyToJsonFn&& key_to_json, IdFn&& id_of, DependencyFn&& dependency_provider,
    const ReduceOptions& options = DefaultDependencyReduceOptions()) {
  return detail::ReduceSequenceImpl(
      input, baseline_target, static_cast<const PredicateResult<FailureKeyT>*>(nullptr),
      std::forward<PredicateFn>(predicate), std::forward<KeyToJsonFn>(key_to_json),
      std::forward<IdFn>(id_of), std::forward<DependencyFn>(dependency_provider), options);
}

// Combines a pre-verified baseline result with an advisory dependency provider.
template <typename ItemT, typename FailureKeyT, typename PredicateFn, typename KeyToJsonFn,
          typename IdFn, typename DependencyFn>
ReductionResult<ItemT, FailureKeyT> ReduceSequenceWithBaselineAndDependencies(
    const std::vector<ItemT>& input, const FailureKeyT& baseline_target,
    const PredicateResult<FailureKeyT>& preverified_baseline, PredicateFn&& predicate,
    KeyToJsonFn&& key_to_json, IdFn&& id_of, DependencyFn&& dependency_provider,
    const ReduceOptions& options = DefaultDependencyReduceOptions()) {
  return detail::ReduceSequenceImpl(
      input, baseline_target, &preverified_baseline, std::forward<PredicateFn>(predicate),
      std::forward<KeyToJsonFn>(key_to_json), std::forward<IdFn>(id_of),
      std::forward<DependencyFn>(dependency_provider), options);
}

template <typename ItemT, typename FailureKeyT, typename KeyToJsonFn, typename IdFn>
std::string SerializeVerificationJson(const ReductionResult<ItemT, FailureKeyT>& result,
                                      KeyToJsonFn&& key_to_json, IdFn&& id_of) {
  std::string out;
  out.reserve(512U + result.reduced_items.size() * 16U +
              result.single_deletion_checks.size() * 96U + result.trials.size() * 96U);

  out.append("{\"schema\":\"replayfold.verification\",\"schema_version\":");
  detail::AppendDecimalU64(out, kVerificationSchemaVersion);

  out.append(",\"strategy\":");
  detail::AppendJsonString(out, ToString(result.strategy));

  out.append(",\"outcome\":");
  detail::AppendJsonString(out, ToString(result.outcome));

  out.append(",\"one_minimal_verified\":");
  out.append(result.one_minimal_verified ? "true" : "false");

  out.append(",\"cold_replay_verified\":");
  out.append(result.cold_replay_verified ? "true" : "false");

  out.append(",\"non_monotonic_observed\":");
  out.append(result.non_monotonic_observed ? "true" : "false");

  out.append(",\"original_count\":");
  detail::AppendDecimalU64(out, static_cast<std::uint64_t>(result.original_count));

  out.append(",\"reduced_count\":");
  detail::AppendDecimalU64(out, static_cast<std::uint64_t>(result.reduced_count));

  out.append(",\"evaluations_used\":");
  detail::AppendDecimalU64(out, result.evaluations_used);

  out.append(",\"invalid_candidates\":");
  detail::AppendDecimalU64(out, result.invalid_candidates);

  out.append(",\"budget_limit\":");
  if (result.budget_limit.has_value()) {
    detail::AppendDecimalU64(out, *result.budget_limit);
  } else {
    out.append("null");
  }

  out.append(",\"retained_event_ids\":[");
  for (std::size_t idx = 0U; idx < result.reduced_items.size(); ++idx) {
    if (idx > 0U) {
      out.push_back(',');
    }
    detail::AppendJsonIdString(out,
                               static_cast<EventId>(std::invoke(id_of, result.reduced_items[idx])));
  }
  out.push_back(']');

  out.append(",\"baseline_target\":");
  if (result.baseline_target.has_value()) {
    out.append(std::invoke(key_to_json, *result.baseline_target));
  } else {
    out.append("null");
  }

  out.append(",\"single_deletion_checks\":[");
  for (std::size_t idx = 0U; idx < result.single_deletion_checks.size(); ++idx) {
    if (idx > 0U) {
      out.push_back(',');
    }
    const SingleDeletionCheck& check = result.single_deletion_checks[idx];
    out.append("{\"retained_event_id\":");
    detail::AppendJsonIdString(out, check.retained_event_id);
    out.append(",\"removal_status\":");
    detail::AppendJsonString(out, ToString(check.removal_status));
    out.append(",\"removal_failure_key\":");
    out.append(check.removal_failure_key_json.empty() ? "null" : check.removal_failure_key_json);
    out.append(",\"removal_reason\":");
    detail::AppendJsonString(out, check.removal_reason);
    out.push_back('}');
  }
  out.push_back(']');

  out.append(",\"trials_truncated\":");
  out.append(result.trials_truncated ? "true" : "false");

  out.append(",\"trials\":[");
  for (std::size_t idx = 0U; idx < result.trials.size(); ++idx) {
    if (idx > 0U) {
      out.push_back(',');
    }
    const TrialRecord& trial = result.trials[idx];
    out.append("{\"trial_index\":");
    detail::AppendDecimalU64(out, trial.trial_index);
    out.append(",\"phase\":");
    detail::AppendJsonString(out, trial.phase);
    out.append(",\"candidate_size\":");
    detail::AppendDecimalU64(out, static_cast<std::uint64_t>(trial.candidate_size));
    out.append(",\"removed_event_ids\":[");
    for (std::size_t rm_idx = 0U; rm_idx < trial.removed_event_ids.size(); ++rm_idx) {
      if (rm_idx > 0U) {
        out.push_back(',');
      }
      detail::AppendJsonIdString(out, trial.removed_event_ids[rm_idx]);
    }
    out.append("],\"status\":");
    detail::AppendJsonString(out, ToString(trial.status));
    out.append(",\"failure_key\":");
    out.append(trial.failure_key_json.empty() ? "null" : trial.failure_key_json);
    out.append(",\"accepted\":");
    out.append(trial.accepted ? "true" : "false");
    out.push_back('}');
  }
  out.append("]}");

  return out;
}

}  // namespace replayfold
