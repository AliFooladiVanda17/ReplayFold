/**
 * @file monitor.hpp
 * @brief Declarative `MonitorSpec` v1 rules, 3-valued streaming monitor engine, and offline
 * checkers.
 *
 * Respects gap markers, event truncation flags, and lossy folded-trace flags so safety/liveness
 * properties never return `kSatisfied` across missing evidence (`kInconclusiveDueToGap` instead).
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::uint8_t kDomainMonitorSpec = 0x07U;
inline constexpr std::uint32_t kMonitorSpecVersion = 1U;

enum class MonitorStatus : std::uint8_t {
  kSatisfied = 0U,
  kViolated = 1U,
  kInconclusiveDueToGap = 2U,
};

enum class MonitorScope : std::uint8_t {
  kState = 0U,
  kInput = 1U,
  kOutput = 2U,
  kMeta = 3U,
};

enum class MonitorExprOp : std::uint8_t {
  kFieldRef = 0U,
  kIntConst = 1U,
  kBoolConst = 2U,
  kStringConst = 3U,
  kHasKey = 4U,
  kNot = 5U,
  kAnd = 6U,
  kOr = 7U,
  kEq = 8U,
  kNe = 9U,
  kLt = 10U,
  kLe = 11U,
  kGt = 12U,
  kGe = 13U,
  kAdd = 14U,
  kSub = 15U,
};

enum class MonitorRuleKind : std::uint8_t {
  kStateInvariant = 0U,
  kActionContract = 1U,
  kAlways = 2U,
  kEventuallyWithin = 3U,
  kSince = 4U,
  kPrecedes = 5U,
  kMonotonic = 6U,
  kConservation = 7U,
  kFifo = 8U,
  kLinearizable = 9U,
};

std::string_view ToString(MonitorStatus status) noexcept;
std::string_view ToString(MonitorScope scope) noexcept;
std::string_view ToString(MonitorRuleKind kind) noexcept;

struct MonitorLimits {
  std::size_t max_rules = 128U;
  std::size_t max_expr_nodes = 128U;
  std::size_t max_expr_depth = 16U;
  std::size_t max_pending_obligations = 65536U;
  std::size_t max_fifo_entries = 65536U;
  std::size_t max_tracked_keys = 65536U;
  std::size_t max_tracked_actors = 65536U;
  std::size_t max_seen_event_ids = 1000000U;
  std::size_t max_spec_bytes = 1ULL * 1024ULL * 1024ULL;
  std::size_t max_json_payload_bytes = 256ULL * 1024ULL;
};

struct MonitorExpr {
  MonitorExprOp op = MonitorExprOp::kBoolConst;
  MonitorScope scope = MonitorScope::kState;  // JSON kLinearizable defaults to kInput (I/O mode)
  std::string key;
  std::int64_t int_val = 0;
  bool bool_val = false;
  std::string str_val;
  std::vector<MonitorExpr> children;
};

struct MonitorRule {
  std::string id;
  MonitorRuleKind kind = MonitorRuleKind::kStateInvariant;
  std::string description;
  std::string op;  // Action filter for kActionContract ("*" = all ops)
  bool per_actor =
      false;            // Scope for kActionContract/kEventuallyWithin/kMonotonic/kSince/kPrecedes
  bool strict = false;  // For kMonotonic: cur > prev instead of cur >= prev
  bool allow_same_step = false;               // For kPrecedes: trigger may occur at same event
  std::uint64_t window_steps = 0ULL;          // For kEventuallyWithin
  MonitorScope scope = MonitorScope::kState;  // JSON kLinearizable defaults to kInput (I/O mode)
  std::string key;                            // Primary field key (kMonotonic, kLinearizable key)
  std::string version_key;                    // For kLinearizable
  std::string value_key;                      // For kFifo / kLinearizable
  std::string enqueue_op;                     // For kFifo
  std::string dequeue_op;                     // For kFifo
  std::string write_op;                       // For kLinearizable
  std::string read_op;                        // For kLinearizable
  std::vector<std::string> lhs_keys;          // For kConservation
  std::vector<std::string> rhs_keys;          // For kConservation
  std::int64_t constant = 0;                  // For kConservation
  bool require_all_keys = false;              // For kConservation
  std::optional<MonitorExpr> expr;            // kStateInvariant / kAlways
  std::optional<MonitorExpr> pre;             // kActionContract
  std::optional<MonitorExpr> post;            // kActionContract
  std::optional<MonitorExpr> trigger;         // kEventuallyWithin / kPrecedes
  std::optional<MonitorExpr> target;          // kEventuallyWithin / kPrecedes
  std::optional<MonitorExpr> p_expr;          // kSince: p S q
  std::optional<MonitorExpr> q_expr;          // kSince: p S q
  std::optional<MonitorExpr> assert_when;     // kSince: optional check guard
};

struct MonitorSpec {
  std::uint32_t spec_version = kMonitorSpecVersion;
  std::string spec_id;
  std::string description;
  std::vector<MonitorRule> rules;
};

struct MonitorRuleReport {
  std::string rule_id;
  MonitorRuleKind kind = MonitorRuleKind::kStateInvariant;
  MonitorStatus status = MonitorStatus::kSatisfied;
  std::uint64_t evaluated_events = 0ULL;
  EventId violating_event_id = 0ULL;
  std::uint64_t violating_step = 0ULL;
  std::string reason;
};

struct MonitorReport {
  std::string spec_id;
  Digest256 spec_hash{};
  MonitorStatus status = MonitorStatus::kSatisfied;
  std::uint64_t total_events = 0ULL;
  std::uint64_t gap_events = 0ULL;
  std::uint64_t dropped_events = 0ULL;
  std::uint64_t truncated_events = 0ULL;
  bool saw_gap = false;
  bool saw_truncation = false;
  bool causal_order_checked = false;
  bool causal_order_valid = true;
  std::string first_violating_rule_id;
  EventId first_violating_event_id = 0ULL;
  std::uint64_t first_violating_step = 0ULL;
  std::string first_violation_reason;
  std::vector<MonitorRuleReport> rule_reports;
};

struct MonitorOptions {
  bool enforce_causal_order = false;
  MonitorLimits limits{};
};

// Strict RFC 8259 JSON codec & domain-0x07 SHA-256 canonical spec hash.
Verdict ParseMonitorSpecJson(std::string_view json, MonitorSpec& out, Diagnostic& error,
                             const MonitorLimits& limits = {});
std::string SerializeMonitorSpecCanonicalJson(const MonitorSpec& spec);
Digest256 ComputeMonitorSpecHash(const MonitorSpec& spec);
std::string SerializeMonitorReportCanonicalJson(const MonitorReport& report);

/**
 * @brief Composable streaming invariant monitor supporting online (`FeedEvent`) and offline checks.
 *
 * Move-only and single-threaded; call `Init()` once before `FeedEvent()` and `Finalize()`.
 * `SpecHash()` returns the domain-0x07 SHA-256 of the canonicalized specification.
 */
