#include "replayfold/chaos_explore.hpp"

#include "replayfold/causal_reduce.hpp"
#include "replayfold/rfspec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace replayfold {
namespace {

constexpr std::size_t kMaxExploreTrials = 10000U;
constexpr std::size_t kMaxExploreOpsPerTrial = 4096U;
constexpr std::uint32_t kMaxPreemptionDepth = 16U;

// Deterministic SplitMix64 PRNG (zero ambient randomness, identical across OS/compilers).
struct SplitMix64 {
  std::uint64_t state = 0ULL;
  explicit SplitMix64(std::uint64_t seed) noexcept : state(seed) {}

  std::uint64_t NextU64() noexcept {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  std::uint32_t NextBounded(std::uint32_t bound) noexcept {
    if (bound <= 1U) {
      return 0U;
    }
    const std::uint64_t threshold = (0ULL - static_cast<std::uint64_t>(bound)) % bound;
    for (;;) {
      const std::uint64_t r = NextU64();
      if (r >= threshold) {
        return static_cast<std::uint32_t>(r % bound);
      }
    }
  }
};

std::uint64_t Fnv1aUpdate(std::uint64_t h, std::string_view sv) noexcept {
  for (const char ch_raw : sv) {
    const unsigned char ch = static_cast<unsigned char>(ch_raw);
    h ^= static_cast<std::uint64_t>(ch);
    h *= 1099511628211ULL;
  }
  return h;
}

std::string HashU64Hex(std::uint64_t v) {
  std::ostringstream os;
  os << std::hex << std::setfill('0') << std::setw(16) << v;
  return os.str();
}

std::vector<std::uint8_t> BytesOf(std::string_view s) {
  return std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                   reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
}

std::string JsonEsc(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch_raw : s) {
    const unsigned char ch = static_cast<unsigned char>(ch_raw);
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (ch < 0x20U) {
          static constexpr char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(ch >> 4U) & 0x0FU]);
          out.push_back(kHex[ch & 0x0FU]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
    }
  }
  return out;
}

void AppendEvent(std::vector<CpgEvent>& evs, std::map<ActorId, std::uint64_t>& actor_seq,
                 EventId& next_id, ActorId actor, CpgEventKind kind, std::string_view op,
                 const std::vector<EventId>& deps, std::string_view input_json,
                 std::string_view state_json, std::uint64_t& state_hash) {
  CpgEvent ev;
  ev.event_id = next_id++;
  ev.actor_id = actor;
  ev.seq_in_actor = ++actor_seq[actor];
  ev.kind = kind;
  ev.op_descriptor = std::string(op);
  ev.causal_deps = deps;
  if (!input_json.empty()) {
    ev.input_bytes = BytesOf(input_json);
  }
  if (!state_json.empty()) {
    ev.event_flags |= kCpgFlagHasStateSnapshot;
    ev.state_snapshot_bytes = BytesOf(state_json);
    state_hash = Fnv1aUpdate(state_hash, op);
    state_hash = Fnv1aUpdate(state_hash, "|");
    state_hash = Fnv1aUpdate(state_hash, state_json);
    state_hash = Fnv1aUpdate(state_hash, ";");
  }
  evs.push_back(std::move(ev));
}

void AppendGap(std::vector<CpgEvent>& evs, std::map<ActorId, std::uint64_t>& actor_seq,
               EventId& next_id, ActorId actor, DropReason reason, std::string_view label) {
  CpgEvent ev;
  ev.event_id = next_id++;
  ev.actor_id = actor;
  const std::uint64_t s = ++actor_seq[actor];
  ev.seq_in_actor = s;
  ev.kind = CpgEventKind::kDiscontinuityGap;
  ev.op_descriptor = std::string(label);
  ev.gap = CpgGapMetadata{1ULL, s, s, reason};
  evs.push_back(std::move(ev));
}

std::string BoundedQueueStateJson(std::int64_t size, std::int64_t cap, std::int64_t enq,
                                  std::int64_t deq) {
  return "{\"size\":" + std::to_string(size) + ",\"cap\":" + std::to_string(cap) +
         ",\"enqueued\":" + std::to_string(enq) + ",\"dequeued\":" + std::to_string(deq) + "}";
}

