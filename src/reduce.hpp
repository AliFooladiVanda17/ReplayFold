#pragma once

#include "replayfold/types.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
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
// Termination, complexity, and memory (N = input.size()):
// - Termination:
//   * `kSingleDelete` repeats passes while `m = current.size()` strictly
//     decreases; a pass with zero accepted deletions terminates immediately.
//   * `kDdmin` uses lexicographic variant `(m, m - n)` with `m >= 2` and
//     `2 <= n <= m`: accepted complements strictly decrease `m`; rejected
//     passes with `n < m` strictly increase `n`; rejected passes with `n == m`
//     exit the loop. The follow-up final verification pass strictly decreases
//     `m` on any accepted deletion and exits when a full pass accepts none.
// - Cost per check: `O(m)` candidate materialization + 1 predicate call +
//   `O(N)` bounded monotonicity bookkeeping while `!non_monotonic_observed`.
// - Worst-case predicate calls (excluding early budget/cancel/error exits):
//   * `kSingleDelete`: at most `1 + N(N + 1)/2` (`O(N^2)`). Its terminating
//     pass already exhaustively tests every item in the final `reduced_items`.
//   * `kDdmin`: baseline (`1`) + ddmin loop (at most `N^2 + 2N - 4` for `N >= 2`,
//     proved via telescoping step costs across failing `2n <= m`, failing
//     `n < m < 2n`, succeeding, and terminal `n == m` passes) + explicit
//     `final_verify` pass (`<= N` on monotone predicates, `<= N(N + 1)/2` if
//     non-monotonicity causes restarts), i.e., `O(N^2)` worst case.
//     Typical monotone case with minimal interaction size `k`: `O(k log(N/k))`.
// - Memory use:
//   * Working index lists & reusable candidate buffer: `O(N)`.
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

struct ReduceOptions {
  ReductionStrategy strategy = ReductionStrategy::kDdmin;
  std::optional<std::uint64_t> max_evaluations;
  std::size_t max_trial_log_entries = 2000U;
  std::function<bool()> is_cancelled;
};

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

}  // namespace detail

namespace detail {

template <typename ItemT, typename FailureKeyT, typename PredicateFn, typename KeyToJsonFn,
          typename IdFn>
ReductionResult<ItemT, FailureKeyT> ReduceSequenceImpl(
    const std::vector<ItemT>& input,
    const FailureKeyT& baseline_target,
    const PredicateResult<FailureKeyT>* preverified_baseline,
    PredicateFn&& predicate,
    KeyToJsonFn&& key_to_json,
    IdFn&& id_of,
    const ReduceOptions& options) {
  ReductionResult<ItemT, FailureKeyT> result;
  result.strategy = options.strategy;
  result.budget_limit = options.max_evaluations;
  result.original_count = input.size();

  // M3 will implement `kHierarchical` and `kDependency` (with optional advisory
  // dependency ordering). Fail explicitly here rather than disguising another
  // strategy as hierarchical or dependency-aware reduction.
  if (options.strategy != ReductionStrategy::kSingleDelete &&
      options.strategy != ReductionStrategy::kDdmin) {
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

  const auto record_evaluation = [&](const PredicateResult<FailureKeyT>& pred,
                                     std::size_t candidate_size, std::string_view phase,
                                     const std::vector<std::size_t>& trial_drop)
      -> detail::EvalOutcome {
    detail::EvalOutcome eval;
    ++result.evaluations_used;

    if (pred.status == Verdict::kInvalidHistory || pred.status == Verdict::kMalformedInput) {
      ++result.invalid_candidates;
    }

    const bool key_present = pred.failure_key.has_value();
    const bool matches_target =
        (pred.status == Verdict::kTargetReproduced) && key_present &&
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
          tracker.RecordRejectedMulti(
              detail::MergeDisjointSorted(removed_from_input, trial_drop));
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
    baseline_eval =
        record_evaluation(*preverified_baseline, input.size(), "baseline", empty_drop);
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

  if (options.strategy == ReductionStrategy::kSingleDelete) {
    // For kSingleDelete, the terminating pass with zero accepted deletions is
    // itself an uninterrupted exhaustive single-deletion check over every item
    // in the exact final `reduced_items` (avoids duplicating the final N checks).
    if (const std::optional<ReductionOutcome> abort_outcome =
            run_exhaustive_single_delete("single_delete");
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
    }
  } else {
    // Ordered complement-based delta debugging (Zeller / Debugging Book).
    std::size_t chunk_count = 2U;
    std::vector<std::size_t> chunk_drop;
    while (current_indices.size() >= 2U) {
      const std::size_t cur_size = current_indices.size();
      const std::size_t clamped_chunks = std::min(chunk_count, cur_size);
      const std::size_t base_chunk_size = cur_size / clamped_chunks;
      const std::size_t remainder = cur_size % clamped_chunks;

      bool reduced = false;
      for (std::size_t chunk_idx = 0U; chunk_idx < clamped_chunks; ++chunk_idx) {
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

        const detail::EvalOutcome eval = evaluate(candidate_buffer, "ddmin", chunk_drop);
        if (eval.status == detail::EvalStatus::kBudgetExhausted ||
            eval.status == detail::EvalStatus::kCancelled ||
            eval.status == detail::EvalStatus::kInternalError) {
          return finalize_partial(detail::ToReductionOutcome(eval.status));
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

    // Explicit uninterrupted final exhaustive single-deletion verification pass.
    if (const std::optional<ReductionOutcome> abort_outcome =
            run_exhaustive_single_delete("final_verify");
        abort_outcome.has_value()) {
      return finalize_partial(*abort_outcome);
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
                                                   KeyToJsonFn&& key_to_json,
                                                   IdFn&& id_of,
                                                   const ReduceOptions& options = {}) {
  return detail::ReduceSequenceImpl(
      input, baseline_target, static_cast<const PredicateResult<FailureKeyT>*>(nullptr),
      std::forward<PredicateFn>(predicate), std::forward<KeyToJsonFn>(key_to_json),
      std::forward<IdFn>(id_of), options);
}

// Reuses a caller-executed baseline evaluation as `evaluations_used = 1` so
// `options.max_evaluations` is honored without replaying `input` a second time.
template <typename ItemT, typename FailureKeyT, typename PredicateFn, typename KeyToJsonFn,
          typename IdFn>
ReductionResult<ItemT, FailureKeyT> ReduceSequenceWithBaseline(
    const std::vector<ItemT>& input,
    const FailureKeyT& baseline_target,
    const PredicateResult<FailureKeyT>& preverified_baseline,
    PredicateFn&& predicate,
    KeyToJsonFn&& key_to_json,
    IdFn&& id_of,
    const ReduceOptions& options = {}) {
  return detail::ReduceSequenceImpl(input, baseline_target, &preverified_baseline,
                                    std::forward<PredicateFn>(predicate),
                                    std::forward<KeyToJsonFn>(key_to_json),
                                    std::forward<IdFn>(id_of), options);
}

template <typename ItemT, typename FailureKeyT, typename KeyToJsonFn, typename IdFn>
std::string SerializeVerificationJson(const ReductionResult<ItemT, FailureKeyT>& result,
                                      KeyToJsonFn&& key_to_json,
                                      IdFn&& id_of) {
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
    detail::AppendJsonIdString(
        out, static_cast<EventId>(std::invoke(id_of, result.reduced_items[idx])));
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
