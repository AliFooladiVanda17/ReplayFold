#include "test_harness.hpp"

#include "reduce.hpp"
#include "replayfold/types.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using replayfold::PredicateResult;
using replayfold::ReduceOptions;
using replayfold::ReduceSequence;
using replayfold::ReductionOutcome;
using replayfold::ReductionResult;
using replayfold::ReductionStrategy;
using replayfold::SerializeVerificationJson;
using replayfold::Verdict;

// Model-independent synthetic types (zero dependency on rover/bay/trace).
struct SyntheticItem {
  std::uint64_t id = 0;
  int tag = 0;

  bool operator==(const SyntheticItem&) const = default;
};

struct SyntheticKey {
  std::uint64_t code = 0;
  std::uint64_t trigger_id = 0;

  bool operator==(const SyntheticKey&) const = default;
};

std::uint64_t IdOf(const SyntheticItem& item) noexcept {
  return item.id;
}

std::string KeyToJson(const SyntheticKey& key) {
  return "{\"code\":\"" + std::to_string(key.code) + "\",\"trigger_id\":\"" +
         std::to_string(key.trigger_id) + "\"}";
}

bool ContainsId(const std::vector<SyntheticItem>& items, std::uint64_t id) {
  for (const SyntheticItem& item : items) {
    if (item.id == id) {
      return true;
    }
  }
  return false;
}

std::vector<std::uint64_t> ExtractIds(const std::vector<SyntheticItem>& items) {
  std::vector<std::uint64_t> ids;
  ids.reserve(items.size());
  for (const SyntheticItem& item : items) {
    ids.push_back(item.id);
  }
  return ids;
}

