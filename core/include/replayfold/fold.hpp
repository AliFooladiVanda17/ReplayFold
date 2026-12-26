/**
 * @file fold.hpp
 * @brief Equivalence-preserving hierarchical trace folding (`RFTF` v1) with indexed random access.
 *
 * Bit-identical by default (`FoldMode::kBitIdentical`); lossy observational modes explicitly set
 * mandatory header flags so monitors never silently certify completeness. Const query methods on a
 * constructed `FoldedTrace` are safe to call concurrently across threads.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::array<std::uint8_t, 4> kRftfMagic = {'R', 'F', 'T', 'F'};
inline constexpr std::array<std::uint8_t, 4> kRftfEofMagic = {'R', 'F', 'T', 'E'};
inline constexpr std::uint16_t kRftfFormatMajor = 1U;
inline constexpr std::uint16_t kRftfFormatMinor = 0U;
inline constexpr std::uint16_t kRftfSchemaMajor = 1U;
inline constexpr std::uint16_t kRftfSchemaMinor = 0U;
inline constexpr std::size_t kRftfHeaderBytes = 64U;
inline constexpr std::size_t kRftfTrailerBytes = 96U;
inline constexpr std::size_t kRftfTrailerPayloadBytes = 76U;

inline constexpr std::uint32_t kRftfMandatoryFeatureMask = 0x0000FFFFU;
inline constexpr std::uint32_t kRftfOptionalFeatureMask = 0xFFFF0000U;
inline constexpr std::uint32_t kFoldFlagLossyCanonicalized = 0x00000001U;
inline constexpr std::uint32_t kFoldFlagDropMetadata = 0x00000002U;
inline constexpr std::uint32_t kFoldFlagDropSnapshots = 0x00000004U;
inline constexpr std::uint32_t kRftfFeatVectorClock = 0x00000008U;
inline constexpr std::uint32_t kRftfFeatIntervalTreeClock = 0x00000010U;
inline constexpr std::uint32_t kRftfKnownMandatoryFeatures =
    kFoldFlagLossyCanonicalized | kFoldFlagDropMetadata | kFoldFlagDropSnapshots |
    kRftfFeatVectorClock | kRftfFeatIntervalTreeClock;
inline constexpr std::uint32_t kRftfOptHasCrossIndex = 0x00010000U;
inline constexpr std::uint32_t kRftfOptHasFullMerkle = 0x00020000U;

// Structural fault-flag bits [0..15]; caller-defined bits occupy [16..31].
inline constexpr std::uint32_t kFaultFlagInputTruncated = 0x00000001U;
inline constexpr std::uint32_t kFaultFlagOutputTruncated = 0x00000002U;
inline constexpr std::uint32_t kFaultFlagSnapshotTruncated = 0x00000004U;
inline constexpr std::uint32_t kFaultFlagDanglingDep = 0x00000008U;
inline constexpr std::uint32_t kFaultFlagInvalidClock = 0x00000010U;
inline constexpr std::uint32_t kFaultFlagGapPresent = 0x00000020U;
inline constexpr std::uint32_t kFaultCallerFlagMask = 0xFFFF0000U;

inline constexpr std::uint64_t kFoldMissingPos = std::numeric_limits<std::uint64_t>::max();

enum class RftfChunkType : std::uint16_t {
  kChunkStore = 0x0101U,
  kTemplates = 0x0102U,
  kRules = 0x0103U,
  kBlocks = 0x0104U,
  kMerkleTree = 0x0105U,
  kCrossEdges = 0x0106U,
  kEofTrailer = 0xFFFFU,
};

enum class FoldMode : std::uint8_t {
  kBitIdentical = 0U,
  kObservationalEquivalence = 1U,
};

std::string_view ToString(FoldMode mode) noexcept;

struct FoldLimits {
  std::size_t window_events = 65536U;
  std::size_t block_events = 4096U;  // Power of 2 in [64, 65536]
  std::size_t max_loop_period = 64U;
  std::size_t max_repair_steps_per_block = 512U;
  std::size_t max_rule_depth = 64U;
  std::size_t max_templates = 65536U;
  std::size_t max_rules = 131072U;
  std::size_t checkpoint_stride = 256U;
  std::size_t max_indexed_cross_edges = 2000000U;
  std::size_t max_events = 1000000U;
  std::size_t max_summary_vc_actors = 64U;
  bool persist_full_merkle = false;
  ChunkStoreLimits chunk_store_limits{};
  CpgLimits cpg_limits{};
};

// Optional caller-supplied per-event fault bit classifier (bits [16..31]).
using FoldFaultPredicate = std::function<std::uint32_t(const CpgEvent&)>;

struct FoldOptions {
  FoldMode mode = FoldMode::kBitIdentical;
  bool drop_metadata_events = false;  // Observational mode only
  bool drop_state_snapshots = false;  // Observational mode only
  std::uint64_t trace_id = 0ULL;
  FoldLimits limits{};
  FoldFaultPredicate fault_predicate;
  bool force_overwrite = false;
};

struct ClockSummary {
  std::uint8_t clock_tags_present_mask = 0U;
  bool has_comparable_bounds =
      false;           // True only for homogeneous valid VC <= max_summary_vc_actors
  VectorClock vc_min;  // Synthetic lattice lower bound (NOT a real event clock)
  VectorClock vc_max;  // Synthetic lattice upper bound (NOT a real event clock)
  std::uint64_t min_vc_sum = 0ULL;
  std::uint64_t max_vc_sum = 0ULL;
  std::size_t max_itc_depth = 0U;
  std::size_t max_itc_nodes = 0U;
};

struct FoldBlockSummary {
  std::uint64_t start_pos = 0ULL;
  std::uint64_t event_count = 0ULL;
  Digest256 state_hash{};
  std::uint64_t min_seq = 0ULL;
  std::uint64_t max_seq = 0ULL;
  EventId min_event_id = 0ULL;
  EventId max_event_id = 0ULL;
  ClockSummary clock_summary{};
  bool has_gap = false;
  std::uint64_t gap_event_count = 0ULL;
  std::uint64_t dropped_event_count = 0ULL;
  bool dropped_count_overflow = false;
  bool has_fault = false;
  std::uint32_t fault_flags = 0U;
  std::uint64_t inbound_cross_count = 0ULL;
  std::uint64_t outbound_cross_count = 0ULL;
  std::uint64_t dangling_dep_count = 0ULL;
  std::uint64_t min_external_src_pos = kFoldMissingPos;
  std::uint64_t max_external_src_pos = kFoldMissingPos;
  std::uint64_t min_external_dst_pos = kFoldMissingPos;
  std::uint64_t max_external_dst_pos = kFoldMissingPos;
  std::array<std::uint64_t, 2> peer_actor_bloom{};
  std::array<std::uint64_t, 2> actor_bloom{};
  std::size_t distinct_actor_count = 0U;  // Exact iff <= 16; lower bound on merged internal nodes
  std::vector<ActorId> actors_inline_exact;  // Populated iff distinct_actor_count <= 16
};

struct CrossEdge {
  EventId src_event_id = 0ULL;
  std::uint64_t src_pos = 0ULL;
  EventId dst_event_id = 0ULL;
  std::uint64_t dst_pos = 0ULL;

  bool operator==(const CrossEdge&) const noexcept = default;
};

struct FoldStats {
  FoldMode mode = FoldMode::kBitIdentical;
  bool bit_identical = true;
  std::uint64_t original_events = 0ULL;
  std::uint64_t folded_events = 0ULL;
  std::uint64_t leaf_blocks = 0ULL;
  std::uint64_t tree_nodes = 0ULL;
  std::uint64_t unique_templates = 0ULL;
  std::uint64_t grammar_rules = 0ULL;
  std::uint64_t repeat_nodes = 0ULL;
  std::uint64_t cross_edges_indexed = 0ULL;
  std::uint64_t unique_chunks = 0ULL;
  std::uint64_t unique_chunk_bytes = 0ULL;
  std::uint64_t logical_chunk_bytes = 0ULL;
  bool cross_index_complete = true;
  bool templates_saturated = false;
  bool rules_saturated = false;
};

/**
 * @brief Hierarchical folded causal trace with O(log L + D) random access and RFC 6962 commitments.
 *
 * Move-only owner of templates, grammar rules, block summaries, and deduplicated `ChunkStore`.
 */
