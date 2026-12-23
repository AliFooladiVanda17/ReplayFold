#include "replayfold/causal_reduce.hpp"

#include "replayfold/merkle.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace replayfold {
namespace {

struct DigestMapHash {
  std::size_t operator()(const Digest256& d) const noexcept {
    std::uint64_t h = 0ULL;
    std::memcpy(&h, d.data(), sizeof(h));
    return static_cast<std::size_t>(h);
  }
};

struct TraversalWorkspace {
  std::vector<std::uint32_t> stamps;
  std::uint32_t gen = 0U;
  std::vector<std::size_t> queue;

  explicit TraversalWorkspace(std::size_t node_count) : stamps(node_count, 0U) {}

  std::uint32_t NextGenBlock(std::uint32_t count) {
    if (gen > std::numeric_limits<std::uint32_t>::max() - count) {
      std::fill(stamps.begin(), stamps.end(), 0U);
      gen = 0U;
    }
    const std::uint32_t base = gen + 1U;
    gen += count;
    return base;
  }
};

bool HasGapMarker(const CpgEvent& event) noexcept {
  return event.kind == CpgEventKind::kDiscontinuityGap || event.gap.has_value();
}

void ComputeBackwardSliceWithWorkspace(const CausalClosureGraph& graph,
                                       std::span<const std::size_t> seed_indices,
                                       TraversalWorkspace& ws, std::vector<std::size_t>& out) {
  out.clear();
  const std::size_t n = graph.node_count;
  if (n == 0U || seed_indices.empty() || graph.parent_offsets.size() != n + 1U) {
    return;
  }

  const std::uint32_t mark = ws.NextGenBlock(1U);
  ws.queue.clear();
  for (const std::size_t seed : seed_indices) {
    if (seed < n && ws.stamps[seed] != mark) {
      ws.stamps[seed] = mark;
      ws.queue.push_back(seed);
    }
  }

  std::size_t head = 0U;
  while (head < ws.queue.size()) {
    const std::size_t node = ws.queue[head++];
    const std::size_t begin = graph.parent_offsets[node];
    const std::size_t end = graph.parent_offsets[node + 1U];
    for (std::size_t pos = begin; pos < end; ++pos) {
      const std::size_t parent = graph.parents[pos];
      if (parent < n && ws.stamps[parent] != mark) {
        ws.stamps[parent] = mark;
        ws.queue.push_back(parent);
      }
    }
  }

  out.assign(ws.queue.begin(), ws.queue.end());
  std::sort(out.begin(), out.end());
}

void ComputeForwardRemovalWithWorkspace(const CausalClosureGraph& graph,
                                        std::span<const std::size_t> cur_keep,
                                        std::span<const std::size_t> drop_seeds,
                                        TraversalWorkspace& ws, std::vector<std::size_t>& out) {
  out.clear();
  const std::size_t n = graph.node_count;
  if (n == 0U || cur_keep.empty()) {
    return;
  }

  const std::uint32_t keep_mark = ws.NextGenBlock(3U);
  const std::uint32_t drop_mark = keep_mark + 1U;
  const std::uint32_t emit_mark = keep_mark + 2U;

  for (const std::size_t idx : cur_keep) {
    if (idx < n) {
      ws.stamps[idx] = keep_mark;
    }
  }

  ws.queue.clear();
  if (graph.child_offsets.size() == n + 1U) {
    for (const std::size_t seed : drop_seeds) {
      if (seed < n && ws.stamps[seed] == keep_mark) {
        ws.stamps[seed] = drop_mark;
        ws.queue.push_back(seed);
      }
    }

    std::size_t head = 0U;
    while (head < ws.queue.size()) {
      const std::size_t node = ws.queue[head++];
      const std::size_t begin = graph.child_offsets[node];
      const std::size_t end = graph.child_offsets[node + 1U];
      for (std::size_t pos = begin; pos < end; ++pos) {
        const std::size_t child = graph.children[pos];
        if (child < n && ws.stamps[child] == keep_mark) {
          ws.stamps[child] = drop_mark;
          ws.queue.push_back(child);
        }
      }
    }
  } else {
    for (const std::size_t seed : drop_seeds) {
      if (seed < n && ws.stamps[seed] == keep_mark) {
        ws.stamps[seed] = drop_mark;
      }
    }
  }

  out.reserve(cur_keep.size());
  bool need_sort = false;
  for (const std::size_t idx : cur_keep) {
    if (idx < n && ws.stamps[idx] == keep_mark) {
      if (!out.empty() && out.back() > idx) {
        need_sort = true;
      }
      out.push_back(idx);
      ws.stamps[idx] = emit_mark;
    }
  }
  if (need_sort) {
    std::sort(out.begin(), out.end());
  }
}

struct CacheEntry {
  std::vector<std::size_t> indices;
  CausalPredicateResult result;
};

class CandidateCache {
public:
  CandidateCache(std::size_t max_entries, std::size_t max_indices)
      : max_entries_(max_entries), max_indices_(max_indices) {}