void TestEmptyAndSingletonCases() {
  const SyntheticKey target{1ULL, 10ULL};
  const auto clean_pred = [](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  // Empty trace.
  const auto empty_res =
      ReduceSequence(std::vector<SyntheticItem>{}, target, clean_pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(empty_res.outcome), static_cast<int>(ReductionOutcome::kEmptyTrace));
  CHECK_FALSE(empty_res.one_minimal_verified);
  CHECK_FALSE(empty_res.cold_replay_verified);
  CHECK_EQ(empty_res.reduced_count, 0U);
  CHECK_EQ(empty_res.evaluations_used, 0ULL);

  // Singleton: fails on [10], clean on [].
  const std::vector<SyntheticItem> single = {{10ULL, 1}};
  const auto single_pred =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    if (ContainsId(cand, 10ULL)) {
      return {Verdict::kTargetReproduced, target, 1ULL, "reproduced"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };
  const auto single_res = ReduceSequence(single, target, single_pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(single_res.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(single_res.one_minimal_verified);
  CHECK_FALSE(single_res.cold_replay_verified);
  CHECK_TRUE(ExtractIds(single_res.reduced_items) == (std::vector<std::uint64_t>{10ULL}));
  CHECK_EQ(single_res.single_deletion_checks.size(), 1U);
  if (single_res.single_deletion_checks.size() == 1U) {
    CHECK_EQ(single_res.single_deletion_checks[0].retained_event_id, 10ULL);
    CHECK_EQ(single_res.single_deletion_checks[0].removal_status, Verdict::kClean);
  }

  // Singleton where empty still fails -> reduces to [].
  const auto always_fail = [&](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
    return {Verdict::kTargetReproduced, target, 1ULL, "always"};
  };
  const auto empty_fail_res = ReduceSequence(single, target, always_fail, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(empty_fail_res.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(empty_fail_res.one_minimal_verified);
  CHECK_EQ(empty_fail_res.reduced_count, 0U);
  CHECK_TRUE(empty_fail_res.single_deletion_checks.empty());

  // Baseline not reproduced.
  const auto no_repro = ReduceSequence(single, target, clean_pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(no_repro.outcome),
           static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
  CHECK_FALSE(no_repro.one_minimal_verified);
  CHECK_EQ(no_repro.evaluations_used, 1ULL);
}

void TestCaseALike512To4DdminAndSingleDelete() {
  std::vector<SyntheticItem> input;
  input.reserve(512U);
  for (std::uint64_t i = 1; i <= 512ULL; ++i) {
    input.push_back({i, 0});
  }
  const SyntheticKey target{42ULL, 496ULL};
  // Model Case A semantics on {37, 168, 341, 496}:
  // missing 168 while 341 present -> invalid_history; all 4 present -> target_reproduced; else
  // clean.
  const auto pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const bool has37 = ContainsId(cand, 37ULL);
    const bool has168 = ContainsId(cand, 168ULL);
    const bool has341 = ContainsId(cand, 341ULL);
    const bool has496 = ContainsId(cand, 496ULL);
    if (has341 && !has168) {
      return {Verdict::kInvalidHistory, std::nullopt, 1ULL, "restart_without_checkpoint"};
    }
    if (has37 && has168 && has341 && has496) {
      return {Verdict::kTargetReproduced, target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  ReduceOptions dd_opts;
  dd_opts.strategy = ReductionStrategy::kDdmin;
  const auto dd_res = ReduceSequence(input, target, pred, KeyToJson, IdOf, dd_opts);

  ReduceOptions sd_opts;
  sd_opts.strategy = ReductionStrategy::kSingleDelete;
  const auto sd_res = ReduceSequence(input, target, pred, KeyToJson, IdOf, sd_opts);

  const std::vector<std::uint64_t> expected_ids = {37ULL, 168ULL, 341ULL, 496ULL};
  CHECK_EQ(static_cast<int>(dd_res.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(dd_res.one_minimal_verified);
  CHECK_FALSE(dd_res.cold_replay_verified);
  CHECK_TRUE(ExtractIds(dd_res.reduced_items) == expected_ids);
  CHECK_TRUE(dd_res.invalid_candidates > 0ULL);
  CHECK_EQ(dd_res.single_deletion_checks.size(), 4U);
  if (dd_res.single_deletion_checks.size() == 4U) {
    CHECK_EQ(dd_res.single_deletion_checks[0].removal_status, Verdict::kClean);
    CHECK_EQ(dd_res.single_deletion_checks[1].removal_status, Verdict::kInvalidHistory);
    CHECK_EQ(dd_res.single_deletion_checks[2].removal_status, Verdict::kClean);
    CHECK_EQ(dd_res.single_deletion_checks[3].removal_status, Verdict::kClean);
  }

  CHECK_EQ(static_cast<int>(sd_res.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(sd_res.one_minimal_verified);
  CHECK_TRUE(ExtractIds(sd_res.reduced_items) == expected_ids);
  CHECK_TRUE(dd_res.evaluations_used < sd_res.evaluations_used);
}

void TestOneMinimalNotGlobalShortest() {
  // Target reproduced on {1,2,3}, {1,2}, and {3} only.
  // Single delete tries dropping 1 -> {2,3} (no), 2 -> {1,3} (no), 3 -> {1,2} (YES).
  // {1,2} is genuinely 1-minimal (neither {1} nor {2} fails), though {3} is shorter.
  const std::vector<SyntheticItem> input = {{1ULL, 0}, {2ULL, 0}, {3ULL, 0}};
  const SyntheticKey target{9ULL, 9ULL};
  const auto pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const auto ids = ExtractIds(cand);
    if (ids == std::vector<std::uint64_t>{1ULL, 2ULL, 3ULL} ||
        ids == std::vector<std::uint64_t>{1ULL, 2ULL} || ids == std::vector<std::uint64_t>{3ULL}) {
      return {Verdict::kTargetReproduced, target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  ReduceOptions opts;
  opts.strategy = ReductionStrategy::kSingleDelete;
  const auto res = ReduceSequence(input, target, pred, KeyToJson, IdOf, opts);
  CHECK_EQ(static_cast<int>(res.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(res.one_minimal_verified);
  CHECK_TRUE(ExtractIds(res.reduced_items) == (std::vector<std::uint64_t>{1ULL, 2ULL}));
  CHECK_EQ(res.single_deletion_checks.size(), 2U);
}

void TestNonMonotonicAndFinalVerifyRestart() {
  const SyntheticKey target{5ULL, 5ULL};

  // Non-monotonic pure predicate for ddmin:
  // Input [1,2,3,4], accepts {1,2,3,4}, {1,2,3}, {1,3}, {3}.
  // ddmin evaluates and rejects {1,3,4} (dropping {2}), later accepts {1,3} (dropping {2,4}),
  // witnessing {2} ⊆ {2,4}.
  const std::vector<SyntheticItem> input4 = {{1ULL, 0}, {2ULL, 0}, {3ULL, 0}, {4ULL, 0}};
  const auto non_mono_dd =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const auto ids = ExtractIds(cand);
    if (ids == std::vector<std::uint64_t>{1ULL, 2ULL, 3ULL, 4ULL} ||
        ids == std::vector<std::uint64_t>{1ULL, 2ULL, 3ULL} ||
        ids == std::vector<std::uint64_t>{1ULL, 3ULL} || ids == std::vector<std::uint64_t>{3ULL}) {
      return {Verdict::kTargetReproduced, target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  ReduceOptions opts;
  opts.strategy = ReductionStrategy::kDdmin;
  const auto res_dd = ReduceSequence(input4, target, non_mono_dd, KeyToJson, IdOf, opts);
  CHECK_EQ(static_cast<int>(res_dd.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(res_dd.one_minimal_verified);
  CHECK_TRUE(res_dd.non_monotonic_observed);
  CHECK_TRUE(ExtractIds(res_dd.reduced_items) == (std::vector<std::uint64_t>{3ULL}));

  // Non-monotonic pure predicate for single_delete:
  // Input [1,2,3], rejects {2,3} (drop {1}), accepts {1,2} (drop {3}), then accepts {2} (drop
  // {1,3}).
  const std::vector<SyntheticItem> input3 = {{1ULL, 0}, {2ULL, 0}, {3ULL, 0}};
  const auto non_mono_sd =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const auto ids = ExtractIds(cand);
    if (ids == std::vector<std::uint64_t>{1ULL, 2ULL, 3ULL} ||
        ids == std::vector<std::uint64_t>{1ULL, 2ULL} || ids == std::vector<std::uint64_t>{2ULL}) {
      return {Verdict::kTargetReproduced, target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  ReduceOptions sd_opts;
  sd_opts.strategy = ReductionStrategy::kSingleDelete;
  const auto res_sd = ReduceSequence(input3, target, non_mono_sd, KeyToJson, IdOf, sd_opts);
  CHECK_EQ(static_cast<int>(res_sd.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(res_sd.one_minimal_verified);
  CHECK_TRUE(res_sd.non_monotonic_observed);
  CHECK_TRUE(ExtractIds(res_sd.reduced_items) == (std::vector<std::uint64_t>{2ULL}));

  // Force final_verify pass in ddmin to accept a deletion and restart from index 0.
  const std::vector<SyntheticItem> pair = {{10ULL, 0}, {20ULL, 0}};
  int drop20_seen = 0;
  const auto flip_pred =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const auto ids = ExtractIds(cand);
    if (ids == std::vector<std::uint64_t>{10ULL, 20ULL}) {
      return {Verdict::kTargetReproduced, target, 1ULL, "baseline"};
    }
    if (ids == std::vector<std::uint64_t>{10ULL}) {
      ++drop20_seen;
      // Reject during ddmin (call 1), accept during final_verify (call 2).
      if (drop20_seen == 2) {
        return {Verdict::kTargetReproduced, target, 1ULL, "flip_accept"};
      }
      return {Verdict::kClean, std::nullopt, 1ULL, "reject_first"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  const auto flip_res = ReduceSequence(pair, target, flip_pred, KeyToJson, IdOf, opts);
  CHECK_EQ(static_cast<int>(flip_res.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(flip_res.one_minimal_verified);
  CHECK_TRUE(flip_res.non_monotonic_observed);
  CHECK_TRUE(ExtractIds(flip_res.reduced_items) == (std::vector<std::uint64_t>{10ULL}));
  CHECK_EQ(flip_res.single_deletion_checks.size(), 1U);
  if (flip_res.single_deletion_checks.size() == 1U) {
    CHECK_EQ(flip_res.single_deletion_checks[0].retained_event_id, 10ULL);
  }
}

void TestRejectionAndAbortStatuses() {
  const std::vector<SyntheticItem> input = {{1ULL, 0}, {2ULL, 0}, {3ULL, 0}, {4ULL, 0}};
  const SyntheticKey target{1ULL, 4ULL};
  const SyntheticKey wrong{2ULL, 4ULL};

  // Wrong-key kTargetReproduced rejected as kDifferentFailure; missing-key rejected;
  // malformed/invalid/resource_exhaustion all rejected.
  const auto mixed_pred =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    if (cand.size() == 4U) {
      return {Verdict::kTargetReproduced, target, 1ULL, "baseline"};
    }
    const auto ids = ExtractIds(cand);
    if (!ContainsId(cand, 1ULL)) {
      return {Verdict::kTargetReproduced, wrong, 1ULL, "competing"};
    }
    if (!ContainsId(cand, 2ULL)) {
      return {Verdict::kTargetReproduced, std::nullopt, 1ULL, ""};
    }
    if (!ContainsId(cand, 3ULL)) {
      return {Verdict::kMalformedInput, std::nullopt, 1ULL, "bad_json"};
    }
    if (ids == std::vector<std::uint64_t>{1ULL, 2ULL, 3ULL}) {
      return {Verdict::kResourceExhaustion, std::nullopt, 1ULL, "queue_limit"};
    }
    return {Verdict::kInvalidHistory, std::nullopt, 1ULL, "invalid"};
  };

  ReduceOptions sd;
  sd.strategy = ReductionStrategy::kSingleDelete;
  const auto mixed = ReduceSequence(input, target, mixed_pred, KeyToJson, IdOf, sd);
  CHECK_EQ(static_cast<int>(mixed.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(mixed.one_minimal_verified);
  CHECK_EQ(mixed.reduced_count, 4U);
  CHECK_EQ(mixed.single_deletion_checks[0].removal_status, Verdict::kDifferentFailure);
  CHECK_EQ(mixed.single_deletion_checks[1].removal_status, Verdict::kTargetReproduced);
  CHECK_FALSE(mixed.single_deletion_checks[1].removal_reason.empty());
  CHECK_EQ(mixed.single_deletion_checks[2].removal_status, Verdict::kMalformedInput);
  CHECK_EQ(mixed.single_deletion_checks[3].removal_status, Verdict::kResourceExhaustion);
  CHECK_EQ(mixed.invalid_candidates,
           1ULL);  // kMalformedInput counted; kResourceExhaustion not counted

  // Baseline wrong key, missing key, invalid history, resource exhaustion ->
  // kBaselineNotReproduced.
  for (const Verdict v :
       {Verdict::kInvalidHistory, Verdict::kMalformedInput, Verdict::kResourceExhaustion}) {
    const auto r = ReduceSequence(
        input, target,
        [v](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
          return {v, std::nullopt, 1ULL, "bad_baseline"};
        },
        KeyToJson, IdOf);
    CHECK_EQ(static_cast<int>(r.outcome),
             static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
    CHECK_FALSE(r.one_minimal_verified);
  }
  const auto base_wrong = ReduceSequence(
      input, target,
      [&wrong](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
        return {Verdict::kTargetReproduced, wrong, 1ULL, "wrong"};
      },
      KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(base_wrong.outcome),
           static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
  const auto base_missing = ReduceSequence(
      input, target,
      [](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
        return {Verdict::kTargetReproduced, std::nullopt, 1ULL, "missing_key"};
      },
      KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(base_missing.outcome),
           static_cast<int>(ReductionOutcome::kBaselineNotReproduced));

  // kInternalError aborts immediately (baseline and mid-search).
  int calls = 0;
  const auto err_mid = ReduceSequence(
      input, target,
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
        ++calls;
        if (cand.size() == 4U) {
          return {Verdict::kTargetReproduced, target, 1ULL, "ok"};
        }
        return {Verdict::kInternalError, std::nullopt, 1ULL, "boom"};
      },
      KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(err_mid.outcome), static_cast<int>(ReductionOutcome::kInternalError));
  CHECK_FALSE(err_mid.one_minimal_verified);
  CHECK_EQ(calls, 2);

  // Predicate returning kCancelled and kBudgetExhausted abort immediately.
  const auto pred_cancel = ReduceSequence(
      input, target,
      [](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
        return {Verdict::kCancelled, std::nullopt, 1ULL, "stop"};
      },
      KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(pred_cancel.outcome), static_cast<int>(ReductionOutcome::kCancelled));

  const auto pred_budget = ReduceSequence(
      input, target,
      [](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
        return {Verdict::kBudgetExhausted, std::nullopt, 1ULL, "limit"};
      },
      KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(pred_budget.outcome),
           static_cast<int>(ReductionOutcome::kBudgetExhausted));
}

void TestBudgetCancellationStrategiesAndTruncation() {
  std::vector<SyntheticItem> input;
  for (std::uint64_t i = 1; i <= 20ULL; ++i) {
    input.push_back({i, 0});
  }
  const SyntheticKey target{1ULL, 20ULL};
  const auto pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    if (ContainsId(cand, 5ULL) && ContainsId(cand, 20ULL)) {
      return {Verdict::kTargetReproduced, target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  // budget = 0.
  ReduceOptions b0;
  b0.max_evaluations = 0ULL;
  const auto r0 = ReduceSequence(input, target, pred, KeyToJson, IdOf, b0);
  CHECK_EQ(static_cast<int>(r0.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
  CHECK_EQ(r0.evaluations_used, 0ULL);
  CHECK_FALSE(r0.one_minimal_verified);

  // Tight budget = 3.
  ReduceOptions b3;
  b3.max_evaluations = 3ULL;
  const auto r3 = ReduceSequence(input, target, pred, KeyToJson, IdOf, b3);
  CHECK_EQ(static_cast<int>(r3.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
  CHECK_EQ(r3.evaluations_used, 3ULL);
  CHECK_FALSE(r3.one_minimal_verified);
  CHECK_FALSE(r3.cold_replay_verified);

  // Immediate cancellation.
  ReduceOptions cancel_now;
  cancel_now.is_cancelled = []() { return true; };
  const auto rc0 = ReduceSequence(input, target, pred, KeyToJson, IdOf, cancel_now);
  CHECK_EQ(static_cast<int>(rc0.outcome), static_cast<int>(ReductionOutcome::kCancelled));
  CHECK_EQ(rc0.evaluations_used, 0ULL);
  CHECK_FALSE(rc0.one_minimal_verified);

  // Mid-search cancellation.
  int check_count = 0;
  ReduceOptions cancel_mid;
  cancel_mid.is_cancelled = [&check_count]() {
    ++check_count;
    return check_count > 3;
  };
  const auto rcm = ReduceSequence(input, target, pred, KeyToJson, IdOf, cancel_mid);
  CHECK_EQ(static_cast<int>(rcm.outcome), static_cast<int>(ReductionOutcome::kCancelled));
  CHECK_EQ(rcm.evaluations_used, 3ULL);
  CHECK_FALSE(rcm.one_minimal_verified);

  // max_trial_log_entries truncation.
  ReduceOptions trunc;
  trunc.max_trial_log_entries = 5U;
  const auto rt = ReduceSequence(input, target, pred, KeyToJson, IdOf, trunc);
  CHECK_EQ(static_cast<int>(rt.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(rt.one_minimal_verified);
  CHECK_TRUE(rt.trials_truncated);
  CHECK_EQ(rt.trials.size(), 5U);
  CHECK_TRUE(rt.evaluations_used > 5ULL);
}

void TestHierarchicalAndDependencyStrategies() {
  using replayfold::DependencyHint;
  using replayfold::ReduceSequenceWithBaselineAndDependencies;
  using replayfold::ReduceSequenceWithDependencies;

  // 1. Case A-like 512 -> 4 across kHierarchical and kDependency (no hints & truthful hints).
  std::vector<SyntheticItem> input512;
  input512.reserve(512U);
  for (std::uint64_t i = 1ULL; i <= 512ULL; ++i) {
    input512.push_back({i, 0});
  }
  const SyntheticKey target512{42ULL, 496ULL};
  const std::vector<std::uint64_t> expected512 = {37ULL, 168ULL, 341ULL, 496ULL};
  const auto pred512 =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const bool has37 = ContainsId(cand, 37ULL);
    const bool has168 = ContainsId(cand, 168ULL);
    const bool has341 = ContainsId(cand, 341ULL);
    const bool has496 = ContainsId(cand, 496ULL);
    if (has341 && !has168) {
      return {Verdict::kInvalidHistory, std::nullopt, 1ULL, "restart_without_checkpoint"};
    }
    if (has37 && has168 && has341 && has496) {
      return {Verdict::kTargetReproduced, target512, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  ReduceOptions sd_opts;
  sd_opts.strategy = ReductionStrategy::kSingleDelete;
  const auto sd_res = ReduceSequence(input512, target512, pred512, KeyToJson, IdOf, sd_opts);

  ReduceOptions hier_opts;
  hier_opts.strategy = ReductionStrategy::kHierarchical;
  const auto hier_res = ReduceSequence(input512, target512, pred512, KeyToJson, IdOf, hier_opts);
  CHECK_EQ(static_cast<int>(hier_res.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(hier_res.one_minimal_verified);
  CHECK_FALSE(hier_res.cold_replay_verified);
  CHECK_TRUE(ExtractIds(hier_res.reduced_items) == expected512);
  CHECK_EQ(hier_res.single_deletion_checks.size(), 4U);
  if (hier_res.single_deletion_checks.size() == 4U) {
    CHECK_EQ(hier_res.single_deletion_checks[0].removal_status, Verdict::kClean);
    CHECK_EQ(hier_res.single_deletion_checks[1].removal_status, Verdict::kInvalidHistory);
    CHECK_EQ(hier_res.single_deletion_checks[2].removal_status, Verdict::kClean);
    CHECK_EQ(hier_res.single_deletion_checks[3].removal_status, Verdict::kClean);
  }
  CHECK_TRUE(hier_res.evaluations_used < sd_res.evaluations_used);

  ReduceOptions dep_no_hint_opts;
  dep_no_hint_opts.strategy = ReductionStrategy::kDependency;
  const auto dep_no_hint =
      ReduceSequence(input512, target512, pred512, KeyToJson, IdOf, dep_no_hint_opts);
  CHECK_EQ(static_cast<int>(dep_no_hint.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(dep_no_hint.one_minimal_verified);
  CHECK_FALSE(dep_no_hint.cold_replay_verified);
  CHECK_TRUE(ExtractIds(dep_no_hint.reduced_items) == expected512);
  CHECK_EQ(dep_no_hint.single_deletion_checks.size(), 4U);
  if (dep_no_hint.single_deletion_checks.size() == 4U) {
    CHECK_EQ(dep_no_hint.single_deletion_checks[0].removal_status, Verdict::kClean);
    CHECK_EQ(dep_no_hint.single_deletion_checks[1].removal_status, Verdict::kInvalidHistory);
    CHECK_EQ(dep_no_hint.single_deletion_checks[2].removal_status, Verdict::kClean);
    CHECK_EQ(dep_no_hint.single_deletion_checks[3].removal_status, Verdict::kClean);
  }
  CHECK_TRUE(dep_no_hint.evaluations_used < sd_res.evaluations_used);

  // Truthful DependencyHint via ReduceOptions.
  DependencyHint truthful_hint;
  truthful_hint.removal_priority.assign(512U, 0U);
  truthful_hint.removal_priority[495U] = 10U;  // event 496 (trigger)
  truthful_hint.edges = {{495U, 340U}, {340U, 167U}, {167U, 36U}};
  ReduceOptions dep_hint_opts;
  dep_hint_opts.strategy = ReductionStrategy::kDependency;
  dep_hint_opts.dependency_hint = truthful_hint;
  const auto dep_hint =
      ReduceSequence(input512, target512, pred512, KeyToJson, IdOf, dep_hint_opts);
  CHECK_EQ(static_cast<int>(dep_hint.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(dep_hint.one_minimal_verified);
  CHECK_TRUE(ExtractIds(dep_hint.reduced_items) == expected512);
  // single_deletion_checks must stay in canonical source order despite priority ordering.
  CHECK_EQ(dep_hint.single_deletion_checks.size(), 4U);
  if (dep_hint.single_deletion_checks.size() == 4U) {
    CHECK_EQ(dep_hint.single_deletion_checks[0].retained_event_id, 37ULL);
    CHECK_EQ(dep_hint.single_deletion_checks[1].retained_event_id, 168ULL);
    CHECK_EQ(dep_hint.single_deletion_checks[2].retained_event_id, 341ULL);
    CHECK_EQ(dep_hint.single_deletion_checks[3].retained_event_id, 496ULL);
    CHECK_EQ(dep_hint.single_deletion_checks[1].removal_status, Verdict::kInvalidHistory);
  }
  CHECK_TRUE(dep_hint.evaluations_used < dep_no_hint.evaluations_used);

  // Truthful dependency_provider via ReduceSequenceWithDependencies and
  // WithBaselineAndDependencies.
  int provider_calls = 0;
  const auto truthful_provider = [&](const std::vector<SyntheticItem>&,
                                     const SyntheticKey&) -> DependencyHint {
    ++provider_calls;
    return truthful_hint;
  };
  const auto dep_prov = ReduceSequenceWithDependencies(input512, target512, pred512, KeyToJson,
                                                       IdOf, truthful_provider);
  CHECK_EQ(provider_calls, 1);
  CHECK_EQ(static_cast<int>(dep_prov.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(dep_prov.one_minimal_verified);
  CHECK_TRUE(ExtractIds(dep_prov.reduced_items) == expected512);
  CHECK_EQ(dep_prov.evaluations_used, dep_hint.evaluations_used);

  provider_calls = 0;
  const PredicateResult<SyntheticKey> valid_base{Verdict::kTargetReproduced, target512, 1ULL,
                                                 "hit"};
  int pred_calls = 0;
  const auto counted_pred512 =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    ++pred_calls;
    return pred512(cand);
  };
  const auto dep_base_prov = ReduceSequenceWithBaselineAndDependencies(
      input512, target512, valid_base, counted_pred512, KeyToJson, IdOf, truthful_provider);
  CHECK_EQ(provider_calls, 1);
  CHECK_EQ(static_cast<int>(dep_base_prov.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(ExtractIds(dep_base_prov.reduced_items) == expected512);
  CHECK_EQ(dep_base_prov.evaluations_used, dep_prov.evaluations_used);
  CHECK_EQ(static_cast<std::uint64_t>(pred_calls) + std::uint64_t{1},
           dep_base_prov.evaluations_used);

  // Verify JSON serialization reports hierarchical and dependency strategy names.
  const std::string hier_json = SerializeVerificationJson(hier_res, KeyToJson, IdOf);
  const std::string dep_json = SerializeVerificationJson(dep_prov, KeyToJson, IdOf);
  CHECK_TRUE(hier_json.find(R"("strategy":"hierarchical")") != std::string::npos);
  CHECK_TRUE(dep_json.find(R"("strategy":"dependency")") != std::string::npos);

  // 2. Adjacent setup/teardown pairs: [C1, S1, T1, S2, T2, C2].
  // Core = {1, 6}. Pair (2, 3) and pair (4, 5) are removable only together.
  const std::vector<SyntheticItem> adj = {{1ULL, 1}, {2ULL, 2}, {3ULL, 3},
                                          {4ULL, 2}, {5ULL, 3}, {6ULL, 1}};
  const SyntheticKey core_target{7ULL, 6ULL};
  const auto adj_pred =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const bool has_c1 = ContainsId(cand, 1ULL);
    const bool has_s1 = ContainsId(cand, 2ULL);
    const bool has_t1 = ContainsId(cand, 3ULL);
    const bool has_s2 = ContainsId(cand, 4ULL);
    const bool has_t2 = ContainsId(cand, 5ULL);
    const bool has_c2 = ContainsId(cand, 6ULL);
    if (has_s1 != has_t1 || has_s2 != has_t2) {
      return {Verdict::kInvalidHistory, std::nullopt, 1ULL, "unmatched_setup_teardown"};
    }
    if (has_c1 && has_c2) {
      return {Verdict::kTargetReproduced, core_target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  // Single-delete alone cannot remove either coupled pair.
  const auto adj_sd = ReduceSequence(adj, core_target, adj_pred, KeyToJson, IdOf, sd_opts);
  CHECK_EQ(adj_sd.reduced_count, 6U);

  const auto adj_hier = ReduceSequence(adj, core_target, adj_pred, KeyToJson, IdOf, hier_opts);
  CHECK_EQ(static_cast<int>(adj_hier.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(adj_hier.one_minimal_verified);
  CHECK_TRUE(ExtractIds(adj_hier.reduced_items) == (std::vector<std::uint64_t>{1ULL, 6ULL}));

  const auto adj_dep_plain =
      ReduceSequence(adj, core_target, adj_pred, KeyToJson, IdOf, dep_no_hint_opts);
  CHECK_EQ(static_cast<int>(adj_dep_plain.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(adj_dep_plain.one_minimal_verified);
  CHECK_TRUE(ExtractIds(adj_dep_plain.reduced_items) == (std::vector<std::uint64_t>{1ULL, 6ULL}));

  const auto adj_dep_hinted = ReduceSequenceWithDependencies(
      adj, core_target, adj_pred, KeyToJson, IdOf,
      [](const std::vector<SyntheticItem>&, const SyntheticKey&) -> DependencyHint {
        DependencyHint h;
        h.edges = {{2U, 1U}, {4U, 3U}};
        h.removal_priority = {10U, 1U, 1U, 1U, 1U, 10U};
        return h;
      });
  CHECK_EQ(static_cast<int>(adj_dep_hinted.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(adj_dep_hinted.one_minimal_verified);
  CHECK_TRUE(ExtractIds(adj_dep_hinted.reduced_items) == (std::vector<std::uint64_t>{1ULL, 6ULL}));

  // 3. Nested setup/teardown pairs: [C1, S1, S2, T2, T1, C2].
  // Core = {1, 6}. Inner pair (3, 4) and outer pair (2, 5) are removable only together.
  const std::vector<SyntheticItem> nested = {{1ULL, 1}, {2ULL, 2}, {3ULL, 4},
                                             {4ULL, 5}, {5ULL, 3}, {6ULL, 1}};
  const auto nested_pred =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const bool has_c1 = ContainsId(cand, 1ULL);
    const bool has_s1 = ContainsId(cand, 2ULL);
    const bool has_s2 = ContainsId(cand, 3ULL);
    const bool has_t2 = ContainsId(cand, 4ULL);
    const bool has_t1 = ContainsId(cand, 5ULL);
    const bool has_c2 = ContainsId(cand, 6ULL);
    if (has_s1 != has_t1 || has_s2 != has_t2) {
      return {Verdict::kInvalidHistory, std::nullopt, 1ULL, "unmatched_nested_pair"};
    }
    if (has_c1 && has_c2) {
      return {Verdict::kTargetReproduced, core_target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  const auto nest_hier =
      ReduceSequence(nested, core_target, nested_pred, KeyToJson, IdOf, hier_opts);
  CHECK_EQ(static_cast<int>(nest_hier.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(nest_hier.one_minimal_verified);
  CHECK_TRUE(ExtractIds(nest_hier.reduced_items) == (std::vector<std::uint64_t>{1ULL, 6ULL}));

  const auto nest_dep_plain =
      ReduceSequence(nested, core_target, nested_pred, KeyToJson, IdOf, dep_no_hint_opts);
  CHECK_EQ(static_cast<int>(nest_dep_plain.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(nest_dep_plain.one_minimal_verified);
  CHECK_TRUE(ExtractIds(nest_dep_plain.reduced_items) == (std::vector<std::uint64_t>{1ULL, 6ULL}));

  const auto nest_dep_hinted = ReduceSequenceWithDependencies(
      nested, core_target, nested_pred, KeyToJson, IdOf,
      [](const std::vector<SyntheticItem>&, const SyntheticKey&) -> DependencyHint {
        DependencyHint h;
        h.edges = {{4U, 1U}, {3U, 2U}};
        h.removal_priority = {10U, 1U, 1U, 1U, 1U, 10U};
        return h;
      });
  CHECK_EQ(static_cast<int>(nest_dep_hinted.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(nest_dep_hinted.one_minimal_verified);
  CHECK_TRUE(ExtractIds(nest_dep_hinted.reduced_items) == (std::vector<std::uint64_t>{1ULL, 6ULL}));
}

void TestAdversarialDependencyProvider() {
  using replayfold::DependencyHint;
  using replayfold::ReduceSequenceWithDependencies;

  // Independently confirm 1-minimality on the exact returned sequence.
  const auto assert_independently_one_minimal =
      [](const ReductionResult<SyntheticItem, SyntheticKey>& res, const SyntheticKey& target,
         const auto& pred) {
        const auto full = pred(res.reduced_items);
        CHECK_EQ(full.status, Verdict::kTargetReproduced);
        CHECK_TRUE(full.failure_key.has_value() && *full.failure_key == target);
        CHECK_EQ(res.single_deletion_checks.size(), res.reduced_items.size());
        for (std::size_t drop = 0U; drop < res.reduced_items.size(); ++drop) {
          std::vector<SyntheticItem> cand;
          cand.reserve(res.reduced_items.size() - 1U);
          for (std::size_t i = 0U; i < res.reduced_items.size(); ++i) {
            if (i != drop) {
              cand.push_back(res.reduced_items[i]);
            }
          }
          const auto check = pred(cand);
          const bool accepted = (check.status == Verdict::kTargetReproduced &&
                                 check.failure_key.has_value() && *check.failure_key == target);
          CHECK_FALSE(accepted);
          if (drop < res.single_deletion_checks.size()) {
            CHECK_EQ(res.single_deletion_checks[drop].retained_event_id,
                     res.reduced_items[drop].id);
          }
        }
      };

  // Large trace (N = 128 > fallback threshold 16) with lying dependency provider:
  // OOB indices, self-loops, duplicates, full cycle, and completely inverted priorities.
  std::vector<SyntheticItem> input128;
  input128.reserve(128U);
  for (std::uint64_t i = 1ULL; i <= 128ULL; ++i) {
    input128.push_back({i, 0});
  }
  const SyntheticKey target128{99ULL, 120ULL};
  const std::vector<std::uint64_t> expected128 = {9ULL, 42ULL, 88ULL, 120ULL};
  const auto pred128 =
      [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const bool has9 = ContainsId(cand, 9ULL);
    const bool has42 = ContainsId(cand, 42ULL);
    const bool has88 = ContainsId(cand, 88ULL);
    const bool has120 = ContainsId(cand, 120ULL);
    if (has88 && !has42) {
      return {Verdict::kInvalidHistory, std::nullopt, 1ULL, "missing_setup"};
    }
    if (has9 && has42 && has88 && has120) {
      return {Verdict::kTargetReproduced, target128, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  const auto lying_provider = [](const std::vector<SyntheticItem>& items,
                                 const SyntheticKey&) -> DependencyHint {
    const std::size_t n = items.size();
    DependencyHint h;
    // OOB edges.
    h.edges.push_back({n, 0U});
    h.edges.push_back({0U, n + 50U});
    h.edges.push_back({std::numeric_limits<std::size_t>::max(), 1U});
    // Self-loops.
    for (std::size_t i = 0U; i < n; ++i) {
      h.edges.push_back({i, i});
    }
    // Full cycle + duplicates.
    for (std::size_t i = 0U; i < n; ++i) {
      const std::size_t next = (i + 1U) % n;
      h.edges.push_back({i, next});
      h.edges.push_back({i, next});
    }
    // Reversed priorities: mark all noise as highest priority, true core events as 0.
    h.removal_priority.assign(n, 1000U);
    for (const std::size_t core_idx : {8U, 41U, 87U, 119U}) {
      if (core_idx < n) {
        h.removal_priority[core_idx] = 0U;
      }
    }
    return h;
  };

  const auto res128 =
      ReduceSequenceWithDependencies(input128, target128, pred128, KeyToJson, IdOf, lying_provider);
  CHECK_EQ(static_cast<int>(res128.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(res128.one_minimal_verified);
  CHECK_TRUE(ExtractIds(res128.reduced_items) == expected128);
  assert_independently_one_minimal(res128, target128, pred128);

  // Small trace (N = 12 <= fallback threshold 16) with lying provider (short priority vector,
  // OOB edges, self-loops, duplicates, full cycle, reversed priorities).
  std::vector<SyntheticItem> input12;
  for (std::uint64_t i = 1ULL; i <= 12ULL; ++i) {
    input12.push_back({i, 0});
  }
  const SyntheticKey target12{55ULL, 11ULL};
  const auto pred12 = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    if (ContainsId(cand, 3ULL) && ContainsId(cand, 7ULL) && ContainsId(cand, 11ULL)) {
      return {Verdict::kTargetReproduced, target12, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };
  const auto res12 = ReduceSequenceWithDependencies(
      input12, target12, pred12, KeyToJson, IdOf,
      [](const std::vector<SyntheticItem>& items, const SyntheticKey&) -> DependencyHint {
        DependencyHint h;
        const std::size_t n = items.size();
        h.edges = {{99U, 0U}, {1U, 99U}, {2U, 2U}, {2U, 2U}};
        for (std::size_t i = 0U; i < n; ++i) {
          h.edges.push_back({i, (i + 1U) % n});
          h.edges.push_back({i, (i + 1U) % n});
        }
        // Deliberately shorter priority vector (trailing entries default to 0).
        h.removal_priority = {900U, 900U, 0U, 900U, 900U, 900U, 0U};
        return h;
      });
  CHECK_EQ(static_cast<int>(res12.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(res12.one_minimal_verified);
  CHECK_TRUE(ExtractIds(res12.reduced_items) == (std::vector<std::uint64_t>{3ULL, 7ULL, 11ULL}));
  assert_independently_one_minimal(res12, target12, pred12);
}

void TestHierarchicalAndDependencyBudgetCancelAndErrors() {
  using replayfold::DependencyHint;
  using replayfold::ReduceSequenceWithBaselineAndDependencies;
  using replayfold::ReduceSequenceWithDependencies;

  std::vector<SyntheticItem> input;
  for (std::uint64_t i = 1ULL; i <= 24ULL; ++i) {
    input.push_back({i, 0});
  }
  const SyntheticKey target{1ULL, 24ULL};
  const auto pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    if (ContainsId(cand, 6ULL) && ContainsId(cand, 24ULL)) {
      return {Verdict::kTargetReproduced, target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };
  const auto hint_fn = [](const std::vector<SyntheticItem>&,
                          const SyntheticKey&) -> DependencyHint {
    DependencyHint h;
    h.removal_priority.assign(24U, 0U);
    h.removal_priority[23U] = 10U;
    h.edges = {{23U, 5U}};
    return h;
  };
  const PredicateResult<SyntheticKey> valid_base{Verdict::kTargetReproduced, target, 1ULL, "hit"};

  for (const ReductionStrategy strat :
       {ReductionStrategy::kHierarchical, ReductionStrategy::kDependency}) {
    // budget = 0.
    ReduceOptions b0;
    b0.strategy = strat;
    b0.max_evaluations = 0ULL;
    const auto r0 =
        (strat == ReductionStrategy::kDependency)
            ? ReduceSequenceWithDependencies(input, target, pred, KeyToJson, IdOf, hint_fn, b0)
            : ReduceSequence(input, target, pred, KeyToJson, IdOf, b0);
    CHECK_EQ(static_cast<int>(r0.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
    CHECK_EQ(r0.evaluations_used, 0ULL);
    CHECK_FALSE(r0.one_minimal_verified);

    // budget = 1 (with preverified baseline).
    int pred_calls = 0;
    const auto counted_pred =
        [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
      ++pred_calls;
      return pred(cand);
    };
    ReduceOptions b1;
    b1.strategy = strat;
    b1.max_evaluations = 1ULL;
    const auto r1 = (strat == ReductionStrategy::kDependency)
                        ? ReduceSequenceWithBaselineAndDependencies(
                              input, target, valid_base, counted_pred, KeyToJson, IdOf, hint_fn, b1)
                        : replayfold::ReduceSequenceWithBaseline(input, target, valid_base,
                                                                 counted_pred, KeyToJson, IdOf, b1);
    CHECK_EQ(static_cast<int>(r1.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
    CHECK_EQ(r1.evaluations_used, 1ULL);
    CHECK_EQ(pred_calls, 0);
    CHECK_FALSE(r1.one_minimal_verified);

    // tight budget = 2 (also tests no-hint kDependency when strat == kDependency).
    ReduceOptions b2;
    b2.strategy = strat;
    b2.max_evaluations = 2ULL;
    const auto r2 = ReduceSequence(input, target, pred, KeyToJson, IdOf, b2);
    CHECK_EQ(static_cast<int>(r2.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
    CHECK_EQ(r2.evaluations_used, 2ULL);
    CHECK_FALSE(r2.one_minimal_verified);
    CHECK_FALSE(r2.cold_replay_verified);

    if (strat == ReductionStrategy::kDependency) {
      const auto r2_hinted =
          ReduceSequenceWithDependencies(input, target, pred, KeyToJson, IdOf, hint_fn, b2);
      CHECK_EQ(static_cast<int>(r2_hinted.outcome),
               static_cast<int>(ReductionOutcome::kBudgetExhausted));
      CHECK_EQ(r2_hinted.evaluations_used, 2ULL);
      CHECK_FALSE(r2_hinted.one_minimal_verified);
    }

    // Immediate cancellation.
    ReduceOptions c0;
    c0.strategy = strat;
    c0.is_cancelled = []() { return true; };
    const auto rc0 = ReduceSequence(input, target, pred, KeyToJson, IdOf, c0);
    CHECK_EQ(static_cast<int>(rc0.outcome), static_cast<int>(ReductionOutcome::kCancelled));
    CHECK_EQ(rc0.evaluations_used, 0ULL);
    CHECK_FALSE(rc0.one_minimal_verified);

    // Mid-search cancellation.
    int checks = 0;
    ReduceOptions cm;
    cm.strategy = strat;
    cm.is_cancelled = [&checks]() {
      ++checks;
      return checks > 2;
    };
    const auto rcm =
        (strat == ReductionStrategy::kDependency)
            ? ReduceSequenceWithDependencies(input, target, pred, KeyToJson, IdOf, hint_fn, cm)
            : ReduceSequence(input, target, pred, KeyToJson, IdOf, cm);
    CHECK_EQ(static_cast<int>(rcm.outcome), static_cast<int>(ReductionOutcome::kCancelled));
    CHECK_TRUE(rcm.evaluations_used <= 2ULL);
    CHECK_FALSE(rcm.one_minimal_verified);

    // kInternalError at baseline and mid-search.
    ReduceOptions err_opts;
    err_opts.strategy = strat;
    const auto r_err_base = ReduceSequence(
        input, target,
        [](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
          return {Verdict::kInternalError, std::nullopt, 1ULL, "boom_base"};
        },
        KeyToJson, IdOf, err_opts);
    CHECK_EQ(static_cast<int>(r_err_base.outcome),
             static_cast<int>(ReductionOutcome::kInternalError));
    CHECK_EQ(r_err_base.evaluations_used, 1ULL);
    CHECK_FALSE(r_err_base.one_minimal_verified);

    int err_calls = 0;
    const auto mid_err_pred =
        [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
      ++err_calls;
      if (cand.size() == input.size()) {
        return {Verdict::kTargetReproduced, target, 1ULL, "baseline_ok"};
      }
      return {Verdict::kInternalError, std::nullopt, 1ULL, "boom_mid"};
    };
    const auto r_err_mid =
        (strat == ReductionStrategy::kDependency)
            ? ReduceSequenceWithDependencies(input, target, mid_err_pred, KeyToJson, IdOf, hint_fn,
                                             err_opts)
            : ReduceSequence(input, target, mid_err_pred, KeyToJson, IdOf, err_opts);
    CHECK_EQ(static_cast<int>(r_err_mid.outcome),
             static_cast<int>(ReductionOutcome::kInternalError));
    CHECK_EQ(err_calls, 2);
    CHECK_FALSE(r_err_mid.one_minimal_verified);
  }

  // Invalid ReductionStrategy enum value still returns kInternalError cleanly.
  ReduceOptions bogus;
  bogus.strategy = static_cast<ReductionStrategy>(99);
  const auto r_bogus = ReduceSequence(input, target, pred, KeyToJson, IdOf, bogus);
  CHECK_EQ(static_cast<int>(r_bogus.outcome), static_cast<int>(ReductionOutcome::kInternalError));
  CHECK_EQ(r_bogus.evaluations_used, 0ULL);
  CHECK_FALSE(r_bogus.one_minimal_verified);
  CHECK_EQ(r_bogus.reduced_count, input.size());
}

void TestSerializeVerificationJsonLargeIds() {
  constexpr std::uint64_t kAbove53 = 9007199254740993ULL;
  constexpr std::uint64_t kU64Max = std::numeric_limits<std::uint64_t>::max();
  const std::vector<SyntheticItem> input = {{kAbove53, 0}, {kAbove53 + 1ULL, 0}, {kU64Max, 0}};
  const SyntheticKey target{kAbove53, kU64Max};
  const auto pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    if (ContainsId(cand, kAbove53) && ContainsId(cand, kU64Max)) {
      return {Verdict::kTargetReproduced, target, 1ULL, "big_hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  ReduceOptions opts;
  opts.strategy = ReductionStrategy::kSingleDelete;
  const auto res = ReduceSequence(input, target, pred, KeyToJson, IdOf, opts);
  CHECK_EQ(static_cast<int>(res.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(res.one_minimal_verified);

  const std::string json = SerializeVerificationJson(res, KeyToJson, IdOf);
  CHECK_TRUE(json.find(R"("schema":"replayfold.verification")") != std::string::npos);
  CHECK_TRUE(json.find(R"("schema_version":1)") != std::string::npos);
  CHECK_TRUE(json.find(R"("retained_event_ids":["9007199254740993","18446744073709551615"])") !=
             std::string::npos);
  CHECK_TRUE(json.find(R"("retained_event_id":"9007199254740993")") != std::string::npos);
  CHECK_TRUE(json.find(R"("retained_event_id":"18446744073709551615")") != std::string::npos);
  CHECK_TRUE(json.find(R"("removed_event_ids":["9007199254740994"])") != std::string::npos);
  CHECK_TRUE(json.find(R"("cold_replay_verified":false)") != std::string::npos);
  CHECK_TRUE(json.find(R"("one_minimal_verified":true)") != std::string::npos);
}

void TestReduceSequenceWithBaseline() {
  using replayfold::ReduceSequenceWithBaseline;

  std::vector<SyntheticItem> input;
  for (std::uint64_t i = 1; i <= 16ULL; ++i) {
    input.push_back({i, 0});
  }
  const SyntheticKey target{42ULL, 16ULL};
  const SyntheticKey wrong{99ULL, 16ULL};
  const PredicateResult<SyntheticKey> valid_base{Verdict::kTargetReproduced, target, 1ULL, "hit"};
  const PredicateResult<SyntheticKey> clean_base{Verdict::kClean, std::nullopt, 1ULL, "clean"};
  const PredicateResult<SyntheticKey> wrong_base{Verdict::kTargetReproduced, wrong, 1ULL, "other"};

  int pred_calls = 0;
  const auto pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    ++pred_calls;
    if (ContainsId(cand, 4ULL) && ContainsId(cand, 12ULL) && ContainsId(cand, 16ULL)) {
      return {Verdict::kTargetReproduced, target, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  // budget = 0: 0 predicate calls, kBudgetExhausted, evaluations_used == 0.
  pred_calls = 0;
  ReduceOptions b0;
  b0.max_evaluations = 0ULL;
  const auto r0 = ReduceSequenceWithBaseline(input, target, valid_base, pred, KeyToJson, IdOf, b0);
  CHECK_EQ(static_cast<int>(r0.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
  CHECK_EQ(r0.evaluations_used, 0ULL);
  CHECK_EQ(pred_calls, 0);
  CHECK_FALSE(r0.one_minimal_verified);

  // budget = 1: records preverified baseline (1 eval), 0 predicate calls, kBudgetExhausted.
  pred_calls = 0;
  ReduceOptions b1;
  b1.max_evaluations = 1ULL;
  const auto r1 = ReduceSequenceWithBaseline(input, target, valid_base, pred, KeyToJson, IdOf, b1);
  CHECK_EQ(static_cast<int>(r1.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
  CHECK_EQ(r1.evaluations_used, 1ULL);
  CHECK_EQ(pred_calls, 0);
  CHECK_FALSE(r1.one_minimal_verified);
  CHECK_EQ(r1.trials.size(), 1U);
  if (r1.trials.size() == 1U) {
    CHECK_EQ(r1.trials[0].phase, std::string("baseline"));
    CHECK_TRUE(r1.trials[0].accepted);
  }

  // Preverified clean baseline -> kBaselineNotReproduced, 0 predicate calls.
  pred_calls = 0;
  const auto r_clean = ReduceSequenceWithBaseline(input, target, clean_base, pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(r_clean.outcome),
           static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
  CHECK_EQ(r_clean.evaluations_used, 1ULL);
  CHECK_EQ(pred_calls, 0);
  CHECK_FALSE(r_clean.one_minimal_verified);

  // Preverified wrong-key baseline -> kBaselineNotReproduced, 0 predicate calls, recorded as
  // kDifferentFailure.
  pred_calls = 0;
  const auto r_wrong = ReduceSequenceWithBaseline(input, target, wrong_base, pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(r_wrong.outcome),
           static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
  CHECK_EQ(r_wrong.evaluations_used, 1ULL);
  CHECK_EQ(pred_calls, 0);
  CHECK_FALSE(r_wrong.one_minimal_verified);
  CHECK_EQ(r_wrong.trials.size(), 1U);
  if (r_wrong.trials.size() == 1U) {
    CHECK_EQ(r_wrong.trials[0].status, Verdict::kDifferentFailure);
    CHECK_FALSE(r_wrong.trials[0].accepted);
  }

  // Tight budget = 4: exactly 3 predicate calls + exact parity with ReduceSequence(budget = 4).
  ReduceOptions b4;
  b4.max_evaluations = 4ULL;
  pred_calls = 0;
  const auto r4_pre =
      ReduceSequenceWithBaseline(input, target, valid_base, pred, KeyToJson, IdOf, b4);
  const int calls_pre_4 = pred_calls;
  pred_calls = 0;
  const auto r4_std = ReduceSequence(input, target, pred, KeyToJson, IdOf, b4);
  const int calls_std_4 = pred_calls;

  CHECK_EQ(calls_pre_4, 3);
  CHECK_EQ(calls_std_4, 4);
  CHECK_EQ(static_cast<int>(r4_pre.outcome), static_cast<int>(r4_std.outcome));
  CHECK_EQ(static_cast<int>(r4_pre.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
  CHECK_EQ(r4_pre.evaluations_used, 4ULL);
  CHECK_EQ(r4_std.evaluations_used, 4ULL);
  CHECK_EQ(r4_pre.one_minimal_verified, r4_std.one_minimal_verified);
  CHECK_TRUE(ExtractIds(r4_pre.reduced_items) == ExtractIds(r4_std.reduced_items));
  CHECK_EQ(r4_pre.trials.size(), r4_std.trials.size());
  for (std::size_t i = 0; i < r4_pre.trials.size() && i < r4_std.trials.size(); ++i) {
    CHECK_EQ(r4_pre.trials[i].phase, r4_std.trials[i].phase);
    CHECK_EQ(r4_pre.trials[i].status, r4_std.trials[i].status);
    CHECK_EQ(r4_pre.trials[i].accepted, r4_std.trials[i].accepted);
    CHECK_TRUE(r4_pre.trials[i].removed_event_ids == r4_std.trials[i].removed_event_ids);
  }

  // Full unbounded run parity (saves 1 predicate call).
  pred_calls = 0;
  const auto full_pre =
      ReduceSequenceWithBaseline(input, target, valid_base, pred, KeyToJson, IdOf);
  const int calls_pre_full = pred_calls;
  pred_calls = 0;
  const auto full_std = ReduceSequence(input, target, pred, KeyToJson, IdOf);
  const int calls_std_full = pred_calls;
  CHECK_EQ(static_cast<int>(full_pre.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(ExtractIds(full_pre.reduced_items) == ExtractIds(full_std.reduced_items));
  CHECK_EQ(full_pre.evaluations_used, full_std.evaluations_used);
  CHECK_EQ(calls_pre_full + 1, calls_std_full);
}

void TestProbddAndWprobddStrategies() {
  using replayfold::ParseReductionStrategy;
  using replayfold::ToString;

  CHECK_EQ(ToString(ReductionStrategy::kProbdd), std::string_view("probdd"));
  CHECK_EQ(ToString(ReductionStrategy::kWprobdd), std::string_view("wprobdd"));
  CHECK_TRUE(ParseReductionStrategy("probdd") == ReductionStrategy::kProbdd);
  CHECK_TRUE(ParseReductionStrategy("wprobdd") == ReductionStrategy::kWprobdd);

  // Case A-like 512 -> 4 exact reduction under both probdd and wprobdd.
  std::vector<SyntheticItem> a512;
  a512.reserve(512U);
  for (std::uint64_t id = 1ULL; id <= 512ULL; ++id) {
    a512.push_back(SyntheticItem{id, 0});
  }
  const SyntheticKey target_a{42ULL, 496ULL};
  const auto pred_a = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    bool has37 = false;
    bool has168 = false;
    bool has341 = false;
    bool has496 = false;
    for (const auto& item : cand) {
      if (item.id == 37ULL) {
        has37 = true;
      } else if (item.id == 168ULL) {
        has168 = true;
      } else if (item.id == 341ULL) {
        has341 = true;
      } else if (item.id == 496ULL) {
        has496 = true;
      }
    }
    if (has341 && !has168) {
      return {Verdict::kInvalidHistory, std::nullopt, 1ULL, "missing save"};
    }
    if (has37 && has168 && has341 && has496) {
      return {Verdict::kTargetReproduced, target_a, 1ULL, "hit"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };

  ReduceOptions p_opts;
  p_opts.strategy = ReductionStrategy::kProbdd;
  const auto res_p = ReduceSequence(a512, target_a, pred_a, KeyToJson, IdOf, p_opts);
  CHECK_EQ(static_cast<int>(res_p.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(res_p.one_minimal_verified);
  CHECK_TRUE(ExtractIds(res_p.reduced_items) ==
             (std::vector<std::uint64_t>{37ULL, 168ULL, 341ULL, 496ULL}));
  const std::string p_json = SerializeVerificationJson(res_p, KeyToJson, IdOf);
  CHECK_TRUE(p_json.find("\"strategy\":\"probdd\"") != std::string::npos);

  ReduceOptions wp_empty_opts;
  wp_empty_opts.strategy = ReductionStrategy::kWprobdd;
  const auto res_wp_empty = ReduceSequence(a512, target_a, pred_a, KeyToJson, IdOf, wp_empty_opts);
  CHECK_EQ(static_cast<int>(res_wp_empty.outcome),
           static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(res_wp_empty.one_minimal_verified);
  CHECK_EQ(res_wp_empty.evaluations_used, res_p.evaluations_used);
  CHECK_TRUE(ExtractIds(res_wp_empty.reduced_items) ==
             (std::vector<std::uint64_t>{37ULL, 168ULL, 341ULL, 496ULL}));

  // Heavy interleaved irrelevant bursts (weight 500) vs light core (weight 1):
  // wprobdd must reach the exact same core with fewer evaluations and lower budget weight.
  std::vector<SyntheticItem> weighted;
  std::vector<double> weights;
  const std::vector<std::uint64_t> core = {10ULL, 30ULL, 50ULL, 70ULL, 90ULL, 110ULL, 126ULL};
  auto is_core = [&](std::uint64_t id) {
    for (std::uint64_t c : core) {
      if (id == c) {
        return true;
      }
    }
    return false;
  };
  for (std::uint64_t id = 1ULL; id <= 126ULL; ++id) {
    weighted.push_back(SyntheticItem{id, is_core(id) ? 1 : 0});
    weights.push_back(is_core(id) ? 1.0 : 500.0);
  }
  const SyntheticKey target_w{1ULL, 126ULL};
  const auto pred_w = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    std::size_t hits = 0U;
    for (const auto& ev : cand) {
      if (is_core(ev.id)) {
        ++hits;
      }
    }
    if (hits == core.size()) {
      return {Verdict::kTargetReproduced, target_w, 1ULL, ""};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, ""};
  };

  ReduceOptions unw_opts;
  unw_opts.strategy = ReductionStrategy::kProbdd;
  const auto unw = ReduceSequence(weighted, target_w, pred_w, KeyToJson, IdOf, unw_opts);
  ReduceOptions w_opts;
  w_opts.strategy = ReductionStrategy::kWprobdd;
  w_opts.element_weights = weights;
  const auto wres = ReduceSequence(weighted, target_w, pred_w, KeyToJson, IdOf, w_opts);
  CHECK_TRUE(unw.one_minimal_verified);
  CHECK_TRUE(wres.one_minimal_verified);
  CHECK_TRUE(ExtractIds(wres.reduced_items) == core);
  CHECK_TRUE(wres.evaluations_used < unw.evaluations_used);

  // Sanitization: non-finite / negative weights and out-of-range initial probability never crash.
  ReduceOptions dirty_opts;
  dirty_opts.strategy = ReductionStrategy::kWprobdd;
  dirty_opts.probdd_initial_prob = -5.0;
  dirty_opts.element_weights = {-1.0, 0.0, std::numeric_limits<double>::infinity(),
                                -std::numeric_limits<double>::infinity(),
                                std::numeric_limits<double>::quiet_NaN()};
  const auto dirty = ReduceSequence(weighted, target_w, pred_w, KeyToJson, IdOf, dirty_opts);
  CHECK_TRUE(dirty.one_minimal_verified);
  CHECK_TRUE(ExtractIds(dirty.reduced_items) == core);

  // Tight budget stops honestly with one_minimal_verified == false.
  ReduceOptions tight;
  tight.strategy = ReductionStrategy::kProbdd;
  tight.max_evaluations = 1ULL;
  const auto t_res = ReduceSequence(weighted, target_w, pred_w, KeyToJson, IdOf, tight);
  CHECK_EQ(static_cast<int>(t_res.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
  CHECK_FALSE(t_res.one_minimal_verified);
  CHECK_EQ(t_res.evaluations_used, 1ULL);
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("empty_and_singleton_cases", TestEmptyAndSingletonCases);
  RunTest("case_a_like_512_to_4_ddmin_and_single_delete", TestCaseALike512To4DdminAndSingleDelete);
  RunTest("one_minimal_not_global_shortest", TestOneMinimalNotGlobalShortest);
  RunTest("non_monotonic_and_final_verify_restart", TestNonMonotonicAndFinalVerifyRestart);
  RunTest("rejection_and_abort_statuses", TestRejectionAndAbortStatuses);
  RunTest("budget_cancellation_strategies_and_truncation",
          TestBudgetCancellationStrategiesAndTruncation);
  RunTest("hierarchical_and_dependency_strategies", TestHierarchicalAndDependencyStrategies);
  RunTest("adversarial_dependency_provider", TestAdversarialDependencyProvider);
  RunTest("hierarchical_and_dependency_budget_cancel_and_errors",
          TestHierarchicalAndDependencyBudgetCancelAndErrors);
  RunTest("serialize_verification_json_large_ids", TestSerializeVerificationJsonLargeIds);
  RunTest("reduce_sequence_with_baseline", TestReduceSequenceWithBaseline);
  RunTest("probdd_and_wprobdd_strategies", TestProbddAndWprobddStrategies);
  return replayfold::test::SummarizeAndExitCode("test_reduce");
}
