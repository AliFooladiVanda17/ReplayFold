/**
 * @file rfspec.hpp
 * @brief Human-friendly declarative `.rfspec` DSL parser compiling to `MonitorSpec` IR.
 *
 * Compiles concise rules (`invariant`, `always`, `contract`, `eventually_within`, `precedes`,
 * `since`, `monotonic`, `conservation`, `fifo`, `linearizable`) deterministically into the
 * verified `MonitorSpec` v1 IR used by the monitor engine, TLA+ exporter, SMT-LIB2 exporter, and
 * `.rfbundle` v1 proof archives. Records exact 1-based `line:col` source locations for every rule.
 *
 * Security & bounds: strictly enforces `MonitorLimits` (`max_spec_bytes`, `max_rules`,
 * `max_expr_nodes`, `max_expr_depth`) and token caps with zero unbounded recursion.
 */
#pragma once

#include "replayfold/monitor.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::size_t kMaxRfSpecTokens = 16384U;

struct RfSpecRuleLocation {
  std::string rule_id;
  std::string kind;
  std::uint32_t line = 0U;
  std::uint32_t col = 0U;
};

struct RfSpecParseMetadata {
  std::vector<RfSpecRuleLocation> rule_locations;
  std::size_t token_count = 0U;
  std::size_t line_count = 0U;
};

/**
 * @brief Parses a `.rfspec` document strictly into `MonitorSpec` v1 IR with `line:col` diagnostics.
 */
Verdict ParseRfSpec(std::string_view text, MonitorSpec& out_spec, Diagnostic& error,
                    const MonitorLimits& limits = {}, RfSpecParseMetadata* out_meta = nullptr);

/**
 * @brief Returns true if `path_utf8` ends with `.rfspec` (ASCII case-insensitive).
 */
bool HasRfSpecExtension(std::string_view path_utf8) noexcept;

/**
 * @brief Auto-detects `.rfspec` vs JSON `MonitorSpec` v1 (by extension hint or leading `{`).
 */
Verdict ParseMonitorSpecAuto(std::string_view text, std::string_view path_hint_utf8,
                             MonitorSpec& out_spec, Diagnostic& error,
                             const MonitorLimits& limits = {},
                             RfSpecParseMetadata* out_meta = nullptr);

/**
 * @brief Serializes a parsed `MonitorSpec` + optional source map as deterministic JSON.
 */
std::string SerializeRfSpecSummaryJson(const MonitorSpec& spec, const Digest256& spec_hash,
                                       const RfSpecParseMetadata* meta = nullptr);

}  // namespace replayfold