class MonitorEngine {
public:
  MonitorEngine();
  ~MonitorEngine();
  MonitorEngine(MonitorEngine&&) noexcept;
  MonitorEngine& operator=(MonitorEngine&&) noexcept;
  MonitorEngine(const MonitorEngine&) = delete;
  MonitorEngine& operator=(const MonitorEngine&) = delete;

  Verdict Init(const MonitorSpec& spec, const MonitorOptions& options, Diagnostic& error);
  Verdict FeedEvent(const CpgEvent& event, Diagnostic& error);
  Verdict Finalize(MonitorReport& out_report, Diagnostic& error);
  const Digest256& SpecHash() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Offline helpers over raw events, folded traces, and streaming RFTB v1 readers.
Verdict CheckTraceWithMonitor(std::span<const CpgEvent> events, const MonitorSpec& spec,
                              const MonitorOptions& options, MonitorReport& out_report,
                              Diagnostic& error);
Verdict CheckFoldedTraceWithMonitor(const FoldedTrace& folded, const MonitorSpec& spec,
                                    const MonitorOptions& options, MonitorReport& out_report,
                                    Diagnostic& error);
Verdict CheckCpgReaderWithMonitor(CpgStreamReader& reader, const MonitorSpec& spec,
                                  const MonitorOptions& options, MonitorReport& out_report,
                                  Diagnostic& error);

/** @brief Maps a `MonitorStatus` verdict to its CLI exit code (noexcept). */
int MonitorExitCode(MonitorStatus status) noexcept;

}  // namespace replayfold
