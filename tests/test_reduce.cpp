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
  const auto empty_res = ReduceSequence(std::vector<SyntheticItem>{}, target, clean_pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(empty_res.outcome), static_cast<int>(ReductionOutcome::kEmptyTrace));
  CHECK_FALSE(empty_res.one_minimal_verified);
  CHECK_FALSE(empty_res.cold_replay_verified);
  CHECK_EQ(empty_res.reduced_count, 0U);
  CHECK_EQ(empty_res.evaluations_used, 0ULL);

  // Singleton: fails on [10], clean on [].
  const std::vector<SyntheticItem> single = {{10ULL, 1}};
  const auto single_pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    if (ContainsId(cand, 10ULL)) {
      return {Verdict::kTargetReproduced, target, 1ULL, "reproduced"};
    }
    return {Verdict::kClean, std::nullopt, 1ULL, "clean"};
  };
  const auto single_res = ReduceSequence(single, target, single_pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(single_res.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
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
  CHECK_EQ(static_cast<int>(empty_fail_res.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(empty_fail_res.one_minimal_verified);
  CHECK_EQ(empty_fail_res.reduced_count, 0U);
  CHECK_TRUE(empty_fail_res.single_deletion_checks.empty());

  // Baseline not reproduced.
  const auto no_repro = ReduceSequence(single, target, clean_pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(no_repro.outcome), static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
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
  // missing 168 while 341 present -> invalid_history; all 4 present -> target_reproduced; else clean.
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
        ids == std::vector<std::uint64_t>{1ULL, 2ULL} ||
        ids == std::vector<std::uint64_t>{3ULL}) {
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
  const auto non_mono_dd = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const auto ids = ExtractIds(cand);
    if (ids == std::vector<std::uint64_t>{1ULL, 2ULL, 3ULL, 4ULL} ||
        ids == std::vector<std::uint64_t>{1ULL, 2ULL, 3ULL} ||
        ids == std::vector<std::uint64_t>{1ULL, 3ULL} ||
        ids == std::vector<std::uint64_t>{3ULL}) {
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
  // Input [1,2,3], rejects {2,3} (drop {1}), accepts {1,2} (drop {3}), then accepts {2} (drop {1,3}).
  const std::vector<SyntheticItem> input3 = {{1ULL, 0}, {2ULL, 0}, {3ULL, 0}};
  const auto non_mono_sd = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
    const auto ids = ExtractIds(cand);
    if (ids == std::vector<std::uint64_t>{1ULL, 2ULL, 3ULL} ||
        ids == std::vector<std::uint64_t>{1ULL, 2ULL} ||
        ids == std::vector<std::uint64_t>{2ULL}) {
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
  const auto flip_pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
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
  CHECK_EQ(static_cast<int>(flip_res.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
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
  const auto mixed_pred = [&](const std::vector<SyntheticItem>& cand) -> PredicateResult<SyntheticKey> {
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
  CHECK_EQ(mixed.invalid_candidates, 1ULL);  // kMalformedInput counted; kResourceExhaustion not counted

  // Baseline wrong key, missing key, invalid history, resource exhaustion -> kBaselineNotReproduced.
  for (const Verdict v : {Verdict::kInvalidHistory, Verdict::kMalformedInput, Verdict::kResourceExhaustion}) {
    const auto r = ReduceSequence(
        input, target,
        [v](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
          return {v, std::nullopt, 1ULL, "bad_baseline"};
        },
        KeyToJson, IdOf);
    CHECK_EQ(static_cast<int>(r.outcome), static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
    CHECK_FALSE(r.one_minimal_verified);
  }
  const auto base_wrong = ReduceSequence(
      input, target,
      [&wrong](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
        return {Verdict::kTargetReproduced, wrong, 1ULL, "wrong"};
      },
      KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(base_wrong.outcome), static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
  const auto base_missing = ReduceSequence(
      input, target,
      [](const std::vector<SyntheticItem>&) -> PredicateResult<SyntheticKey> {
        return {Verdict::kTargetReproduced, std::nullopt, 1ULL, "missing_key"};
      },
      KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(base_missing.outcome), static_cast<int>(ReductionOutcome::kBaselineNotReproduced));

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
  CHECK_EQ(static_cast<int>(pred_budget.outcome), static_cast<int>(ReductionOutcome::kBudgetExhausted));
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

  // kHierarchical and kDependency cleanly refused.
  for (const ReductionStrategy strat : {ReductionStrategy::kHierarchical, ReductionStrategy::kDependency}) {
    ReduceOptions unimpl;
    unimpl.strategy = strat;
    const auto ru = ReduceSequence(input, target, pred, KeyToJson, IdOf, unimpl);
    CHECK_EQ(static_cast<int>(ru.outcome), static_cast<int>(ReductionOutcome::kInternalError));
    CHECK_FALSE(ru.one_minimal_verified);
    CHECK_EQ(ru.evaluations_used, 0ULL);
    CHECK_EQ(ru.reduced_count, input.size());
  }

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
  CHECK_EQ(static_cast<int>(r_clean.outcome), static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
  CHECK_EQ(r_clean.evaluations_used, 1ULL);
  CHECK_EQ(pred_calls, 0);
  CHECK_FALSE(r_clean.one_minimal_verified);

  // Preverified wrong-key baseline -> kBaselineNotReproduced, 0 predicate calls, recorded as kDifferentFailure.
  pred_calls = 0;
  const auto r_wrong = ReduceSequenceWithBaseline(input, target, wrong_base, pred, KeyToJson, IdOf);
  CHECK_EQ(static_cast<int>(r_wrong.outcome), static_cast<int>(ReductionOutcome::kBaselineNotReproduced));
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
  const auto r4_pre = ReduceSequenceWithBaseline(input, target, valid_base, pred, KeyToJson, IdOf, b4);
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
  const auto full_pre = ReduceSequenceWithBaseline(input, target, valid_base, pred, KeyToJson, IdOf);
  const int calls_pre_full = pred_calls;
  pred_calls = 0;
  const auto full_std = ReduceSequence(input, target, pred, KeyToJson, IdOf);
  const int calls_std_full = pred_calls;
  CHECK_EQ(static_cast<int>(full_pre.outcome), static_cast<int>(ReductionOutcome::kVerified1Minimal));
  CHECK_TRUE(ExtractIds(full_pre.reduced_items) == ExtractIds(full_std.reduced_items));
  CHECK_EQ(full_pre.evaluations_used, full_std.evaluations_used);
  CHECK_EQ(calls_pre_full + 1, calls_std_full);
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
  RunTest("serialize_verification_json_large_ids", TestSerializeVerificationJsonLargeIds);
  RunTest("reduce_sequence_with_baseline", TestReduceSequenceWithBaseline);
  return replayfold::test::SummarizeAndExitCode("test_reduce");
}