void BuildBoundedQueueTrial(const ChaosExploreConfig& cfg, std::uint64_t seed,
                            std::vector<CpgEvent>& out_evs, std::string& out_digest) {
  out_evs.clear();
  SplitMix64 rng(seed ^ 0xB00DEDC0FFEE1234ULL);
  std::map<ActorId, std::uint64_t> actor_seq;
  EventId next_id = 1ULL;
  std::uint64_t sh = 14695981039346656037ULL;

  // PCT-inspired thread priorities + preemption switch points.
  constexpr std::size_t kActors = 3U;
  std::array<std::uint32_t, kActors> prio = {0U, 1U, 2U};
  for (std::size_t i = kActors - 1U; i > 0U; --i) {
    const std::size_t j = rng.NextBounded(static_cast<std::uint32_t>(i + 1U));
    std::swap(prio[i], prio[j]);
  }
  const std::uint32_t d = std::min(cfg.preemption_depth, kMaxPreemptionDepth);
  std::vector<std::size_t> switch_points;
  for (std::uint32_t k = 0U; k < d; ++k) {
    if (cfg.ops_per_trial > 2U) {
      switch_points.push_back(1U + rng.NextBounded(static_cast<std::uint32_t>(cfg.ops_per_trial)));
    }
  }
  std::sort(switch_points.begin(), switch_points.end());

  const std::int64_t cap = 4;
  std::int64_t size = 0;
  std::int64_t enq = 0;
  std::int64_t deq = 0;
  bool race_window_open = false;
  std::uint64_t last_cp_id = 0ULL;
  std::size_t next_sw = 0U;

  AppendEvent(out_evs, actor_seq, next_id, 1ULL, CpgEventKind::kCheckpoint, "init", {}, "",
              BoundedQueueStateJson(size, cap, enq, deq), sh);
  last_cp_id = out_evs.back().event_id;

  const std::size_t ops =
      std::max<std::size_t>(1U, std::min(cfg.ops_per_trial, kMaxExploreOpsPerTrial));
  for (std::size_t step = 0U; step < ops; ++step) {
    while (next_sw < switch_points.size() && switch_points[next_sw] == step) {
      // Lower the highest-priority thread to emulate a PCT preemption switch.
      std::size_t hi = 0U;
      for (std::size_t a = 1U; a < kActors; ++a) {
        if (prio[a] > prio[hi]) {
          hi = a;
        }
      }
      prio[hi] = 0U;
      for (std::size_t a = 0U; a < kActors; ++a) {
        if (a != hi) {
          ++prio[a];
        }
      }
      race_window_open = true;
      ++next_sw;
    }

    // Pick highest-priority actor (with bounded reorder jitter).
    std::size_t chosen = 0U;
    if (rng.NextBounded(100U) < cfg.reorder_pct) {
      chosen = rng.NextBounded(static_cast<std::uint32_t>(kActors));
      race_window_open = true;
    } else {
      for (std::size_t a = 1U; a < kActors; ++a) {
        if (prio[a] > prio[chosen]) {
          chosen = a;
        }
      }
    }
    const ActorId actor = static_cast<ActorId>(chosen + 1ULL);

    if (rng.NextBounded(100U) < cfg.drop_pct && step > 1U) {
      AppendGap(out_evs, actor_seq, next_id, 0xFFFFFF0000000003ULL, DropReason::kConsumerError,
                "chaos_drop");
      continue;
    }

    const bool do_enq = (size == 0) || (size < cap && rng.NextBounded(2U) == 0U);
    std::uint32_t skew = 0U;
    if (cfg.skew_pct > 0U && cfg.max_skew_ms > 0U && rng.NextBounded(100U) < cfg.skew_pct) {
      skew = 1U + rng.NextBounded(cfg.max_skew_ms);
    }

    if (do_enq) {
      ++enq;
      // Realistic concurrency bug: under a preemption switch or reorder at near-full capacity
      // (size >= 3), a stale cached count causes a double-increment overflow past cap.
      const bool hit_bug =
          cfg.inject_bug && race_window_open && (size >= cap - 1) && (chosen == 2U);
      if (hit_bug) {
        size += 2;
      } else {
        size += 1;
      }
      const std::string in = "{\"item\":" + std::to_string(enq) +
                             (skew > 0U ? (",\"skew_ms\":" + std::to_string(skew)) : "") + "}";
      std::vector<EventId> deps;
      if (last_cp_id != 0ULL) {
        deps.push_back(last_cp_id);
      }
      AppendEvent(out_evs, actor_seq, next_id, actor, CpgEventKind::kOp, "enqueue", deps, in,
                  BoundedQueueStateJson(size, cap, enq, deq), sh);
      last_cp_id = out_evs.back().event_id;
      race_window_open = false;

      if (rng.NextBounded(100U) < cfg.dup_pct && size < cap) {
        ++enq;
        ++size;
        const std::string dup_in = "{\"item\":" + std::to_string(enq) + ",\"dup\":true}";
        AppendEvent(out_evs, actor_seq, next_id, actor, CpgEventKind::kOp, "enqueue", {last_cp_id},
                    dup_in, BoundedQueueStateJson(size, cap, enq, deq), sh);
        last_cp_id = out_evs.back().event_id;
      }
    } else if (size > 0) {
      ++deq;
      --size;
      const std::string in =
          skew > 0U ? ("{\"skew_ms\":" + std::to_string(skew) + "}") : std::string("{}");
      std::vector<EventId> deps;
      if (last_cp_id != 0ULL) {
        deps.push_back(last_cp_id);
      }
      AppendEvent(out_evs, actor_seq, next_id, actor, CpgEventKind::kOp, "dequeue", deps, in,
                  BoundedQueueStateJson(size, cap, enq, deq), sh);
      last_cp_id = out_evs.back().event_id;
    }
  }
  out_digest = HashU64Hex(sh);
}

