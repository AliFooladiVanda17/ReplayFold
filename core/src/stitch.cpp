#include "replayfold/stitch.hpp"

#include "pal.hpp"
#include "replayfold/merkle.hpp"
#include "safe_io.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <istream>
#include <limits>
#include <map>
#include <queue>
#include <streambuf>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace replayfold {
namespace {

constexpr std::size_t kMaxTraceCtxChunkEntries = 200000U;

class SpanReadStreambuf final : public std::streambuf {
public:
  explicit SpanReadStreambuf(std::span<const std::uint8_t> bytes) noexcept {
    // Safe: std::istream only reads through this streambuf.
    char* begin = const_cast<char*>(reinterpret_cast<const char*>(bytes.data()));
    char* end = begin + static_cast<std::ptrdiff_t>(bytes.size());
    setg(begin, begin, end);
  }

protected:
  pos_type seekoff(off_type off, std::ios_base::seekdir dir,
                   std::ios_base::openmode which) override {
    if ((which & std::ios_base::in) == 0) {
      return pos_type(off_type(-1));
    }
    const off_type size = static_cast<off_type>(egptr() - eback());
    off_type base = 0;
    if (dir == std::ios_base::beg) {
      base = 0;
    } else if (dir == std::ios_base::cur) {
      base = static_cast<off_type>(gptr() - eback());
    } else if (dir == std::ios_base::end) {
      base = size;
    } else {
      return pos_type(off_type(-1));
    }
    if (off < -base || off > size - base) {
      return pos_type(off_type(-1));
    }
    const off_type target = base + off;
    setg(eback(), eback() + target, egptr());
    return pos_type(target);
  }

  pos_type seekpos(pos_type pos, std::ios_base::openmode which) override {
    return seekoff(off_type(pos), std::ios_base::beg, which);
  }
};

struct LinkKey {
  std::uint64_t trace_id_hi = 0ULL;
  std::uint64_t trace_id_lo = 0ULL;
  std::uint64_t origin_node_id = 0ULL;
  std::uint64_t origin_event_id = 0ULL;

  bool operator==(const LinkKey&) const noexcept = default;
};

struct LinkKeyHash {
  std::size_t operator()(const LinkKey& k) const noexcept {
    std::uint64_t h = k.trace_id_hi ^ (k.trace_id_lo * 0x9E3779B97F4A7C15ULL);
    h ^= (k.origin_node_id + 0x9E3779B97F4A7C15ULL + (h << 6U) + (h >> 2U));
    h ^= (k.origin_event_id + 0x9E3779B97F4A7C15ULL + (h << 6U) + (h >> 2U));
    return static_cast<std::size_t>(h);
  }
};

struct NodeEventKey {
  std::size_t node_idx = 0U;
  EventId local_event_id = 0ULL;

  bool operator==(const NodeEventKey&) const noexcept = default;
};

struct NodeEventKeyHash {
  std::size_t operator()(const NodeEventKey& k) const noexcept {
    return static_cast<std::size_t>(k.node_idx * 1315423911ULL ^ k.local_event_id);
  }
};

bool IsSendKind(CpgEventKind k) noexcept {
  return k == CpgEventKind::kSend || k == CpgEventKind::kSyncSend;
}

bool IsRecvKind(CpgEventKind k) noexcept {
  return k == CpgEventKind::kRecv || k == CpgEventKind::kSyncRecv;
}

bool ParseUint64Text(std::string_view s, std::uint64_t& out) noexcept {
  if (s.empty()) {
    return false;
  }
  std::uint64_t v = 0ULL;
  for (char ch : s) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    const std::uint64_t d = static_cast<std::uint64_t>(ch - '0');
    if (v > (std::numeric_limits<std::uint64_t>::max() - d) / 10ULL) {
      return false;
    }
    v = v * 10ULL + d;
  }
  out = v;
  return true;
}

struct SortKey {
  std::uint64_t hlc_us = 0ULL;
  std::uint16_t hlc_logical = 0U;
  std::uint64_t node_id = 0ULL;
  EventId local_event_id = 0ULL;
  std::size_t raw_idx = 0U;

  bool operator>(const SortKey& other) const noexcept {
    return std::tie(hlc_us, hlc_logical, node_id, local_event_id, raw_idx) >
           std::tie(other.hlc_us, other.hlc_logical, other.node_id, other.local_event_id,
                    other.raw_idx);
  }
};

