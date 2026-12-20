#include "timetravel.hpp"

#include "scheduler.hpp"

#include <algorithm>

namespace replayfold {
namespace {

bool MachineIsHalted(const MachineVariant& machine) noexcept {
  return std::visit([](const auto& m) noexcept { return m.IsHalted(); }, machine);
}

bool MachineHasInternalError(const MachineVariant& machine) noexcept {
  return std::visit([](const auto& m) noexcept { return m.internal_error(); }, machine);
}

const ReplayResult& MachineResult(const MachineVariant& machine) noexcept {
  return std::visit([](const auto& m) noexcept -> const ReplayResult& { return m.result(); },
                    machine);
}

ReplayResult& MachineMutableResult(MachineVariant& machine) noexcept {
  return std::visit([](auto& m) noexcept -> ReplayResult& { return m.mutable_result(); },
                    machine);
}

bool MachineStep(MachineVariant& machine, const Event& ev, bool is_last,
                 FramePolicySnapshot* out_snap) {
  return std::visit([&](auto& m) { return m.Step(ev, is_last, out_snap); }, machine);
}

std::string MachineStateJson(const MachineVariant& machine) {
  if (const auto* retry = std::get_if<RetryMachine>(&machine)) {
    return retry->BuildStateJson();
  }
  const auto& dispatch = std::get<DispatchMachine>(machine);
  return dispatch.BuildStateJson(dispatch.last_in_flight_release());
}

std::vector<PendingDelivery> BuildDelayedEmits(const std::vector<Event>& sorted_events) {
  std::vector<PendingDelivery> delayed;
  for (const Event& ev : sorted_events) {
    if (ev.emit_tick.has_value() && *ev.emit_tick < ev.tick) {
      delayed.push_back(PendingDelivery{ev.event_id, *ev.emit_tick, ev.tick});
    }
  }
  std::sort(delayed.begin(), delayed.end(), [](const PendingDelivery& a, const PendingDelivery& b) {
    if (a.emit_tick != b.emit_tick) {
      return a.emit_tick < b.emit_tick;
    }
    if (a.deliver_tick != b.deliver_tick) {
      return a.deliver_tick < b.deliver_tick;
    }
    return a.event_id < b.event_id;
  });
  return delayed;
}

}  // namespace

TimeTravelSession::TimeTravelSession(const Trace& trace, Policy policy,
                                     std::size_t checkpoint_interval, bool validate_full_history)
    : model_(trace.header.model),
      policy_(policy),
      validate_full_history_(validate_full_history),
      checkpoint_interval_(checkpoint_interval == 0U ? 1U : checkpoint_interval),
      current_machine_(RetryMachine(ReplayOptions{})) {
  RebuildFromTrace(trace);
}

MachineVariant TimeTravelSession::MakeFreshMachine() const {
  if (model_ == Model::kDispatch) {
    DispatchMachine dm(options_);
    dm.SetKnownTraceEvents(events_);
    return dm;
  }
  return RetryMachine(options_);
}

void TimeTravelSession::RebuildFromTrace(const Trace& trace) {
  const Limits defaults;
  model_ = trace.header.model;
  options_ = ReplayOptions{};
  options_.policy = policy_;
  options_.validate_full_history = validate_full_history_;
  options_.record_frames = false;
  options_.queue_limit = std::min(trace.header.queue_limit, defaults.max_queue_limit);
  options_.max_actors = defaults.max_actors;
  options_.max_bays = defaults.max_bays;

  events_ = trace.events;
  CanonicalizeOrder(events_);
  delayed_emits_ = BuildDelayedEmits(events_);

  Diagnostic queue_diag;
  if (CheckSimulatedQueueLimit(events_, options_.queue_limit, queue_diag) != Verdict::kClean) {
    queue_overflow_ = true;
    queue_overflow_result_ = ReplayResult{};
    queue_overflow_result_.verdict = Verdict::kResourceExhaustion;
    queue_overflow_result_.diagnostic = std::move(queue_diag);
  } else {
    queue_overflow_ = false;
    queue_overflow_result_ = ReplayResult{};
  }

  checkpoints_.clear();
  pending_queue_.clear();
  next_emit_idx_ = 0U;
  current_index_ = 0U;
  current_machine_ = MakeFreshMachine();
  SaveCheckpointAtCurrent();
}

void TimeTravelSession::AdvancePendingQueue(VirtualTick tick) {
  pending_queue_.erase(
      std::remove_if(pending_queue_.begin(), pending_queue_.end(),
                     [tick](const PendingDelivery& d) { return d.deliver_tick <= tick; }),
      pending_queue_.end());

  while (next_emit_idx_ < delayed_emits_.size() &&
         delayed_emits_[next_emit_idx_].emit_tick <= tick) {
    const PendingDelivery& item = delayed_emits_[next_emit_idx_];
    if (item.deliver_tick > tick) {
      pending_queue_.push_back(item);
    }
    ++next_emit_idx_;
  }
}

void TimeTravelSession::SaveCheckpointAtCurrent() {
  const auto it = std::lower_bound(
      checkpoints_.begin(), checkpoints_.end(), current_index_,
      [](const Checkpoint& ckpt, std::size_t idx) { return ckpt.index < idx; });
  if (it != checkpoints_.end() && it->index == current_index_) {
    return;
  }
  Checkpoint ckpt{current_index_, current_machine_, pending_queue_, next_emit_idx_};
  checkpoints_.insert(it, std::move(ckpt));
}

void TimeTravelSession::RestoreCheckpoint(const Checkpoint& ckpt) {
  current_index_ = ckpt.index;
  current_machine_ = ckpt.machine;
  pending_queue_ = ckpt.pending_queue;
  next_emit_idx_ = ckpt.next_emit_idx;
}

bool TimeTravelSession::IsCurrentHalted() const noexcept {
  return MachineIsHalted(current_machine_);
}

bool TimeTravelSession::StepForward() {
  if (queue_overflow_ || current_index_ >= events_.size() || IsCurrentHalted()) {
    return false;
  }
  const std::size_t prev = current_index_;
  Seek(current_index_ + 1U);
  return current_index_ > prev;
}

bool TimeTravelSession::StepBack() {
  if (current_index_ == 0U) {
    return false;
  }
  Seek(current_index_ - 1U);
  return true;
}

void TimeTravelSession::Seek(std::size_t target_index) {
  if (queue_overflow_) {
    current_index_ = 0U;
    return;
  }

  const std::size_t clamped = std::min(target_index, events_.size());

  // Find the nearest checkpoint with index <= clamped.
  const auto ub = std::upper_bound(
      checkpoints_.begin(), checkpoints_.end(), clamped,
      [](std::size_t idx, const Checkpoint& ckpt) { return idx < ckpt.index; });
  if (ub != checkpoints_.begin()) {
    const Checkpoint& best = *std::prev(ub);
    if (clamped < current_index_ || best.index > current_index_) {
      RestoreCheckpoint(best);
    }
  } else if (clamped < current_index_) {
    current_machine_ = MakeFreshMachine();
    pending_queue_.clear();
    next_emit_idx_ = 0U;
    current_index_ = 0U;
    SaveCheckpointAtCurrent();
  }

  while (current_index_ < clamped && !IsCurrentHalted()) {
    const Event& ev = events_[current_index_];
    const bool is_last = (current_index_ + 1U == events_.size());
    if (!MachineStep(current_machine_, ev, is_last, nullptr)) {
      break;
    }
    AdvancePendingQueue(ev.tick);
    ++current_index_;
    if (current_index_ % checkpoint_interval_ == 0U) {
      SaveCheckpointAtCurrent();
    }
  }
}

void TimeTravelSession::Reset() {
  if (queue_overflow_) {
    current_index_ = 0U;
    return;
  }
  Seek(0U);
}

void TimeTravelSession::UpdateTrace(const Trace& new_trace) {
  RebuildFromTrace(new_trace);
}

const ReplayResult& TimeTravelSession::CurrentResult() const noexcept {
  if (queue_overflow_) {
    return queue_overflow_result_;
  }
  return MachineResult(current_machine_);
}

std::string TimeTravelSession::CurrentStateJson() const {
  return MachineStateJson(current_machine_);
}

PrefixCheckpointCache::PrefixCheckpointCache(std::size_t max_entries) : max_entries_(max_entries) {}

void PrefixCheckpointCache::Clear() noexcept {
  entries_.clear();
  access_seq_ = 0U;
}

std::optional<MachineVariant> PrefixCheckpointCache::FindLongestMatch(
    const PrefixCacheKey& config, const std::vector<Event>& sorted_events,
    std::size_t& out_matched_len) {
  out_matched_len = 0U;
  std::size_t best_idx = entries_.size();

  for (std::size_t i = 0U; i < entries_.size(); ++i) {
    const Entry& entry = entries_[i];
    const std::size_t plen = entry.prefix_events.size();
    if (entry.config != config || plen == 0U || plen <= out_matched_len ||
        plen > sorted_events.size()) {
      continue;
    }
    // Always verify exact full Event vector equality (never trust a hash alone).
    if (std::equal(entry.prefix_events.begin(), entry.prefix_events.end(), sorted_events.begin())) {
      out_matched_len = plen;
      best_idx = i;
    }
  }

  if (best_idx == entries_.size()) {
    return std::nullopt;
  }
  entries_[best_idx].last_used_seq = ++access_seq_;
  return entries_[best_idx].machine;
}

void PrefixCheckpointCache::StoreCleanPrefix(const PrefixCacheKey& config,
                                             const std::vector<Event>& sorted_events,
                                             std::size_t prefix_len, const MachineVariant& snapshot,
                                             CacheStats* stats) {
  if (max_entries_ == 0U || prefix_len == 0U || prefix_len > sorted_events.size()) {
    return;
  }
  if (MachineIsHalted(snapshot) || MachineHasInternalError(snapshot) ||
      MachineResult(snapshot).verdict != Verdict::kClean) {
    return;
  }

  // Refresh LRU order if this exact (config, prefix) is already cached.
  for (Entry& entry : entries_) {
    if (entry.config == config && entry.prefix_events.size() == prefix_len &&
        std::equal(entry.prefix_events.begin(), entry.prefix_events.end(), sorted_events.begin())) {
      entry.last_used_seq = ++access_seq_;
      return;
    }
  }

  Entry new_entry{config,
                  std::vector<Event>(
                      sorted_events.begin(),
                      sorted_events.begin() + static_cast<std::ptrdiff_t>(prefix_len)),
                  snapshot, ++access_seq_};

  if (entries_.size() >= max_entries_) {
    auto lru_it = std::min_element(entries_.begin(), entries_.end(),
                                   [](const Entry& a, const Entry& b) {
                                     return a.last_used_seq < b.last_used_seq;
                                   });
    *lru_it = std::move(new_entry);
    if (stats != nullptr) {
      stats->evictions += 1ULL;
    }
  } else {
    entries_.push_back(std::move(new_entry));
  }

  if (stats != nullptr) {
    stats->stores += 1ULL;
  }
}

ReplayResult ReplayWithCheckpointCache(const Trace& trace, const ReplayOptions& options,
                                       PrefixCheckpointCache& cache, CacheStats* stats) {
  if (options.record_frames) {
    if (stats != nullptr) {
      stats->misses += 1ULL;
    }
    ReplayResult cold = ReplayTrace(trace, options);
    if (stats != nullptr) {
      stats->events_replayed += cold.events_processed;
    }
    return cold;
  }

  std::vector<Event> sorted_events = trace.events;
  CanonicalizeOrder(sorted_events);

  const std::size_t effective_queue_limit = std::min(trace.header.queue_limit, options.queue_limit);
  Diagnostic queue_diag;
  if (CheckSimulatedQueueLimit(sorted_events, effective_queue_limit, queue_diag) !=
      Verdict::kClean) {
    if (stats != nullptr) {
      stats->misses += 1ULL;
    }
    ReplayResult res;
    res.verdict = Verdict::kResourceExhaustion;
    res.diagnostic = std::move(queue_diag);
    return res;
  }

  ReplayOptions eff_opts = options;
  eff_opts.queue_limit = effective_queue_limit;

  const PrefixCacheKey cfg{trace.header.model,
                           eff_opts.policy,
                           eff_opts.queue_limit,
                           eff_opts.validate_full_history,
                           eff_opts.max_actors,
                           eff_opts.max_bays};

  std::size_t start_idx = 0U;
  std::optional<MachineVariant> matched = cache.FindLongestMatch(cfg, sorted_events, start_idx);
  std::optional<MachineVariant> machine_opt;
  if (matched.has_value()) {
    machine_opt.emplace(std::move(*matched));
    if (auto* dm = std::get_if<DispatchMachine>(&*machine_opt)) {
      dm->SetKnownTraceEvents(sorted_events, start_idx);
    }
    if (stats != nullptr) {
      stats->hits += 1ULL;
      stats->events_reused += static_cast<std::uint64_t>(start_idx);
    }
  } else {
    if (trace.header.model == Model::kDispatch) {
      DispatchMachine dm(eff_opts);
      dm.SetKnownTraceEvents(sorted_events);
      machine_opt.emplace(std::move(dm));
    } else {
      machine_opt.emplace(RetryMachine(eff_opts));
    }
    if (stats != nullptr) {
      stats->misses += 1ULL;
    }
  }
  MachineVariant& machine = *machine_opt;

  const std::size_t total = sorted_events.size();
  const std::size_t midpoint = (total >= 16U) ? (total / 2U) : 0U;
  std::uint64_t replayed_now = 0ULL;

  for (std::size_t i = start_idx; i < total; ++i) {
    const bool is_last = (i + 1U == total);
    if (!MachineStep(machine, sorted_events[i], is_last, nullptr)) {
      break;
    }
    ++replayed_now;
    if (MachineIsHalted(machine)) {
      break;
    }
    if (midpoint > start_idx && (i + 1U) == midpoint) {
      cache.StoreCleanPrefix(cfg, sorted_events, i + 1U, machine, stats);
    }
  }

  if (stats != nullptr) {
    stats->events_replayed += replayed_now;
  }

  if (total > 0U && !MachineIsHalted(machine) && !MachineHasInternalError(machine) &&
      MachineResult(machine).verdict == Verdict::kClean) {
    cache.StoreCleanPrefix(cfg, sorted_events, total, machine, stats);
  }

  return std::move(MachineMutableResult(machine));
}

}  // namespace replayfold