  const CausalPredicateResult* Find(const Digest256& digest,
                                    std::span<const std::size_t> sorted_indices) const {
    auto it = buckets_.find(digest);
    if (it == buckets_.end()) {
      return nullptr;
    }
    for (const CacheEntry& entry : it->second) {
      if (entry.indices.size() == sorted_indices.size() &&
          std::equal(entry.indices.begin(), entry.indices.end(), sorted_indices.begin())) {
        return &entry.result;
      }
    }
    return nullptr;
  }

  void Insert(const Digest256& digest, std::span<const std::size_t> sorted_indices,
              const CausalPredicateResult& result) {
    if (max_entries_ == 0U || max_indices_ == 0U) {
      return;
    }
    if (entry_count_ >= max_entries_) {
      return;
    }
    if (sorted_indices.size() > max_indices_ ||
        index_count_ > max_indices_ - sorted_indices.size()) {
      return;
    }
    CacheEntry entry;
    entry.indices.assign(sorted_indices.begin(), sorted_indices.end());
    entry.result = result;
    buckets_[digest].push_back(std::move(entry));
    ++entry_count_;
    index_count_ += sorted_indices.size();
  }

private:
  std::size_t max_entries_ = 0U;
  std::size_t max_indices_ = 0U;
  std::size_t entry_count_ = 0U;
  std::size_t index_count_ = 0U;
  std::unordered_map<Digest256, std::vector<CacheEntry>, DigestMapHash> buckets_;
};

struct HddBlock {
  std::size_t start = 0U;
  std::size_t end = 0U;
  bool has_fault = false;
  std::size_t level = 0U;
  std::size_t node_idx = 0U;
};

void RecordTrial(CausalReduceResult& result, const CausalReduceOptions& options,
                 std::string_view stage, std::size_t candidate_size, bool accepted, bool cache_hit,
                 const CausalPredicateResult& pred) {
  if (result.trials.size() >= options.max_log_entries) {
    result.trials_truncated = true;
    return;
  }
  CausalTrialRecord rec;
  rec.eval_index = result.evals;
  rec.stage = std::string(stage);
  rec.candidate_size = candidate_size;
  rec.accepted = accepted;
  rec.cache_hit = cache_hit;
  rec.verdict = pred.verdict;
  rec.failure_signature = pred.failure_signature;
  result.trials.push_back(std::move(rec));
}

bool MatchesTarget(const CausalPredicateResult& pred, std::string_view target_signature) noexcept {
  return pred.verdict == Verdict::kTargetReproduced && !pred.failure_signature.empty() &&
         !target_signature.empty() && pred.failure_signature == target_signature;
}

void TallyRejectedCandidate(CausalReduceResult& result, const CausalPredicateResult& pred,
                            bool is_baseline) noexcept {
  switch (pred.verdict) {
    case Verdict::kClean:
      ++result.clean_candidates;
      break;
    case Verdict::kDifferentFailure:
      ++result.different_failure_candidates;
      break;
    case Verdict::kInvalidHistory:
      ++result.invalid_candidates;
      break;
    case Verdict::kMalformedInput:
      ++result.malformed_candidates;
      break;
    case Verdict::kResourceExhaustion:
      ++result.resource_exhaustion_candidates;
      break;
    case Verdict::kTargetReproduced:
      if (!is_baseline) {
        ++result.different_failure_candidates;
      }
      break;
    case Verdict::kInternalError:
    case Verdict::kBudgetExhausted:
    case Verdict::kCancelled:
      break;
  }
}

void SetDiagnostic(Diagnostic& error, std::string_view code, std::string_view message) {
  error.code = std::string(code);
  error.message = std::string(message);
  error.line = 0U;
  error.col = 0U;
  error.event_id = 0ULL;
}

}  // namespace