std::string ExchangeStateJson(std::int64_t pos, std::int64_t ordered, std::int64_t filled,
                              std::uint32_t lat_us) {
  return "{\"position\":" + std::to_string(pos) + ",\"ordered_qty\":" + std::to_string(ordered) +
         ",\"filled_qty\":" + std::to_string(filled) + ",\"lat_us\":" + std::to_string(lat_us) +
         "}";
}

void BuildDistributedExchangeTrial(const ChaosExploreConfig& cfg, std::uint64_t seed,
                                   std::vector<CpgEvent>& out_evs, std::string& out_digest) {
  out_evs.clear();
  SplitMix64 rng(seed ^ 0xE7C8A6E123456789ULL);
  std::map<ActorId, std::uint64_t> actor_seq;
  EventId next_id = 1ULL;
  std::uint64_t sh = 14695981039346656037ULL;

  constexpr ActorId kGw = 1001ULL;
  constexpr ActorId kHub = 1002ULL;
  constexpr ActorId kMatch = 1003ULL;
  constexpr ActorId kRisk = 1004ULL;

  std::int64_t ordered = 0;
  std::int64_t filled = 0;
  std::int64_t pos = 0;
  const std::size_t orders =
      std::max<std::size_t>(1U, std::min(cfg.ops_per_trial / 4U + 1U, kMaxExploreOpsPerTrial / 4U));

  for (std::size_t i = 0U; i < orders; ++i) {
    const std::int64_t qty = 5;
    std::uint32_t lat_base = 80U + rng.NextBounded(120U);
    if (cfg.skew_pct > 0U && cfg.max_skew_ms > 0U && rng.NextBounded(100U) < cfg.skew_pct) {
      lat_base += (1U + rng.NextBounded(cfg.max_skew_ms)) * 100U;
    }

    ordered += qty;
    AppendEvent(out_evs, actor_seq, next_id, kGw, CpgEventKind::kSend, "gw_new_order", {},
                "{\"oid\":" + std::to_string(i + 1U) + ",\"qty\":" + std::to_string(qty) + "}",
                ExchangeStateJson(pos, ordered, filled, lat_base), sh);
    const EventId gw_ev = out_evs.back().event_id;

    if (rng.NextBounded(100U) < cfg.drop_pct) {
      AppendGap(out_evs, actor_seq, next_id, 0xFFFFFF0000000003ULL, DropReason::kConsumerError,
                "hub_packet_drop");
      continue;
    }

    AppendEvent(out_evs, actor_seq, next_id, kHub, CpgEventKind::kRecv, "hub_route_order", {gw_ev},
                "{\"oid\":" + std::to_string(i + 1U) + "}",
                ExchangeStateJson(pos, ordered, filled, lat_base + 45U), sh);
    const EventId hub_ev = out_evs.back().event_id;

    const bool dup_fill = cfg.inject_bug && (rng.NextBounded(100U) < cfg.dup_pct) && (i >= 1U);
    const bool reorder_sell =
        cfg.inject_bug && (rng.NextBounded(100U) < cfg.reorder_pct) && (filled == 0);

    if (reorder_sell) {
      // Stale out-of-order cancel/fill causes negative position breach.
      pos -= qty;
      AppendEvent(out_evs, actor_seq, next_id, kRisk, CpgEventKind::kCheckpoint, "risk_reordered",
                  {hub_ev}, "{\"oid\":" + std::to_string(i + 1U) + "}",
                  ExchangeStateJson(pos, ordered, filled, lat_base + 220U), sh);
      continue;
    }

    filled += qty;
    pos += qty;
    AppendEvent(out_evs, actor_seq, next_id, kMatch, CpgEventKind::kOp, "match_fill", {hub_ev},
                "{\"oid\":" + std::to_string(i + 1U) + ",\"qty\":" + std::to_string(qty) + "}",
                ExchangeStateJson(pos, ordered, filled, lat_base + 60U), sh);
    EventId match_ev = out_evs.back().event_id;

    AppendEvent(out_evs, actor_seq, next_id, kRisk, CpgEventKind::kCheckpoint, "risk_update",
                {match_ev}, "{\"oid\":" + std::to_string(i + 1U) + "}",
                ExchangeStateJson(pos, ordered, filled, lat_base + 90U), sh);

    if (dup_fill) {
      // Duplicate fill packet violates no_overfill (filled_qty > ordered_qty).
      filled += qty;
      pos += qty;
      AppendEvent(out_evs, actor_seq, next_id, kMatch, CpgEventKind::kOp, "match_dup_fill",
                  {match_ev},
                  "{\"oid\":" + std::to_string(i + 1U) + ",\"qty\":" + std::to_string(qty) +
                      ",\"dup\":true}",
                  ExchangeStateJson(pos, ordered, filled, lat_base + 140U), sh);
      const EventId d_ev = out_evs.back().event_id;
      AppendEvent(out_evs, actor_seq, next_id, kRisk, CpgEventKind::kCheckpoint,
                  "risk_dup_accounting", {d_ev}, "{\"dup\":true}",
                  ExchangeStateJson(pos, ordered, filled, lat_base + 190U), sh);
    }
  }
  out_digest = HashU64Hex(sh);
}

}  // namespace

