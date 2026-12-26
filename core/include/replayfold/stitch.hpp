/**
 * @file stitch.hpp
 * @brief Multi-node distributed trace stitcher and isolated single-service replay helpers.
 *
 * Stitches per-node `RFTB` v1 traces (including optional `kTraceContextTable` `0x0005` chunks)
 * into a single deterministic globally topologically ordered Causal Provenance Graph (CPG) with
 * RFC 6962 Merkle root. Never fabricates missing causality: orphaned receives, duplicates, gaps,
 * and missing-sender segments are reported explicitly.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace replayfold {

/** @brief Loaded per-node trace input for `StitchDistributedTraces`. */
struct NodeTraceInput {
  std::uint64_t node_id = 0ULL;  // 0 => auto-read from kMetadata "node_id" or header.trace_id
  std::string service_name;      // empty => auto-read from kMetadata "service"
  std::vector<CpgEvent> events;
  std::vector<CpgTraceContextEntry> trace_contexts;
  bool input_truncated = false;
  bool input_had_gaps = false;
};

/** @brief Cross-node origin mapping for a stitched global event ID. */
struct StitchedEventOrigin {
  EventId global_event_id = 0ULL;
  std::uint64_t node_id = 0ULL;
  std::string service_name;
  EventId local_event_id = 0ULL;
  ActorId local_actor_id = 0ULL;
  CpgEventKind kind = CpgEventKind::kOp;
  std::optional<TraceContext> trace_ctx;
};

/** @brief Cross-node `SEND -> RECV` link discovered during stitching. */
struct CrossNodeEdge {
  EventId src_global_event_id = 0ULL;
  std::uint64_t src_node_id = 0ULL;
  EventId dst_global_event_id = 0ULL;
  std::uint64_t dst_node_id = 0ULL;
  std::uint64_t trace_id_hi = 0ULL;
  std::uint64_t trace_id_lo = 0ULL;
  bool duplicate_delivery = false;
};

struct StitchLimits {
  std::size_t max_total_events = 1000000U;
  std::size_t max_nodes = 1024U;
  CpgLimits cpg_limits{};
};

struct StitchOptions {
  bool strict_no_gaps = false;  // If true, returns kInvalidHistory on orphan/gap/truncation
  StitchLimits limits{};
};

struct StitchResult {
  Verdict verdict = Verdict::kClean;
  Diagnostic error;
  std::vector<CpgEvent> events;
  std::vector<CpgTraceContextEntry> trace_contexts;
  std::vector<StitchedEventOrigin> origins;
  std::vector<CrossNodeEdge> cross_node_edges;
  std::vector<EventId> orphaned_recv_global_ids;
  std::vector<EventId> duplicate_recv_global_ids;
  std::vector<EventId> unmatched_send_global_ids;
  Digest256 merkle_root{};
  bool has_gaps = false;
  bool has_truncation = false;
  std::size_t matched_links = 0U;
  std::size_t duplicate_deliveries = 0U;
  std::size_t orphaned_recvs = 0U;
  std::size_t unmatched_sends = 0U;
  std::size_t node_count = 0U;
};

/** @brief Loads an RFTB v1 file preserving events, metadata, gaps, and optional `0x0005` contexts.
 */
Verdict LoadNodeTraceFile(const std::filesystem::path& path, NodeTraceInput& out,
                          const CpgLimits& limits, Diagnostic& error);

/** @brief Stitches multiple node traces into a deterministic topologically ordered CPG. */
StitchResult StitchDistributedTraces(std::span<const NodeTraceInput> nodes,
                                     const StitchOptions& options = {});

/** @brief Serializes a `StitchResult` summary into canonical deterministic JSON. */
std::string SerializeStitchSummaryJson(const StitchResult& result);

/** @brief Writes stitched events and optional `kTraceContextTable` + metadata to an RFTB v1 file.
 */
Verdict WriteStitchedRftbFile(const std::filesystem::path& path, const StitchResult& result,
                              bool force_overwrite, Diagnostic& error);

/** @brief Recorded inbound message extracted for isolated single-service deterministic replay. */
struct ServiceInboundMessage {
  std::uint64_t sequence_index = 0ULL;
  EventId local_event_id = 0ULL;
  ActorId actor_id = 0ULL;
  std::string op_descriptor;
  std::vector<std::uint8_t> payload_bytes;
  std::optional<TraceContext> trace_ctx;
  std::vector<std::uint8_t> expected_snapshot_bytes;
};

/**
 * @brief Extracts recorded `kRecv` (and `kSyncRecv`) messages from a single service trace so that
 *        service can be replayed standalone via deterministic `IoSeam` inputs.
 */
class IsolatedServiceReplayer {
public:
  static Verdict LoadFromFile(const std::filesystem::path& path, IsolatedServiceReplayer& out,
                              Diagnostic& error, const CpgLimits& limits = {});
  static Verdict LoadFromEvents(std::span<const CpgEvent> events,
                                std::span<const CpgTraceContextEntry> trace_contexts,
                                IsolatedServiceReplayer& out, Diagnostic& error);

  void Reset() noexcept {
    cursor_ = 0U;
  }
  bool HasNext() const noexcept {
    return cursor_ < messages_.size();
  }
  const ServiceInboundMessage* NextMessage() noexcept;

  std::size_t MessageCount() const noexcept {
    return messages_.size();
  }
  const std::vector<ServiceInboundMessage>& Messages() const noexcept {
    return messages_;
  }
  bool SawGaps() const noexcept {
    return saw_gaps_;
  }
  std::uint64_t NodeId() const noexcept {
    return node_id_;
  }
  std::string_view ServiceName() const noexcept {
    return service_name_;
  }
  const Digest256& TraceMerkleRoot() const noexcept {
    return merkle_root_;
  }

private:
  std::uint64_t node_id_ = 0ULL;
  std::string service_name_;
  bool saw_gaps_ = false;
  Digest256 merkle_root_{};
  std::vector<ServiceInboundMessage> messages_;
  std::size_t cursor_ = 0U;
};

}  // namespace replayfold
