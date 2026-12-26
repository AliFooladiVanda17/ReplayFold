/**
 * @file formal_export.hpp
 * @brief Deterministic TLA+ / TLC trace-validation and SMT-LIB2 (`QF_LIA`) exporters.
 *
 * Exports emit LF-normalized text bound to the trace's RFC 6962 Merkle root and optional
 * `MonitorSpec` hash. Functions are stateless and safe for concurrent calls on distinct paths.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/types.hpp"

#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace replayfold {

struct TlaExportArtifacts {
  std::string ndjson_trace;
  std::string tla_module;
  std::string tla_cfg;
  Digest256 trace_merkle_root{};
  std::optional<Digest256> spec_hash;
};

struct SmtExportArtifact {
  std::string smt2_script;
  Digest256 trace_merkle_root{};
  Digest256 spec_hash{};
  std::size_t event_count = 0U;
  std::size_t causal_edge_count = 0U;
  std::size_t gap_count = 0U;
};

/** @brief Emits deterministic NDJSON action trace plus self-contained TLA+ validation module and
 * `.cfg`. */
Verdict ExportTlaTrace(std::span<const CpgEvent> events, const MonitorSpec* optional_spec,
                       std::string_view module_name, TlaExportArtifacts& out, Diagnostic& error);

/** @brief Atomically writes TLA+ export files into `out_dir`, rejecting overwrites unless
 * `force_overwrite`. */
Verdict WriteTlaExportDirectory(const TlaExportArtifacts& artifacts,
                                const std::filesystem::path& out_dir, bool force_overwrite,
                                Diagnostic& error);

/**
 * @brief Emits a deterministic SMT-LIB2 (`QF_LIA`) script encoding causal order, snapshots, gaps,
 * and negated invariants.
 *
 * Intended for independent offline verification with external solvers (e.g., Z3 or cvc5).
 */
Verdict ExportSmtLib2(std::span<const CpgEvent> events, const MonitorSpec& spec,
                      SmtExportArtifact& out, Diagnostic& error);

}  // namespace replayfold