std::string_view ToString(ExploreWorkload w) noexcept {
  switch (w) {
    case ExploreWorkload::kBoundedQueue:
      return "bounded_queue";
    case ExploreWorkload::kDistributedExchange:
      return "distributed_exchange";
  }
  return "bounded_queue";
}

MonitorSpec DefaultExploreSpec(ExploreWorkload workload) {
  static constexpr std::string_view kExchangeSpec = R"rfspec(
spec explore_exchange_risk "Distributed exchange fill & position invariants"
invariant non_negative_position: state.position >= 0
invariant no_overfill: state.filled_qty <= state.ordered_qty
)rfspec";

  // Parse via the exact .rfspec DSL (so even the built-in specs exercise it!).
  MonitorSpec spec;
  Diagnostic err;
  if (workload == ExploreWorkload::kDistributedExchange) {
    (void)ParseRfSpec(kExchangeSpec, spec, err);
  } else {
    // Use conservation syntax directly for exact compatibility with monitor.cpp.
    static constexpr std::string_view kQueueCanonical = R"rfspec(
spec explore_bounded_queue "PCT bounded concurrent queue invariants"
invariant queue_bounds: state.size >= 0 and state.size <= state.cap
conservation queue_conservation: state.enqueued == state.dequeued + state.size require_all
)rfspec";
    (void)ParseRfSpec(kQueueCanonical, spec, err);
  }
  return spec;
}