class FoldedTrace {
public:
  FoldedTrace();
  ~FoldedTrace();
  FoldedTrace(FoldedTrace&&) noexcept;
  FoldedTrace& operator=(FoldedTrace&&) noexcept;
  FoldedTrace(const FoldedTrace&) = delete;
  FoldedTrace& operator=(const FoldedTrace&) = delete;

  static Verdict FoldEvents(std::span<const CpgEvent> events, const FoldOptions& options,
                            FoldedTrace& out, Diagnostic& error);
  static Verdict FoldFromReader(CpgStreamReader& reader, const FoldOptions& options,
                                FoldedTrace& out, Diagnostic& error);

  // Full materialization (exact bit-identical when mode == kBitIdentical).
  Verdict Unfold(std::vector<CpgEvent>& out, Diagnostic& error) const;
  Verdict UnfoldToCallback(const std::function<Verdict(const CpgEvent&, Diagnostic&)>& cb,
                           Diagnostic& error) const;

  // Iterative O(log L + D) random access and O(log L + D + count) range unfold.
  Verdict EventAt(std::uint64_t index, CpgEvent& out, Diagnostic& error) const;
  Verdict RangeUnfold(std::uint64_t start, std::uint64_t count, std::vector<CpgEvent>& out,
                      Diagnostic& error) const;