Verdict ParseChunkedNodeBytes(std::span<const std::uint8_t> bytes, const CpgLimits& limits,
                              NodeTraceInput& out, Diagnostic& error) {
  out = NodeTraceInput{};
  SpanReadStreambuf buf(bytes);
  std::istream iss(&buf);

  CpgStreamReader reader;
  Verdict v = reader.OpenStream(iss, limits, /*validate_unique_ids=*/true, &error);
  if (v != Verdict::kClean) {
    return v;
  }

  std::uint64_t total_events = 0ULL;
  std::unordered_set<EventId> seen_trace_ctx_ids;
  while (true) {
    CpgChunkHeader ch{};
    std::vector<std::uint8_t> payload;
    CpgReadStatus status = CpgReadStatus::kEndOfFile;
    v = reader.NextChunk(ch, payload, status, error);
    if (v != Verdict::kClean) {
      return v;
    }
    if (status == CpgReadStatus::kEndOfFile) {
      break;
    }
    if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kEvents)) {
      std::size_t pos = 0U;
      for (std::uint32_t i = 0U; i < ch.record_count; ++i) {
        if (payload.size() - pos < kRftbEventLenPrefixBytes) {
          error = Diagnostic{"truncated_event_len", "truncated event len in kEvents", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        const std::uint32_t rec_len = pal::ReadLe32(payload.data() + pos);
        pos += kRftbEventLenPrefixBytes;
        if (rec_len > payload.size() - pos) {
          error = Diagnostic{"truncated_event_body", "truncated event body in kEvents", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        if (total_events >= static_cast<std::uint64_t>(limits.max_events)) {
          error = Diagnostic{"max_events_exceeded", "node trace exceeds max_events", 0U, 0U, 0U};
          return Verdict::kResourceExhaustion;
        }
        CpgEvent ev;
        v = DecodeCpgEventRecord(std::span<const std::uint8_t>(payload.data() + pos, rec_len),
                                 reader.Header().feature_flags, limits, ev, error);
        if (v != Verdict::kClean) {
          return v;
        }
        pos += rec_len;
        if (ev.kind == CpgEventKind::kDiscontinuityGap) {
          out.input_had_gaps = true;
        }
        out.events.push_back(std::move(ev));
        ++total_events;
      }
      if (pos != payload.size()) {
        error = Diagnostic{"trailing_event_bytes", "kEvents chunk has trailing bytes", 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
    } else if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kTraceContextTable)) {
      if (out.trace_contexts.size() >= limits.max_events) {
        error = Diagnostic{"max_trace_ctx_exceeded", "trace context table exceeds max_events", 0U,
                           0U, 0U};
        return Verdict::kResourceExhaustion;
      }
      const std::size_t prev_sz = out.trace_contexts.size();
      v = DecodeTraceContextTable(payload, ch.record_count, limits.max_events - prev_sz,
                                  out.trace_contexts, error);
      if (v != Verdict::kClean) {
        return v;
      }
      for (std::size_t i = prev_sz; i < out.trace_contexts.size(); ++i) {
        const EventId ev_id = out.trace_contexts[i].event_id;
        if (!seen_trace_ctx_ids.insert(ev_id).second) {
          error = Diagnostic{"duplicate_trace_ctx_event",
                             "duplicate event_id across trace context table chunks", 0U, 0U, ev_id};
          return Verdict::kMalformedInput;
        }
      }
    } else if (ch.chunk_type == static_cast<std::uint16_t>(CpgChunkType::kMetadata)) {
      std::size_t pos = 0U;
      for (std::uint32_t i = 0U; i < ch.record_count; ++i) {
        if (payload.size() - pos < 2U) {
          error = Diagnostic{"truncated_meta_key_len", "truncated metadata key len", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        const std::uint16_t klen = pal::ReadLe16(payload.data() + pos);
        pos += 2U;
        if (klen > payload.size() - pos) {
          error = Diagnostic{"truncated_meta_key", "truncated metadata key", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        std::string key(reinterpret_cast<const char*>(payload.data() + pos), klen);
        pos += klen;
        if (payload.size() - pos < 4U) {
          error = Diagnostic{"truncated_meta_val_len", "truncated metadata val len", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        const std::uint32_t vlen = pal::ReadLe32(payload.data() + pos);
        pos += 4U;
        if (vlen > payload.size() - pos) {
          error = Diagnostic{"truncated_meta_val", "truncated metadata val", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        std::string val(reinterpret_cast<const char*>(payload.data() + pos), vlen);
        pos += vlen;
        if (key == "node_id") {
          std::uint64_t nid = 0ULL;
          if (ParseUint64Text(val, nid)) {
            out.node_id = nid;
          }
        } else if (key == "service") {
          out.service_name = std::move(val);
        } else if (key == "producer_crashed" && val == "1") {
          out.input_had_gaps = true;
        }
      }
      if (pos != payload.size()) {
        error =
            Diagnostic{"trailing_metadata_bytes", "kMetadata chunk has trailing bytes", 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
    }
  }

  if (out.node_id == 0ULL) {
    out.node_id = reader.Header().trace_id;
  }
  const CpgEofStatus eof = reader.EofStatus();
  if (eof != CpgEofStatus::kEofComplete) {
    out.input_truncated = true;
    out.input_had_gaps = true;
  }
  return Verdict::kClean;
}

}  // namespace

Verdict LoadNodeTraceFile(const std::filesystem::path& path, NodeTraceInput& out,
                          const CpgLimits& limits, Diagnostic& error) {
  std::vector<std::uint8_t> bytes;
  const Verdict rv = ReadRegularFileSafe(path, limits.max_file_bytes, bytes, error);
  if (rv != Verdict::kClean) {
    return rv;
  }
  return ParseChunkedNodeBytes(bytes, limits, out, error);
}

StitchResult StitchDistributedTraces(std::span<const NodeTraceInput> nodes,
                                     const StitchOptions& options) {
  StitchResult res;
  res.node_count = nodes.size();
  if (nodes.size() > options.limits.max_nodes) {
    res.verdict = Verdict::kResourceExhaustion;
    res.error = Diagnostic{"max_nodes_exceeded", "node count exceeds max_nodes", 0U, 0U, 0U};
    return res;
  }

  // Compute collision-free fallback node IDs above the max explicit node_id and
  // canonicalize node order deterministically without relying on input argument order.
  std::uint64_t max_explicit_nid = 0ULL;
  for (const auto& n : nodes) {
    if (n.node_id > max_explicit_nid) {
      max_explicit_nid = n.node_id;
    }
  }
  auto content_tiebreak = [&](std::size_t idx) -> std::uint64_t {
    const auto& n = nodes[idx];
    std::uint64_t h = 1469598103934665603ULL;
    auto mix = [&](std::uint64_t v) {
      h ^= v;
      h *= 1099511628211ULL;
    };
    mix(n.events.size());
    for (char ch : n.service_name) {
      mix(static_cast<unsigned char>(ch));
    }
    for (std::size_t i = 0U; i < std::min<std::size_t>(n.events.size(), 8U); ++i) {
      mix(static_cast<std::uint64_t>(n.events[i].kind));
      mix(n.events[i].event_id);
      mix(n.events[i].op_descriptor.size());
      for (char ch : n.events[i].op_descriptor) {
        mix(static_cast<unsigned char>(ch));
      }
    }
    return h;
  };
  std::vector<std::uint64_t> node_hashes(nodes.size(), 0ULL);
  std::vector<std::size_t> node_order(nodes.size());
  for (std::size_t i = 0U; i < nodes.size(); ++i) {
    node_order[i] = i;
    node_hashes[i] = content_tiebreak(i);
  }
  std::sort(node_order.begin(), node_order.end(), [&](std::size_t a, std::size_t b) {
    const std::uint64_t za = nodes[a].node_id == 0ULL ? 1ULL : 0ULL;
    const std::uint64_t zb = nodes[b].node_id == 0ULL ? 1ULL : 0ULL;
    return std::tie(za, nodes[a].node_id, nodes[a].service_name, node_hashes[a], a) <
           std::tie(zb, nodes[b].node_id, nodes[b].service_name, node_hashes[b], b);
  });
  std::vector<std::uint64_t> effective_node_ids(nodes.size(), 0ULL);
  std::uint64_t next_fallback_nid = max_explicit_nid;
  for (std::size_t ni : node_order) {
    if (nodes[ni].node_id != 0ULL) {
      effective_node_ids[ni] = nodes[ni].node_id;
    } else {
      if (next_fallback_nid == std::numeric_limits<std::uint64_t>::max()) {
        res.verdict = Verdict::kResourceExhaustion;
        res.error =
            Diagnostic{"node_id_overflow", "unable to allocate fallback node_id", 0U, 0U, 0U};
        return res;
      }
      effective_node_ids[ni] = ++next_fallback_nid;
    }
  }

  struct RawItem {
    std::size_t node_idx = 0U;
    std::uint64_t node_id = 0ULL;
    std::string service_name;
    CpgEvent event;
    std::optional<TraceContext> ctx;
  };
  std::vector<RawItem> items;
  std::unordered_map<NodeEventKey, std::size_t, NodeEventKeyHash> local_to_raw;
  std::unordered_map<LinkKey, std::size_t, LinkKeyHash> send_by_link;
  std::unordered_map<LinkKey, std::size_t, LinkKeyHash> recv_counts;

  std::size_t total = 0U;
  for (std::size_t order_pos = 0U; order_pos < node_order.size(); ++order_pos) {
    const std::size_t ni = node_order[order_pos];
    const auto& n = nodes[ni];
    if (n.input_had_gaps) {
      res.has_gaps = true;
    }
    if (n.input_truncated) {
      res.has_truncation = true;
      res.has_gaps = true;
    }
    if (n.events.size() > options.limits.max_total_events - total) {
      res.verdict = Verdict::kResourceExhaustion;
      res.error = Diagnostic{"max_total_events_exceeded", "stitched trace exceeds max_total_events",
                             0U, 0U, 0U};
      return res;
    }
    total += n.events.size();

    const std::uint64_t nid = effective_node_ids[ni];
    std::unordered_map<EventId, TraceContext> ctx_map;
    ctx_map.reserve(n.trace_contexts.size());
    for (const auto& entry : n.trace_contexts) {
      ctx_map[entry.event_id] = entry.ctx;
    }

    for (const auto& ev : n.events) {
      if (ev.kind == CpgEventKind::kDiscontinuityGap) {
        res.has_gaps = true;
      }
      const std::size_t raw_idx = items.size();
      RawItem ri;
      ri.node_idx = ni;
      ri.node_id = nid;
      ri.service_name = n.service_name;
      ri.event = ev;
      const auto cit = ctx_map.find(ev.event_id);
      if (cit != ctx_map.end()) {
        ri.ctx = cit->second;
      }
      const auto [it, inserted] = local_to_raw.emplace(NodeEventKey{ni, ev.event_id}, raw_idx);
      if (!inserted) {
        res.verdict = Verdict::kInvalidHistory;
        res.error =
            Diagnostic{"duplicate_local_event_id", "duplicate event_id within a single node trace",
                       0U, 0U, ev.event_id};
        return res;
      }
      if (ri.ctx.has_value() && IsSendKind(ev.kind)) {
        const LinkKey lk{ri.ctx->trace_id_hi, ri.ctx->trace_id_lo, ri.ctx->origin_node_id,
                         ri.ctx->origin_event_id};
        const auto [sit, sinserted] = send_by_link.emplace(lk, raw_idx);
        if (!sinserted) {
          res.verdict = Verdict::kInvalidHistory;
          res.error = Diagnostic{"duplicate_send_link_key",
                                 "multiple SEND events share the same distributed link key", 0U, 0U,
                                 ev.event_id};
          return res;
        }
      }
      items.push_back(std::move(ri));
    }
  }

  // Build directed dependency graph in raw-index space.
  std::vector<std::vector<std::size_t>> adj(items.size());
  std::vector<std::vector<std::size_t>> rev_deps(items.size());
  std::vector<std::size_t> indegree(items.size(), 0U);
  std::vector<bool> raw_is_orphan(items.size(), false);
  std::vector<bool> raw_is_duplicate(items.size(), false);
  std::vector<bool> raw_send_matched(items.size(), false);

  struct RawCrossEdge {
    std::size_t src = 0U;
    std::size_t dst = 0U;
    std::uint64_t tid_hi = 0ULL;
    std::uint64_t tid_lo = 0ULL;
    bool duplicate = false;
  };
  std::vector<RawCrossEdge> raw_cross;

  // 1. Intra-node explicit causal_deps.
  for (std::size_t i = 0U; i < items.size(); ++i) {
    for (EventId dep : items[i].event.causal_deps) {
      const auto pit = local_to_raw.find(NodeEventKey{items[i].node_idx, dep});
      if (pit != local_to_raw.end()) {
        const std::size_t p = pit->second;
        adj[p].push_back(i);
        rev_deps[i].push_back(p);
        ++indegree[i];
      } else {
        // Missing local causal dep => honest gap.
        res.has_gaps = true;
      }
    }
  }

  // 2. Intra-node per-actor program order edges (preserving per-actor order strictly).
  std::map<std::pair<std::size_t, ActorId>, std::vector<std::size_t>> by_node_actor;
  for (std::size_t i = 0U; i < items.size(); ++i) {
    by_node_actor[{items[i].node_idx, items[i].event.actor_id}].push_back(i);
  }
  for (auto& [key, vec] : by_node_actor) {
    (void)key;
    std::sort(vec.begin(), vec.end(), [&](std::size_t a, std::size_t b) {
      const auto& ea = items[a].event;
      const auto& eb = items[b].event;
      if (ea.seq_in_actor != eb.seq_in_actor) {
        return ea.seq_in_actor < eb.seq_in_actor;
      }
      const bool ag = ea.kind == CpgEventKind::kDiscontinuityGap;
      const bool bg = eb.kind == CpgEventKind::kDiscontinuityGap;
      if (ag != bg) {
        return ag;
      }
      return a < b;
    });
    for (std::size_t k = 1U; k < vec.size(); ++k) {
      adj[vec[k - 1U]].push_back(vec[k]);
      ++indegree[vec[k]];
    }
  }

  // 3. Cross-node SEND -> RECV matching by exact (trace_id_hi, trace_id_lo, node, event).
  for (std::size_t i = 0U; i < items.size(); ++i) {
    if (!IsRecvKind(items[i].event.kind) || !items[i].ctx.has_value()) {
      continue;
    }
    const TraceContext& tc = *items[i].ctx;
    const LinkKey lk{tc.trace_id_hi, tc.trace_id_lo, tc.origin_node_id, tc.origin_event_id};
    const auto sit = send_by_link.find(lk);
    if (sit == send_by_link.end()) {
      raw_is_orphan[i] = true;
      res.has_gaps = true;
      ++res.orphaned_recvs;
      continue;
    }
    const std::size_t s_idx = sit->second;
    const std::size_t rc = ++recv_counts[lk];
    const bool is_dup = (rc > 1U);
    if (is_dup) {
      raw_is_duplicate[i] = true;
      ++res.duplicate_deliveries;
    }
    raw_send_matched[s_idx] = true;
    ++res.matched_links;
    adj[s_idx].push_back(i);
    rev_deps[i].push_back(s_idx);
    ++indegree[i];
    raw_cross.push_back(RawCrossEdge{s_idx, i, tc.trace_id_hi, tc.trace_id_lo, is_dup});
  }

  // Deterministic Kahn topological sort with min-priority queue on (hlc_us, hlc_logical, node, id).
  auto make_key = [&](std::size_t idx) -> SortKey {
    std::uint64_t us = 0ULL;
    std::uint16_t log = 0U;
    if (items[idx].ctx.has_value()) {
      us = items[idx].ctx->hlc_ns / 1000ULL;
      log = items[idx].ctx->hlc_logical;
    }
    return SortKey{us, log, items[idx].node_id, items[idx].event.event_id, idx};
  };

  std::priority_queue<SortKey, std::vector<SortKey>, std::greater<SortKey>> pq;
  for (std::size_t i = 0U; i < items.size(); ++i) {
    if (indegree[i] == 0U) {
      pq.push(make_key(i));
    }
  }

  std::vector<std::size_t> topo;
  topo.reserve(items.size());
  while (!pq.empty()) {
    const SortKey cur = pq.top();
    pq.pop();
    topo.push_back(cur.raw_idx);
    for (std::size_t nxt : adj[cur.raw_idx]) {
      if (--indegree[nxt] == 0U) {
        pq.push(make_key(nxt));
      }
    }
  }

  if (topo.size() != items.size()) {
    res.verdict = Verdict::kInvalidHistory;
    res.error =
        Diagnostic{"causal_cycle_detected",
                   "distributed causal graph contains a cycle across nodes/actors", 0U, 0U, 0U};
    return res;
  }

  // Assign dense global EventIds (1..N) and deterministic global actor IDs.
  std::vector<EventId> raw_to_global(items.size(), 0ULL);
  std::map<std::pair<std::uint64_t, ActorId>, ActorId> global_actor_map;
  std::unordered_map<ActorId, std::uint64_t> global_actor_seq;
  ActorId next_global_actor = 1ULL;

  res.events.reserve(items.size());
  res.origins.reserve(items.size());
  for (std::size_t pos = 0U; pos < topo.size(); ++pos) {
    const std::size_t ridx = topo[pos];
    const EventId gid = static_cast<EventId>(pos + 1U);
    raw_to_global[ridx] = gid;
  }

  for (std::size_t pos = 0U; pos < topo.size(); ++pos) {
    const std::size_t ridx = topo[pos];
    const auto& ri = items[ridx];
    const EventId gid = raw_to_global[ridx];

    ActorId g_actor = 0ULL;
    const auto ak = std::make_pair(ri.node_id, ri.event.actor_id);
    const auto ait = global_actor_map.find(ak);
    if (ait == global_actor_map.end()) {
      g_actor = next_global_actor++;
      global_actor_map.emplace(ak, g_actor);
    } else {
      g_actor = ait->second;
    }

    CpgEvent out_ev = ri.event;
    out_ev.event_id = gid;
    out_ev.actor_id = g_actor;
    std::uint64_t& next_seq = global_actor_seq[g_actor];
    if (out_ev.kind == CpgEventKind::kDiscontinuityGap) {
      const std::uint64_t cnt = out_ev.gap.has_value() ? out_ev.gap->dropped_count : 1ULL;
      const std::uint64_t first = next_seq + 1ULL;
      const std::uint64_t last =
          (cnt > 0ULL && first <= std::numeric_limits<std::uint64_t>::max() - (cnt - 1ULL))
              ? (first + cnt - 1ULL)
              : first;
      out_ev.gap =
          CpgGapMetadata{cnt, first, last,
                         out_ev.gap.has_value() ? out_ev.gap->drop_reason : DropReason::kRingFull};
      out_ev.seq_in_actor = last;
      next_seq = last;
    } else {
      out_ev.seq_in_actor = ++next_seq;
    }

    out_ev.causal_deps.clear();
    for (std::size_t dep_raw : rev_deps[ridx]) {
      out_ev.causal_deps.push_back(raw_to_global[dep_raw]);
    }
    std::sort(out_ev.causal_deps.begin(), out_ev.causal_deps.end());
    out_ev.causal_deps.erase(std::unique(out_ev.causal_deps.begin(), out_ev.causal_deps.end()),
                             out_ev.causal_deps.end());
    if (out_ev.causal_deps.size() > options.limits.cpg_limits.max_deps) {
      out_ev.causal_deps.resize(options.limits.cpg_limits.max_deps);
      res.has_gaps = true;
    }

    res.events.push_back(std::move(out_ev));
    res.origins.push_back(StitchedEventOrigin{gid, ri.node_id, ri.service_name, ri.event.event_id,
                                              ri.event.actor_id, ri.event.kind, ri.ctx});
    if (ri.ctx.has_value()) {
      res.trace_contexts.push_back(CpgTraceContextEntry{gid, *ri.ctx});
    }
    if (raw_is_orphan[ridx]) {
      res.orphaned_recv_global_ids.push_back(gid);
    }
    if (raw_is_duplicate[ridx]) {
      res.duplicate_recv_global_ids.push_back(gid);
    }
    if (ri.ctx.has_value() && IsSendKind(ri.event.kind) && !raw_send_matched[ridx]) {
      res.unmatched_send_global_ids.push_back(gid);
      ++res.unmatched_sends;
    }
  }

  for (const auto& rc : raw_cross) {
    res.cross_node_edges.push_back(CrossNodeEdge{raw_to_global[rc.src], items[rc.src].node_id,
                                                 raw_to_global[rc.dst], items[rc.dst].node_id,
                                                 rc.tid_hi, rc.tid_lo, rc.duplicate});
  }
  std::sort(res.cross_node_edges.begin(), res.cross_node_edges.end(),
            [](const CrossNodeEdge& a, const CrossNodeEdge& b) {
              return std::tie(a.src_global_event_id, a.dst_global_event_id) <
                     std::tie(b.src_global_event_id, b.dst_global_event_id);
            });

  // If any cross-node orphan or missing local dependency was encountered (without an
  // existing explicit kDiscontinuityGap event already emitted), append a synthetic
  // kDiscontinuityGap event so downstream MonitorEngine runs never silently certify
  // a partial cluster trace as satisfied.
  if (res.has_gaps) {
    bool already_has_gap_event = false;
    for (const auto& ev : res.events) {
      if (ev.kind == CpgEventKind::kDiscontinuityGap) {
        already_has_gap_event = true;
        break;
      }
    }
    if (!already_has_gap_event) {
      if (res.events.size() < options.limits.max_total_events) {
        const std::uint64_t drop_n =
            res.orphaned_recvs > 0U ? static_cast<std::uint64_t>(res.orphaned_recvs) : 1ULL;
        const ActorId gap_actor = next_global_actor++;
        CpgEvent gap_ev;
        gap_ev.event_id = static_cast<EventId>(res.events.size() + 1U);
        gap_ev.actor_id = gap_actor;
        gap_ev.seq_in_actor = drop_n;
        gap_ev.kind = CpgEventKind::kDiscontinuityGap;
        gap_ev.op_descriptor =
            res.orphaned_recvs > 0U ? "stitch_orphan_gap" : "stitch_missing_segment_gap";
        gap_ev.gap = CpgGapMetadata{drop_n, 1ULL, drop_n, DropReason::kConsumerError};
        const EventId gap_id = gap_ev.event_id;
        res.events.push_back(std::move(gap_ev));
        res.origins.push_back(StitchedEventOrigin{gap_id, 0ULL, "stitcher", 0ULL, 0ULL,
                                                  CpgEventKind::kDiscontinuityGap, std::nullopt});
      } else {
        res.verdict = Verdict::kResourceExhaustion;
        res.error = Diagnostic{"max_total_events_exceeded",
                               "stitched trace full when appending discontinuity gap", 0U, 0U, 0U};
        return res;
      }
    }
  }

  // Compute deterministic RFC 6962 Merkle root over the stitched sequence.
  MerkleBuilder mb;
  for (const auto& ev : res.events) {
    mb.PushEvent(ev);
  }
  res.merkle_root = mb.FinalizeRoot();

  if (options.strict_no_gaps && (res.has_gaps || res.has_truncation || res.orphaned_recvs > 0U)) {
    res.verdict = Verdict::kInvalidHistory;
    res.error =
        Diagnostic{"stitch_has_gaps",
                   "strict_no_gaps rejected stitched trace containing gaps/orphans", 0U, 0U, 0U};
  }
  return res;
}

std::string SerializeStitchSummaryJson(const StitchResult& result) {
  std::string out;
  out.reserve(512U);
  out += "{\"verdict\":\"";
  out += JsonEscapeString(ToString(result.verdict));
  out += "\",\"node_count\":";
  out += std::to_string(result.node_count);
  out += ",\"total_events\":";
  out += std::to_string(result.events.size());
  out += ",\"matched_links\":";
  out += std::to_string(result.matched_links);
  out += ",\"duplicate_deliveries\":";
  out += std::to_string(result.duplicate_deliveries);
  out += ",\"orphaned_recvs\":";
  out += std::to_string(result.orphaned_recvs);
  out += ",\"unmatched_sends\":";
  out += std::to_string(result.unmatched_sends);
  out += ",\"has_gaps\":";
  out += (result.has_gaps ? "true" : "false");
  out += ",\"has_truncation\":";
  out += (result.has_truncation ? "true" : "false");
  out += ",\"merkle_root\":\"";
  out += DigestToHex(result.merkle_root);
  out += "\",\"orphaned_recv_ids\":[";
  for (std::size_t i = 0U; i < result.orphaned_recv_global_ids.size(); ++i) {
    if (i > 0U) {
      out += ",";
    }
    out += "\"" + std::to_string(result.orphaned_recv_global_ids[i]) + "\"";
  }
  out += "],\"duplicate_recv_ids\":[";
  for (std::size_t i = 0U; i < result.duplicate_recv_global_ids.size(); ++i) {
    if (i > 0U) {
      out += ",";
    }
    out += "\"" + std::to_string(result.duplicate_recv_global_ids[i]) + "\"";
  }
  out += "],\"cross_node_edges\":[";
  const std::size_t cap = std::min<std::size_t>(result.cross_node_edges.size(), 256U);
  for (std::size_t i = 0U; i < cap; ++i) {
    const auto& e = result.cross_node_edges[i];
    if (i > 0U) {
      out += ",";
    }
    out += "{\"src\":\"" + std::to_string(e.src_global_event_id) + "\",\"src_node\":\"" +
           std::to_string(e.src_node_id) + "\",\"dst\":\"" + std::to_string(e.dst_global_event_id) +
           "\",\"dst_node\":\"" + std::to_string(e.dst_node_id) +
           "\",\"duplicate\":" + (e.duplicate_delivery ? "true" : "false") + "}";
  }
  out += "],\"cross_node_edges_truncated\":";
  out += (result.cross_node_edges.size() > cap ? "true" : "false");
  out += "}";
  return out;
}

Verdict WriteStitchedRftbFile(const std::filesystem::path& path, const StitchResult& result,
                              bool force_overwrite, Diagnostic& error) {
  CpgStreamWriter writer;
  CpgWriterOptions wopts;
  wopts.header.trace_id = 1ULL;
  wopts.header.created_unix_ns = 0ULL;
  wopts.write_index = true;
  wopts.force_overwrite = force_overwrite;
  Verdict v = writer.OpenFile(path, wopts, error);
  if (v != Verdict::kClean) {
    return v;
  }
  const std::string nc = std::to_string(result.node_count);
  v = writer.WriteMetadataEntry(
      CpgMetadataEntry{"stitched_nodes", std::vector<std::uint8_t>(nc.begin(), nc.end())}, error);
  if (v != Verdict::kClean) {
    return v;
  }
  if (result.has_gaps) {
    v = writer.WriteMetadataEntry(CpgMetadataEntry{"stitch_has_gaps", {'1'}}, error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  for (const auto& ev : result.events) {
    v = writer.WriteEvent(ev, error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  if (!result.trace_contexts.empty()) {
    for (std::size_t off = 0U; off < result.trace_contexts.size();
         off += kMaxTraceCtxChunkEntries) {
      const std::size_t cnt =
          std::min<std::size_t>(kMaxTraceCtxChunkEntries, result.trace_contexts.size() - off);
      std::vector<std::uint8_t> tc_bytes;
      v = EncodeTraceContextTable(
          std::span<const CpgTraceContextEntry>(result.trace_contexts.data() + off, cnt), tc_bytes,
          error);
      if (v != Verdict::kClean) {
        return v;
      }
      v = writer.WriteRawChunk(static_cast<std::uint16_t>(CpgChunkType::kTraceContextTable),
                               kRftbChunkFlagOptional, static_cast<std::uint32_t>(cnt), tc_bytes,
                               error);
      if (v != Verdict::kClean) {
        return v;
      }
    }
  }
  return writer.Finalize(true, error);
}

Verdict IsolatedServiceReplayer::LoadFromFile(const std::filesystem::path& path,
                                              IsolatedServiceReplayer& out, Diagnostic& error,
                                              const CpgLimits& limits) {
  NodeTraceInput node;
  const Verdict v = LoadNodeTraceFile(path, node, limits, error);
  if (v != Verdict::kClean) {
    return v;
  }
  const Verdict lv = LoadFromEvents(node.events, node.trace_contexts, out, error);
  if (lv != Verdict::kClean) {
    return lv;
  }
  out.node_id_ = node.node_id;
  out.service_name_ = node.service_name;
  out.saw_gaps_ = out.saw_gaps_ || node.input_had_gaps || node.input_truncated;
  return Verdict::kClean;
}

Verdict IsolatedServiceReplayer::LoadFromEvents(
    std::span<const CpgEvent> events, std::span<const CpgTraceContextEntry> trace_contexts,
    IsolatedServiceReplayer& out, Diagnostic& error) {
  (void)error;
  out = IsolatedServiceReplayer{};
  std::unordered_map<EventId, TraceContext> ctx_map;
  ctx_map.reserve(trace_contexts.size());
  for (const auto& entry : trace_contexts) {
    ctx_map[entry.event_id] = entry.ctx;
  }

  MerkleBuilder mb;
  std::uint64_t seq = 0ULL;
  for (const auto& ev : events) {
    mb.PushEvent(ev);
    if (ev.kind == CpgEventKind::kDiscontinuityGap) {
      out.saw_gaps_ = true;
    }
    if (IsRecvKind(ev.kind)) {
      ServiceInboundMessage msg;
      msg.sequence_index = seq++;
      msg.local_event_id = ev.event_id;
      msg.actor_id = ev.actor_id;
      msg.op_descriptor = ev.op_descriptor;
      msg.payload_bytes = ev.input_bytes;
      msg.expected_snapshot_bytes = ev.state_snapshot_bytes;
      const auto it = ctx_map.find(ev.event_id);
      if (it != ctx_map.end()) {
        msg.trace_ctx = it->second;
      }
      out.messages_.push_back(std::move(msg));
    }
  }
  out.merkle_root_ = mb.FinalizeRoot();
  return Verdict::kClean;
}

const ServiceInboundMessage* IsolatedServiceReplayer::NextMessage() noexcept {
  if (cursor_ >= messages_.size()) {
    return nullptr;
  }
  return &messages_[cursor_++];
}

}  // namespace replayfold