std::string_view ToString(ClosureMode mode) noexcept {
  switch (mode) {
    case ClosureMode::kCausalDepsOnly:
      return "causal_deps_only";
    case ClosureMode::kCausalAndProgramOrder:
      return "causal_and_program_order";
  }
  return "unknown";
}

CausalClosureGraph BuildCausalClosureGraph(std::span<const CpgEvent> events, ClosureMode mode) {
  CausalClosureGraph graph;
  const std::size_t n = events.size();
  graph.node_count = n;
  graph.closure_mode = mode;
  graph.parent_offsets.assign(n + 1U, 0U);
  graph.child_offsets.assign(n + 1U, 0U);
  if (n == 0U) {
    return graph;
  }

  std::unordered_map<EventId, std::size_t> id_to_idx;
  id_to_idx.reserve(n);
  for (std::size_t i = 0U; i < n; ++i) {
    id_to_idx.emplace(events[i].event_id, i);
  }

  std::vector<std::pair<std::size_t, std::size_t>> raw_edges;
  for (std::size_t dst = 0U; dst < n; ++dst) {
    for (const EventId dep_id : events[dst].causal_deps) {
      auto it = id_to_idx.find(dep_id);
      if (it == id_to_idx.end()) {
        ++graph.missing_dep_count;
        continue;
      }
      const std::size_t src = it->second;
      if (src != dst) {
        raw_edges.emplace_back(src, dst);
      }
    }
  }

  if (mode == ClosureMode::kCausalAndProgramOrder) {
    std::unordered_map<ActorId, std::vector<std::size_t>> actor_events;
    for (std::size_t i = 0U; i < n; ++i) {
      actor_events[events[i].actor_id].push_back(i);
    }
    for (auto& [aid, indices] : actor_events) {
      (void)aid;
      std::sort(indices.begin(), indices.end(), [&](std::size_t a, std::size_t b) {
        if (events[a].seq_in_actor != events[b].seq_in_actor) {
          return events[a].seq_in_actor < events[b].seq_in_actor;
        }
        const bool ag = events[a].kind == CpgEventKind::kDiscontinuityGap;
        const bool bg = events[b].kind == CpgEventKind::kDiscontinuityGap;
        if (ag != bg) {
          return ag;
        }
        return a < b;
      });
      for (std::size_t pos = 1U; pos < indices.size(); ++pos) {
        const std::size_t src = indices[pos - 1U];
        const std::size_t dst = indices[pos];
        if (src != dst) {
          raw_edges.emplace_back(src, dst);
        }
      }
    }
  }

  if (raw_edges.empty()) {
    return graph;
  }

  // Build parent CSR, then sort/deduplicate each node's parent list in place.
  for (const auto& [src, dst] : raw_edges) {
    (void)src;
    ++graph.parent_offsets[dst + 1U];
  }
  for (std::size_t i = 0U; i < n; ++i) {
    graph.parent_offsets[i + 1U] += graph.parent_offsets[i];
  }

  graph.parents.assign(raw_edges.size(), 0U);
  std::vector<std::size_t> cursor = graph.parent_offsets;
  for (const auto& [src, dst] : raw_edges) {
    graph.parents[cursor[dst]++] = src;
  }

  std::size_t write_pos = 0U;
  std::size_t row_start = 0U;
  for (std::size_t dst = 0U; dst < n; ++dst) {
    const std::size_t row_end = graph.parent_offsets[dst + 1U];
    graph.parent_offsets[dst] = write_pos;
    if (row_start < row_end) {
      const auto begin_it = graph.parents.begin() + static_cast<std::ptrdiff_t>(row_start);
      const auto end_it = graph.parents.begin() + static_cast<std::ptrdiff_t>(row_end);
      std::sort(begin_it, end_it);
      std::size_t prev = graph.parents[row_start];
      graph.parents[write_pos++] = prev;
      for (std::size_t pos = row_start + 1U; pos < row_end; ++pos) {
        if (graph.parents[pos] != prev) {
          prev = graph.parents[pos];
          graph.parents[write_pos++] = prev;
        }
      }
    }
    row_start = row_end;
  }
  graph.parent_offsets[n] = write_pos;
  graph.parents.resize(write_pos);

  // Build duplicate-free ascending child CSR directly from deduplicated parents.
  for (const std::size_t src : graph.parents) {
    ++graph.child_offsets[src + 1U];
  }
  for (std::size_t i = 0U; i < n; ++i) {
    graph.child_offsets[i + 1U] += graph.child_offsets[i];
  }
  graph.children.assign(graph.parents.size(), 0U);
  cursor = graph.child_offsets;
  for (std::size_t dst = 0U; dst < n; ++dst) {
    for (std::size_t pos = graph.parent_offsets[dst]; pos < graph.parent_offsets[dst + 1U]; ++pos) {
      const std::size_t src = graph.parents[pos];
      graph.children[cursor[src]++] = dst;
    }
  }

  return graph;
}

