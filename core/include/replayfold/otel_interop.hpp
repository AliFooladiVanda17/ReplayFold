/**
 * @file otel_interop.hpp
 * @brief Perfetto/Chrome Trace Event JSON & OpenTelemetry (OTLP) JSON import/export.
 *
 * Exports causal ReplayFold CPG event sequences into Perfetto/Chrome Trace Event format
 * (`ph: "X"`, `"s"`, `"f"`) and OTLP JSON (`resourceSpans`/`scopeSpans`/`spans`). Imports strict
 * OTLP JSON span batches into ReplayFold `CpgEvent`s, honestly emitting explicit
 * `kDiscontinuityGap` markers whenever a `parentSpanId` references a missing span.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::size_t kMaxOtlpImportBytes = 64ULL * 1024ULL * 1024ULL;
inline constexpr std::size_t kMaxOtlpSpans = 200000U;

struct OtlpImportSummary {
  std::size_t span_count = 0U;
  std::size_t actor_count = 0U;
  std::size_t matched_parent_edges = 0U;
  std::size_t orphan_parent_gaps = 0U;
  bool has_gaps = false;
  std::map<ActorId, std::string> actor_labels;
};

/**
 * @brief Exports CPG events as Perfetto / Chrome Trace Event JSON (`{"traceEvents":[...]}`).
 */
Verdict ExportChromeTraceJson(std::span<const CpgEvent> events,
                              const std::map<ActorId, std::string>& actor_labels,
                              std::uint64_t trace_id, std::string& out_json, Diagnostic& error);

/**
 * @brief Exports CPG events as OpenTelemetry (OTLP) JSON (`resourceSpans`).
 */
Verdict ExportOtlpJson(std::span<const CpgEvent> events,
                       const std::map<ActorId, std::string>& actor_labels, std::uint64_t trace_id,
                       std::string& out_json, Diagnostic& error);

/**
 * @brief Strictly imports OTLP JSON span batches into CPG events with orphan-parent gap honesty.
 */
Verdict ImportOtlpJson(std::string_view json_text, std::vector<CpgEvent>& out_events,
                       OtlpImportSummary& out_summary, Diagnostic& error);

}  // namespace replayfold
