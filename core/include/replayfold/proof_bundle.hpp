/**
 * @file proof_bundle.hpp
 * @brief Tamper-evident `.rfbundle` v1 (`RFBD`) proof archive creation and verification.
 *
 * Packages a raw `RFTB` or folded `RFTF` trace, canonical `MonitorSpec`, verdict report, optional
 * TLA+/SMT exports, and a domain-0x08 cryptographic binding hash with strict CRC32C framing.
 * Functions are stateless; file helpers use `safe_io` symlink/reparse rejection and atomic writes.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace replayfold {

inline constexpr std::array<std::uint8_t, 4> kRfbdMagic = {'R', 'F', 'B', 'D'};
inline constexpr std::array<std::uint8_t, 4> kRfbdEofMagic = {'R', 'F', 'B', 'E'};
inline constexpr std::uint16_t kRfbdFormatMajor = 1U;
inline constexpr std::uint16_t kRfbdFormatMinor = 0U;
inline constexpr std::uint16_t kRfbdSchemaMajor = 1U;
inline constexpr std::uint16_t kRfbdSchemaMinor = 0U;
inline constexpr std::size_t kRfbdHeaderBytes = 64U;
inline constexpr std::size_t kRfbdTrailerPayloadBytes = 148U;
inline constexpr std::size_t kRfbdTrailerBytes = 168U;

inline constexpr std::uint8_t kDomainProofBundle = 0x08U;

inline constexpr std::uint32_t kRfbdMandatoryFeatureMask = 0x0000FFFFU;
inline constexpr std::uint32_t kRfbdOptHasTla = 0x00010000U;
inline constexpr std::uint32_t kRfbdOptHasSmt = 0x00020000U;
inline constexpr std::uint32_t kRfbdOptMinimized = 0x00040000U;

enum class RfbdTraceFormat : std::uint8_t {
  kRftb = 1U,
  kRftf = 2U,
};

enum class RfbdChunkType : std::uint16_t {
  kManifest = 0x0201U,
  kTracePayload = 0x0202U,
  kMonitorSpec = 0x0203U,
  kVerdictReport = 0x0204U,
  kTlaExport = 0x0205U,
  kSmtExport = 0x0206U,
  kEofTrailer = 0xFFFFU,
};

struct ProofBundleLimits {
  std::size_t max_bundle_bytes = 512ULL * 1024ULL * 1024ULL;
  std::size_t max_chunk_payload_bytes = 256ULL * 1024ULL * 1024ULL;
  std::size_t max_events = 1000000U;
  MonitorLimits monitor_limits{};
  FoldLimits fold_limits{};
};

struct ProofBundleCreateOptions {
  RfbdTraceFormat trace_format = RfbdTraceFormat::kRftb;
  std::span<const std::uint8_t> trace_bytes;
  MonitorSpec spec;
  MonitorOptions monitor_options{};
  std::uint64_t trace_id = 0ULL;
  bool include_tla = false;
  bool include_smt = false;
  bool minimized = false;
  std::optional<Digest256> original_merkle_root;
  std::string build_config = "iso-cpp20";
  ProofBundleLimits limits{};
};

struct ProofBundleVerifyOptions {
  bool recheck_monitor = true;
  bool require_causal_order_checked = false;
  std::optional<Digest256> expected_spec_hash;
  std::optional<Digest256> expected_trace_root;
  ProofBundleLimits limits{};
};

struct ProofBundleSummary {
  RfbdTraceFormat trace_format = RfbdTraceFormat::kRftb;
  MonitorStatus verdict = MonitorStatus::kSatisfied;
  std::uint64_t trace_id = 0ULL;
  std::uint64_t trace_event_count = 0ULL;
  Digest256 trace_merkle_root{};
  std::string spec_id;
  Digest256 spec_hash{};
  Digest256 manifest_hash{};
  Digest256 binding_hash{};
  bool saw_gap = false;
  bool saw_truncation = false;
  bool causal_order_checked = false;
  bool minimized = false;
  std::string original_merkle_root_hex;
  bool has_tla = false;
  bool has_smt = false;
  bool monitor_rechecked = false;
  std::string first_violating_rule_id;
  EventId first_violating_event_id = 0ULL;
  std::string manifest_json;
  std::string report_json;
};

/**
 * @brief Packages `options.trace_bytes` and monitor verdict into a deterministic `.rfbundle` v1
 * byte vector.
 *
 * Borrows `options.trace_bytes` for the call duration only; `out_bytes` and `out_summary` own all
 * outputs.
 */
Verdict CreateProofBundleBytes(const ProofBundleCreateOptions& options,
                               std::vector<std::uint8_t>& out_bytes,
                               ProofBundleSummary& out_summary, Diagnostic& error);

/**
 * @brief Verifies `.rfbundle` v1 wire framing, CRC32C, Merkle root, domain-0x08 binding hash, and
 * optional monitor recheck.
 *
 * Rejects truncated/corrupted inputs with zero UB and enforces
 * `options.require_causal_order_checked` and expected hashes.
 */
Verdict VerifyProofBundleBytes(std::span<const std::uint8_t> bytes,
                               const ProofBundleVerifyOptions& options,
                               ProofBundleSummary& out_summary, Diagnostic& error);

/** @brief Atomically writes `bundle_bytes` to `path`, refusing overwrites unless `force_overwrite`.
 */
Verdict WriteProofBundleFile(const std::filesystem::path& path,
                             std::span<const std::uint8_t> bundle_bytes, bool force_overwrite,
                             Diagnostic& error);

/** @brief Safely reads a regular `.rfbundle` file within `options.limits` and runs
 * `VerifyProofBundleBytes`. */
Verdict ReadAndVerifyProofBundleFile(const std::filesystem::path& path,
                                     const ProofBundleVerifyOptions& options,
                                     ProofBundleSummary& out_summary, Diagnostic& error);

}  // namespace replayfold