Verdict GenerateChaosScheduleTrace(const ChaosExploreConfig& config, std::uint64_t seed,
                                   std::vector<CpgEvent>& out_events,
                                   std::string& out_state_digest_hex, Diagnostic& error) {
  if (config.ops_per_trial == 0U || config.ops_per_trial > kMaxExploreOpsPerTrial) {
    error = {"invalid_ops_per_trial", "ops_per_trial must be in [1..4096]", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  if (config.reorder_pct > 100U || config.drop_pct > 100U || config.dup_pct > 100U ||
      config.skew_pct > 100U) {
    error = {"invalid_probability", "fault probabilities must be in [0..100]", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  if (config.workload == ExploreWorkload::kDistributedExchange) {
    BuildDistributedExchangeTrial(config, seed, out_events, out_state_digest_hex);
  } else {
    BuildBoundedQueueTrial(config, seed, out_events, out_state_digest_hex);
  }
  return Verdict::kClean;
}

Verdict RunChaosExplore(const ChaosExploreConfig& config, const MonitorSpec* custom_spec,
                        ChaosExploreReport& out_report, Diagnostic& error) {
  out_report = ChaosExploreReport{};
  out_report.workload = config.workload;
  out_report.config = config;

  if (config.seed_end < config.seed_start) {
    error = {"invalid_seed_range", "seed_end must be >= seed_start", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  const std::uint64_t span = config.seed_end - config.seed_start;
  if (span >= kMaxExploreTrials) {
    error = {"too_many_trials", "seed range exceeds limit (10000 trials)", 0U, 0U, 0U};
    return Verdict::kResourceExhaustion;
  }

  out_report.effective_spec =
      (custom_spec != nullptr) ? *custom_spec : DefaultExploreSpec(config.workload);
  std::unordered_set<std::string> seen_states;
  seen_states.reserve(static_cast<std::size_t>(span + 1ULL));

  const std::uint64_t total_trials = span + 1ULL;
  for (std::uint64_t t = 0ULL; t < total_trials; ++t) {
    const std::uint64_t seed = config.seed_start + t;
    std::vector<CpgEvent> evs;
    std::string digest;
    const Verdict gv = GenerateChaosScheduleTrace(config, seed, evs, digest, error);
    if (gv != Verdict::kClean) {
      return gv;
    }
    seen_states.insert(digest);

    MonitorOptions mopts;
    mopts.enforce_causal_order = false;
    MonitorReport rep;
    const Verdict mv = CheckTraceWithMonitor(evs, out_report.effective_spec, mopts, rep, error);
    if (mv != Verdict::kClean) {
      return mv;
    }

    ChaosTrialPoint pt;
    pt.trial_index = t + 1ULL;
    pt.seed = seed;
    pt.event_count = evs.size();
    pt.unique_states_total = seen_states.size();
    pt.status = rep.status;
    pt.saw_gap = rep.saw_gap;
    pt.state_digest_hex = digest;
    pt.violating_event_id = rep.first_violating_event_id;
    pt.violating_rule_id = rep.first_violating_rule_id;

    ++out_report.trials_run;
    if (rep.status == MonitorStatus::kViolated) {
      ++out_report.violations_found;
      if (!out_report.found_violation) {
        out_report.found_violation = true;
        out_report.winning_seed = seed;
        out_report.winning_rule_id = rep.first_violating_rule_id;
        out_report.winning_event_id = rep.first_violating_event_id;
        out_report.original_failing_events = evs.size();
        out_report.winning_original_trace = evs;

        MerkleBuilder base_mb;
        for (const auto& e : evs) {
          base_mb.PushEvent(e);
        }
        out_report.original_merkle_root = base_mb.FinalizeRoot();

        if (config.minimize_failure) {
          const std::string target_rule = rep.first_violating_rule_id;
          CausalReduceOptions ropts;
          ropts.closure_mode = ClosureMode::kCausalDepsOnly;
          ropts.eval_budget = 512U;
          ropts.trigger_event_id_override = rep.first_violating_event_id;
          auto pred = [&](std::span<const CpgEvent> cand) -> CausalPredicateResult {
            MonitorReport cr;
            Diagnostic cd;
            if (CheckTraceWithMonitor(cand, out_report.effective_spec, mopts, cr, cd) !=
                Verdict::kClean) {
              return CausalPredicateResult{Verdict::kMalformedInput, "", 0ULL, cd.message};
            }
            if (cr.status == MonitorStatus::kViolated &&
                cr.first_violating_rule_id == target_rule) {
              return CausalPredicateResult{Verdict::kTargetReproduced, target_rule,
                                           cr.first_violating_event_id, "violated"};
            }
            return CausalPredicateResult{Verdict::kClean, "", 0ULL, "clean"};
          };
          const CausalReduceResult rr = ReduceCausalTrace(evs, pred, ropts);
          if (rr.verdict == Verdict::kClean && !rr.retained_events.empty()) {
            out_report.winning_minimized_trace = rr.retained_events;
            out_report.causal_one_minimal = rr.causal_one_minimal;
          } else {
            out_report.winning_minimized_trace = evs;
          }
        } else {
          out_report.winning_minimized_trace = evs;
        }
        out_report.minimized_failing_events = out_report.winning_minimized_trace.size();
        pt.minimized_events = out_report.minimized_failing_events;

        MerkleBuilder min_mb;
        for (const auto& e : out_report.winning_minimized_trace) {
          min_mb.PushEvent(e);
        }
        out_report.minimized_merkle_root = min_mb.FinalizeRoot();
      }
      out_report.trials.push_back(std::move(pt));
      if (config.stop_on_first) {
        break;
      }
    } else if (rep.status == MonitorStatus::kInconclusiveDueToGap) {
      ++out_report.gap_inconclusive;
      out_report.trials.push_back(std::move(pt));
    } else {
      ++out_report.clean_trials;
      out_report.trials.push_back(std::move(pt));
    }
  }
  out_report.unique_states_total = seen_states.size();
  return Verdict::kClean;
}

std::string SerializeChaosExploreJson(const ChaosExploreReport& report,
                                      std::string_view bundle_rel_path) {
  std::ostringstream os;
  os << "{\"command\":\"explore\",\"workload\":\"" << ToString(report.workload)
     << "\",\"seed_start\":\"" << report.config.seed_start << "\",\"seed_end\":\""
     << report.config.seed_end << "\",\"preemption_depth\":" << report.config.preemption_depth
     << ",\"reorder_pct\":" << report.config.reorder_pct
     << ",\"drop_pct\":" << report.config.drop_pct << ",\"dup_pct\":" << report.config.dup_pct
     << ",\"skew_pct\":" << report.config.skew_pct << ",\"trials_run\":" << report.trials_run
     << ",\"unique_states_total\":" << report.unique_states_total
     << ",\"violations_found\":" << report.violations_found
     << ",\"gap_inconclusive\":" << report.gap_inconclusive
     << ",\"clean_trials\":" << report.clean_trials
     << ",\"found_violation\":" << (report.found_violation ? "true" : "false")
     << ",\"winning_seed\":\"" << report.winning_seed << "\",\"winning_rule_id\":\""
     << JsonEsc(report.winning_rule_id) << "\",\"winning_event_id\":\"" << report.winning_event_id
     << "\",\"original_failing_events\":" << report.original_failing_events
     << ",\"minimized_failing_events\":" << report.minimized_failing_events
     << ",\"causal_one_minimal\":" << (report.causal_one_minimal ? "true" : "false")
     << ",\"original_merkle_root\":\"" << DigestToHex(report.original_merkle_root)
     << "\",\"minimized_merkle_root\":\"" << DigestToHex(report.minimized_merkle_root)
     << "\",\"spec_id\":\"" << JsonEsc(report.effective_spec.spec_id) << "\",\"bundle_path\":\""
     << JsonEsc(bundle_rel_path) << "\",\"trials\":[";
  for (std::size_t i = 0U; i < report.trials.size(); ++i) {
    if (i > 0U) {
      os << ',';
    }
    const auto& pt = report.trials[i];
    os << "{\"trial\":" << pt.trial_index << ",\"seed\":\"" << pt.seed
       << "\",\"events\":" << pt.event_count << ",\"unique_states\":" << pt.unique_states_total
       << ",\"status\":\"" << ToString(pt.status)
       << "\",\"saw_gap\":" << (pt.saw_gap ? "true" : "false") << ",\"state_digest\":\""
       << pt.state_digest_hex << "\",\"violating_event_id\":\"" << pt.violating_event_id
       << "\",\"violating_rule_id\":\"" << JsonEsc(pt.violating_rule_id)
       << "\",\"minimized_events\":" << pt.minimized_events << '}';
  }
  os << "]}";
  return os.str();
}

}  // namespace replayfold
