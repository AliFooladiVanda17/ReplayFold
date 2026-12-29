/**
 * @file ci_gate.hpp
 * @brief Fail-closed CI regression gate comparing a candidate trace against a golden baseline.
 *
 * Evaluates monitor invariants (`.rfspec` or JSON), RFC 6962 Merkle trace diff segments, optional
 * latency percentiles extracted from recorded state/metadata fields (honestly reporting
 * `latency_available = false` when absent), and strict-gap enforcement. Outputs deterministic
 * `gate_report.json` and PR-ready Markdown scorecards.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/types.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace replayfold {

struct CiGateOptions {
  bool strict_gaps = true;
  bool enforce_causal_order = false;
  std::optional<std::uint64_t> max_diff_segments;
  std::optional<std::uint64_t> max_p99_us;
  std::optional<std::uint32_t> max_p99_regression_pct;
  std::string baseline_label = "baseline";
  std::string candidate_label = "candidate";
  std::uint64_t trace_id = 0ULL;
};

struct CiGateLatencyStats {
  bool available = false;
  std::size_t sample_count = 0U;
  std::uint64_t p50_us = 0ULL;
  std::uint64_t p99_us = 0ULL;
  std::uint64_t max_us = 0ULL;
};

struct CiGateReport {
  bool passed = false;
  std::string verdict;  // "PASS", "FAIL", "INCONCLUSIVE_DUE_TO_GAP"
  std::vector<std::string> failure_reasons;
  std::string baseline_label;
  std::string candidate_label;
  std::string spec_id;
  Digest256 spec_hash{};
  MonitorStatus monitor_status = MonitorStatus::kSatisfied;
  bool saw_gap = false;
  bool saw_truncation = false;
  std::string first_violating_rule_id;
  EventId first_violating_event_id = 0ULL;
  std::size_t baseline_events = 0U;
  std::size_t candidate_events = 0U;
  Digest256 baseline_merkle_root{};
  Digest256 candidate_merkle_root{};
  bool identical_merkle = false;
  std::uint64_t diff_segments = 0ULL;
  std::uint64_t subtrees_pruned = 0ULL;
  CiGateLatencyStats baseline_latency;
  CiGateLatencyStats candidate_latency;
  std::string markdown_summary;
};

/**
 * @brief Runs all CI regression checks and builds both structured report and Markdown scorecard.
 */
Verdict RunCiGate(std::span<const CpgEvent> baseline_events,
                  std::span<const CpgEvent> candidate_events, const MonitorSpec& spec,
                  const CiGateOptions& options, CiGateReport& out_report, Diagnostic& error);

/**
 * @brief Serializes `CiGateReport` as deterministic JSON (`gate_report.json`).
 */
std::string SerializeCiGateJson(const CiGateReport& report);

}  // namespace replayfold