std::vector<std::size_t> ComputeBackwardCausalSlice(const CausalClosureGraph& graph,
                                                    std::span<const std::size_t> seed_indices) {
  TraversalWorkspace ws(graph.node_count);
  std::vector<std::size_t> out;
  ComputeBackwardSliceWithWorkspace(graph, seed_indices, ws, out);
  return out;
}

std::vector<std::size_t> ComputeForwardDependentRemoval(const CausalClosureGraph& graph,
                                                        std::span<const std::size_t> cur_keep,
                                                        std::span<const std::size_t> drop_seeds) {
  TraversalWorkspace ws(graph.node_count);
  std::vector<std::size_t> out;
  ComputeForwardRemovalWithWorkspace(graph, cur_keep, drop_seeds, ws, out);
  return out;
}

CausalReduceResult ReduceCausalTraceIndices(std::span<const CpgEvent> events,
                                            const CausalIndexPredicate& predicate,
                                            const CausalReduceOptions& options) {
  CausalReduceResult result;
  if (!predicate) {
    result.verdict = Verdict::kInternalError;
    SetDiagnostic(result.error, "null_predicate", "causal reducer predicate is null");
    return result;
  }

  if (events.size() > options.max_events) {
    result.verdict = Verdict::kResourceExhaustion;
    SetDiagnostic(result.error, "max_events_exceeded", "event count exceeds options.max_events");
    return result;
  }

  if (events.empty()) {
    result.verdict = Verdict::kClean;
    SetDiagnostic(result.error, "empty_trace", "input trace is empty");
    result.frontier_one_minimal = true;
    result.causal_one_minimal = true;
    return result;
  }

  const std::size_t n = events.size();
  for (const CpgEvent& event : events) {
    if (HasGapMarker(event)) {
      result.input_had_gaps = true;
      break;
    }
  }

  const CausalClosureGraph graph = BuildCausalClosureGraph(events, options.closure_mode);
  result.missing_dep_count = graph.missing_dep_count;

  const CpgDagValidationResult dag = ValidateCpgDag(events, options.cpg_limits);
  result.baseline_dag_valid = (dag.verdict == Verdict::kClean);
  result.provenance_incomplete =
      result.input_had_gaps || !result.baseline_dag_valid || (result.missing_dep_count > 0U);
  if (!result.baseline_dag_valid && !options.allow_invalid_baseline) {
    result.verdict = dag.verdict;
    result.error = dag.error;
    return result;
  }

  std::unordered_map<EventId, std::size_t> id_to_idx;
  id_to_idx.reserve(n);
  for (std::size_t i = 0U; i < n; ++i) {
    id_to_idx.emplace(events[i].event_id, i);
  }

  std::vector<std::size_t> cur_keep(n);
  for (std::size_t i = 0U; i < n; ++i) {
    cur_keep[i] = i;
  }

  CandidateCache cache(options.max_cache_entries, options.max_cache_indices);
  TraversalWorkspace ws(n);
  std::vector<std::size_t> candidate;
  std::vector<std::size_t> drop_seeds;

  auto finalize_metadata = [&]() {
    result.retained_indices = cur_keep;
    result.retained_has_gaps = false;
    for (const std::size_t idx : cur_keep) {
      if (HasGapMarker(events[idx])) {
        result.retained_has_gaps = true;
        break;
      }
    }
    result.provenance_incomplete =
        result.input_had_gaps || !result.baseline_dag_valid || (result.missing_dep_count > 0U);
    result.cold_replay_verified = false;
  };

  auto evaluate = [&](std::string_view stage, std::span<const std::size_t> cand, bool is_baseline,
                      bool skip_if_cached, bool& out_accepted, bool& out_cache_hit,
                      CausalPredicateResult& out_pred) -> bool {
    out_accepted = false;
    out_cache_hit = false;

    if (options.is_cancelled && options.is_cancelled()) {
      result.verdict = Verdict::kCancelled;
      SetDiagnostic(result.error, "cancelled", "causal reduction cancelled");
      return false;
    }

    const Digest256 key = HashCandidateSet(cand);
    if (const CausalPredicateResult* cached = cache.Find(key, cand); cached != nullptr) {
      ++result.cache_hits;
      out_cache_hit = true;
      out_pred = *cached;
      out_accepted = !is_baseline && MatchesTarget(out_pred, result.target_signature);
      if (!skip_if_cached) {
        RecordTrial(result, options, stage, cand.size(), out_accepted, true, out_pred);
      }
      return true;
    }

    if (result.evals >= options.eval_budget) {
      result.verdict = Verdict::kBudgetExhausted;
      SetDiagnostic(result.error, "eval_budget_exhausted",
                    "causal reduction exhausted options.eval_budget");
      return false;
    }

    out_pred = predicate(cand);
    ++result.evals;

    if (out_pred.verdict == Verdict::kInternalError) {
      RecordTrial(result, options, stage, cand.size(), false, false, out_pred);
      result.verdict = Verdict::kInternalError;
      SetDiagnostic(
          result.error, "predicate_internal_error",
          out_pred.reason.empty() ? "predicate returned internal error" : out_pred.reason);
      return false;
    }
    if (out_pred.verdict == Verdict::kCancelled) {
      RecordTrial(result, options, stage, cand.size(), false, false, out_pred);
      result.verdict = Verdict::kCancelled;
      SetDiagnostic(result.error, "cancelled",
                    out_pred.reason.empty() ? "predicate reported cancellation" : out_pred.reason);
      return false;
    }
    if (out_pred.verdict == Verdict::kBudgetExhausted) {
      RecordTrial(result, options, stage, cand.size(), false, false, out_pred);
      result.verdict = Verdict::kBudgetExhausted;
      SetDiagnostic(
          result.error, "predicate_budget_exhausted",
          out_pred.reason.empty() ? "predicate reported budget exhaustion" : out_pred.reason);
      return false;
    }

    out_accepted = is_baseline ? (out_pred.verdict == Verdict::kTargetReproduced &&
                                  !out_pred.failure_signature.empty())
                               : MatchesTarget(out_pred, result.target_signature);
    if (!out_accepted) {
      TallyRejectedCandidate(result, out_pred, is_baseline);
    }

    cache.Insert(key, cand, out_pred);
    RecordTrial(result, options, stage, cand.size(), out_accepted, false, out_pred);
    return true;
  };

  // Stage 1: Baseline evaluation.
  {
    bool accepted = false;
    bool cache_hit = false;
    CausalPredicateResult baseline_pred;
    if (!evaluate("baseline", cur_keep, true, false, accepted, cache_hit, baseline_pred)) {
      finalize_metadata();
      return result;
    }
    if (!accepted) {
      if (baseline_pred.verdict == Verdict::kTargetReproduced) {
        result.verdict = Verdict::kInvalidHistory;
        SetDiagnostic(result.error, "baseline_not_reproduced",
                      "baseline returned kTargetReproduced with empty failure_signature");
      } else {
        result.verdict = baseline_pred.verdict;
        SetDiagnostic(result.error, "baseline_not_reproduced",
                      baseline_pred.reason.empty() ? "baseline did not reproduce target failure"
                                                   : baseline_pred.reason);
      }
      cur_keep.clear();
      finalize_metadata();
      return result;
    }
    result.verdict = Verdict::kTargetReproduced;
    result.target_signature = baseline_pred.failure_signature;
    result.target_trigger_event_id = (options.trigger_event_id_override != 0ULL)
                                         ? options.trigger_event_id_override
                                         : baseline_pred.trigger_event_id;
  }

  // Stage 2: Trigger-anchored backward causal slice.
  if (result.target_trigger_event_id != 0ULL) {
    auto it = id_to_idx.find(result.target_trigger_event_id);
    if (it != id_to_idx.end()) {
      const std::array<std::size_t, 1> seed = {it->second};
      ComputeBackwardSliceWithWorkspace(graph, seed, ws, candidate);
      if (!candidate.empty() && candidate.size() < cur_keep.size()) {
        bool accepted = false;
        bool cache_hit = false;
        CausalPredicateResult slice_pred;
        if (!evaluate("causal_slice", candidate, false, false, accepted, cache_hit, slice_pred)) {
          finalize_metadata();
          return result;
        }
        if (accepted) {
          result.slice_removed = cur_keep.size() - candidate.size();
          cur_keep = candidate;
        } else {
          result.slice_fallback = true;
        }
      }
    }
  }

  // Stage 3: Hierarchical folded-block ddmin (HDD).
  const std::size_t min_block = std::max<std::size_t>(1U, options.min_hdd_block);
  bool used_folded_hint = false;

  if (options.folded_hint != nullptr &&
      options.folded_hint->EventCount() == static_cast<std::uint64_t>(n) && cur_keep.size() > 1U) {
    const FoldedTrace& hint = *options.folded_hint;
    const std::size_t leaf_count = hint.LeafCount();
    std::vector<std::vector<HddBlock>> levels;
    bool valid_hint = (leaf_count > 0U && leaf_count <= n);

    if (valid_hint) {
      std::vector<HddBlock> leaves;
      leaves.reserve(leaf_count);
      std::uint64_t expected_start = 0ULL;
      for (std::size_t li = 0U; li < leaf_count; ++li) {
        const FoldBlockSummary& ls = hint.LeafSummary(li);
        if (ls.start_pos != expected_start || ls.event_count == 0ULL ||
            ls.event_count > static_cast<std::uint64_t>(n) - expected_start) {
          valid_hint = false;
          break;
        }
        const std::size_t start = static_cast<std::size_t>(ls.start_pos);
        const std::size_t end = start + static_cast<std::size_t>(ls.event_count);
        leaves.push_back(HddBlock{start, end, ls.has_fault, 0U, li});
        expected_start += ls.event_count;
      }
      if (expected_start != static_cast<std::uint64_t>(n)) {
        valid_hint = false;
      }

      if (valid_hint) {
        used_folded_hint = true;
        levels.push_back(std::move(leaves));
        while (levels.back().size() > 1U) {
          const std::vector<HddBlock>& prev = levels.back();
          const std::size_t next_level_idx = levels.size();
          std::vector<HddBlock> next;
          next.reserve((prev.size() / 2U) + (prev.size() & 1U));
          for (std::size_t i = 0U; i < prev.size(); i += 2U) {
            if (i + 1U < prev.size()) {
              next.push_back(HddBlock{prev[i].start, prev[i + 1U].end,
                                      prev[i].has_fault || prev[i + 1U].has_fault, next_level_idx,
                                      i / 2U});
            } else {
              next.push_back(
                  HddBlock{prev[i].start, prev[i].end, prev[i].has_fault, next_level_idx, i / 2U});
            }
          }
          levels.push_back(std::move(next));
        }

        std::vector<HddBlock> frontier_blocks = levels.back();
        while (!frontier_blocks.empty() && cur_keep.size() > 1U) {
          // Prioritize fault-free blocks first purely as a verified ordering heuristic.
          std::sort(frontier_blocks.begin(), frontier_blocks.end(),
                    [](const HddBlock& a, const HddBlock& b) {
                      if (a.has_fault != b.has_fault) {
                        return !a.has_fault;
                      }
                      return a.start > b.start;
                    });

          std::vector<HddBlock> next_blocks;
          for (const HddBlock& blk : frontier_blocks) {
            if (cur_keep.size() <= 1U) {
              break;
            }
            const auto lo = std::lower_bound(cur_keep.begin(), cur_keep.end(), blk.start);
            const auto hi = std::lower_bound(lo, cur_keep.end(), blk.end);
            const std::size_t overlap_count = static_cast<std::size_t>(hi - lo);
            if (overlap_count == 0U || overlap_count < min_block) {
              continue;
            }

            bool accepted = false;
            if (overlap_count < cur_keep.size()) {
              drop_seeds.assign(lo, hi);
              ComputeForwardRemovalWithWorkspace(graph, cur_keep, drop_seeds, ws, candidate);
              if (!candidate.empty() && candidate.size() < cur_keep.size()) {
                bool cache_hit = false;
                CausalPredicateResult hdd_pred;
                if (!evaluate("hdd", candidate, false, false, accepted, cache_hit, hdd_pred)) {
                  finalize_metadata();
                  return result;
                }
                if (accepted) {
                  result.hdd_removed += (cur_keep.size() - candidate.size());
                  cur_keep = candidate;
                }
              }
            }

            if (!accepted && cur_keep.size() > 1U) {
              if (blk.level > 0U) {
                const std::vector<HddBlock>& children = levels[blk.level - 1U];
                const std::size_t left_idx = blk.node_idx * 2U;
                const std::size_t right_idx = left_idx + 1U;
                if (left_idx < children.size()) {
                  next_blocks.push_back(children[left_idx]);
                }
                if (right_idx < children.size()) {
                  next_blocks.push_back(children[right_idx]);
                }
              } else if (blk.end - blk.start >= 2U) {
                const std::size_t mid = blk.start + ((blk.end - blk.start) / 2U);
                if (mid - blk.start >= min_block) {
                  next_blocks.push_back(HddBlock{blk.start, mid, blk.has_fault, 0U, 0U});
                }
                if (blk.end - mid >= min_block) {
                  next_blocks.push_back(HddBlock{mid, blk.end, blk.has_fault, 0U, 0U});
                }
              }
            }
          }
          frontier_blocks = std::move(next_blocks);
        }
      }
    }
  }

  if (!used_folded_hint && cur_keep.size() > 1U) {
    std::size_t block_size = std::bit_floor(cur_keep.size() - 1U);
    while (block_size >= min_block && cur_keep.size() > 1U) {
      std::vector<std::vector<std::size_t>> chunks;
      for (std::size_t pos = 0U; pos < cur_keep.size(); pos += block_size) {
        const std::size_t end = std::min(pos + block_size, cur_keep.size());
        chunks.emplace_back(cur_keep.begin() + static_cast<std::ptrdiff_t>(pos),
                            cur_keep.begin() + static_cast<std::ptrdiff_t>(end));
      }
      for (std::size_t c = chunks.size(); c > 0U; --c) {
        if (cur_keep.size() <= 1U) {
          break;
        }
        ComputeForwardRemovalWithWorkspace(graph, cur_keep, chunks[c - 1U], ws, candidate);
        if (candidate.empty() || candidate.size() == cur_keep.size()) {
          continue;
        }
        bool accepted = false;
        bool cache_hit = false;
        CausalPredicateResult hdd_pred;
        if (!evaluate("hdd", candidate, false, false, accepted, cache_hit, hdd_pred)) {
          finalize_metadata();
          return result;
        }
        if (accepted) {
          result.hdd_removed += (cur_keep.size() - candidate.size());
          cur_keep = candidate;
        }
      }
      block_size >>= 1U;
    }
  }

  // Stage 4: Event-level complement-first Zeller ddmin with forward closure.
  std::size_t granularity = 2U;
  while (cur_keep.size() >= 2U) {
    const std::size_t m = cur_keep.size();
    if (granularity > m) {
      granularity = m;
    }
    const std::size_t base = m / granularity;
    const std::size_t rem = m % granularity;
    bool reduced = false;

    for (std::size_t c = granularity; c > 0U; --c) {
      const std::size_t k = c - 1U;
      const std::size_t start = (k * base) + std::min(k, rem);
      const std::size_t len = base + (k < rem ? 1U : 0U);
      const std::span<const std::size_t> chunk(cur_keep.data() + start, len);

      ComputeForwardRemovalWithWorkspace(graph, cur_keep, chunk, ws, candidate);
      if (candidate.empty() || candidate.size() == cur_keep.size()) {
        continue;
      }

      bool accepted = false;
      bool cache_hit = false;
      CausalPredicateResult ddmin_pred;
      if (!evaluate("ddmin", candidate, false, true, accepted, cache_hit, ddmin_pred)) {
        finalize_metadata();
        return result;
      }
      if (cache_hit) {
        continue;
      }
      if (accepted) {
        result.ddmin_removed += (cur_keep.size() - candidate.size());
        cur_keep = candidate;
        granularity = std::max<std::size_t>(granularity - 1U, 2U);
        reduced = true;
        break;
      }
    }

    if (!reduced) {
      if (granularity >= m) {
        break;
      }
      granularity = (granularity > m / 2U) ? m : (granularity * 2U);
    }
  }

  // Stage 5: Exact causal 1-minimality verification pass (frontier events first, then interior).
  std::vector<std::size_t> frontier;
  std::vector<std::size_t> interior;
  while (true) {
    if (cur_keep.empty()) {
      result.frontier_one_minimal = true;
      result.causal_one_minimal = true;
      break;
    }

    result.frontier_one_minimal = false;
    result.causal_one_minimal = false;
    frontier.clear();
    interior.clear();

    const std::uint32_t keep_mark = ws.NextGenBlock(1U);
    for (const std::size_t idx : cur_keep) {
      ws.stamps[idx] = keep_mark;
    }
    for (std::size_t i = cur_keep.size(); i > 0U; --i) {
      const std::size_t u = cur_keep[i - 1U];
      bool has_kept_child = false;
      const std::size_t begin = graph.child_offsets[u];
      const std::size_t end = graph.child_offsets[u + 1U];
      for (std::size_t pos = begin; pos < end; ++pos) {
        const std::size_t child = graph.children[pos];
        if (child < n && ws.stamps[child] == keep_mark) {
          has_kept_child = true;
          break;
        }
      }
      if (has_kept_child) {
        interior.push_back(u);
      } else {
        frontier.push_back(u);
      }
    }

    bool deleted = false;
    for (const std::size_t ev_idx : frontier) {
      const std::array<std::size_t, 1> drop_one = {ev_idx};
      ComputeForwardRemovalWithWorkspace(graph, cur_keep, drop_one, ws, candidate);
      if (candidate.empty()) {
        continue;
      }
      bool accepted = false;
      bool cache_hit = false;
      CausalPredicateResult verify_pred;
      if (!evaluate("verify_frontier", candidate, false, false, accepted, cache_hit, verify_pred)) {
        finalize_metadata();
        return result;
      }
      ++result.frontier_events_checked;
      if (accepted) {
        result.ddmin_removed += (cur_keep.size() - candidate.size());
        cur_keep = candidate;
        deleted = true;
        break;
      }
    }
    if (deleted) {
      continue;
    }
    result.frontier_one_minimal = true;

    for (const std::size_t ev_idx : interior) {
      const std::array<std::size_t, 1> drop_one = {ev_idx};
      ComputeForwardRemovalWithWorkspace(graph, cur_keep, drop_one, ws, candidate);
      if (candidate.empty()) {
        continue;
      }
      bool accepted = false;
      bool cache_hit = false;
      CausalPredicateResult verify_pred;
      if (!evaluate("verify_interior", candidate, false, false, accepted, cache_hit, verify_pred)) {
        finalize_metadata();
        return result;
      }
      ++result.interior_events_checked;
      if (accepted) {
        result.ddmin_removed += (cur_keep.size() - candidate.size());
        cur_keep = candidate;
        result.frontier_one_minimal = false;
        deleted = true;
        break;
      }
    }
    if (deleted) {
      continue;
    }

    result.causal_one_minimal = true;
    break;
  }

  finalize_metadata();
  return result;
}

CausalReduceResult ReduceCausalTrace(std::span<const CpgEvent> events,
                                     const CausalPredicate& predicate,
                                     const CausalReduceOptions& options) {
  if (!predicate) {
    CausalReduceResult result;
    result.verdict = Verdict::kInternalError;
    SetDiagnostic(result.error, "null_predicate", "causal reducer predicate is null");
    return result;
  }

  std::vector<CpgEvent> buffer;
  CausalIndexPredicate idx_pred = [&](std::span<const std::size_t> kept_indices) {
    buffer.clear();
    if (buffer.capacity() < kept_indices.size()) {
      buffer.reserve(kept_indices.size());
    }
    for (const std::size_t idx : kept_indices) {
      buffer.push_back(events[idx]);
    }
    return predicate(buffer);
  };

  CausalReduceResult result = ReduceCausalTraceIndices(events, idx_pred, options);
  result.retained_events.clear();
  result.retained_events.reserve(result.retained_indices.size());
  for (const std::size_t idx : result.retained_indices) {
    if (idx < events.size()) {
      result.retained_events.push_back(events[idx]);
    }
  }
  return result;
}

}  // namespace replayfold