  // Crossing causal-edge queries without payload materialization.
  Verdict HasExternalCausalEdge(std::uint64_t start, std::uint64_t count, bool& out_has_external,
                                Diagnostic& error) const;
  Verdict QueryCrossingEdges(std::uint64_t start, std::uint64_t count, bool include_program_order,
                             std::vector<CrossEdge>& out, Diagnostic& error) const;

  // Block-level summaries and RFC 6962 Merkle commitment / proofs.
  std::uint64_t EventCount() const noexcept;
  std::size_t BlockEvents() const noexcept;
  std::size_t LeafCount() const noexcept;
  std::size_t NodeCount() const noexcept;
  const FoldBlockSummary& RootSummary() const;
  const FoldBlockSummary& LeafSummary(std::size_t leaf_index) const;
  const FoldBlockSummary& NodeSummary(std::size_t node_index) const;
  const Digest256& MerkleRoot() const noexcept;
  const FoldStats& Stats() const noexcept;
  FoldMode Mode() const noexcept;
  std::uint64_t TraceId() const noexcept;
  std::uint32_t FeatureFlags() const noexcept;
  bool IsEmpty() const noexcept;

  // Builds an event-level RFC 6962 proof (uses persisted tree if present, or
  // recomputes only the single owning B-event leaf block on demand).
  Verdict BuildEventMerkleProof(std::uint64_t index, MerkleInclusionProof& out,
                                Diagnostic& error) const;

  // Sublinear Merkle diff across two folded traces (same block_events compares
  // upper block tree first, expanding only differing leaf blocks).
  static Verdict Diff(const FoldedTrace& baseline, const FoldedTrace& candidate,
                      const MerkleDiffOptions& options, MerkleDiffResult& out, Diagnostic& error);

  // Standalone RFTF v1 little-endian + CRC32C wire codec.
  Verdict EncodeBytes(std::vector<std::uint8_t>& out, Diagnostic& error) const;
  static Verdict DecodeBytes(std::span<const std::uint8_t> bytes, const FoldLimits& limits,
                             bool verify_merkle, FoldedTrace& out, Diagnostic& error);
  Verdict WriteFile(const std::filesystem::path& path, bool force_overwrite,
                    Diagnostic& error) const;
  static Verdict ReadFile(const std::filesystem::path& path, const FoldLimits& limits,
                          bool verify_merkle, FoldedTrace& out, Diagnostic& error);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace replayfold
