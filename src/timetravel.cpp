#include "timetravel.hpp"

#include "scheduler.hpp"

#include <algorithm>

namespace replayfold {
namespace {

constexpr std::uint64_t kPrefixHashInit = 0xCBF29CE484222325ULL;

std::uint64_t Mix64(std::uint64_t h, std::uint64_t x) noexcept {
  std::uint64_t z = h ^ (x + 0x9E3779B97F4A7C15ULL + (h << 6U) + (h >> 2U));
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31U);
}

std::uint64_t HashString(std::uint64_t h, std::string_view text) noexcept {
  std::uint64_t sh = 14695981039346656037ULL;
  for (const char ch : text) {
    sh ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
    sh *= 1099511628211ULL;
  }
  return Mix64(Mix64(h, static_cast<std::uint64_t>(text.size())), sh);
}

std::uint64_t HashEvent(std::uint64_t h, const Event& ev) noexcept {
  h = Mix64(h, ev.event_id);
  h = Mix64(h, ev.tick);
  h = Mix64(h, ev.emit_tick.has_value() ? 1ULL : 0ULL);
  h = Mix64(h, ev.emit_tick.value_or(0ULL));
  h = HashString(h, ev.actor);
  h = Mix64(h, static_cast<std::uint64_t>(ev.action));
  h = Mix64(h, static_cast<std::uint64_t>(ev.command_id));
  h = HashString(h, ev.bay);
  h = Mix64(h, static_cast<std::uint64_t>(ev.reservation_id));
  h = Mix64(h, ev.causal_ref.has_value() ? 1ULL : 0ULL);
  h = Mix64(h, ev.causal_ref.value_or(0ULL));
  h = Mix64(h, static_cast<std::uint64_t>(ev.fault));
  return h;
}

std::uint64_t ComputePrefixHash(const std::vector<Event>& events, std::size_t prefix_len) noexcept {
  std::uint64_t h = kPrefixHashInit;
  for (std::size_t i = 0U; i < prefix_len; ++i) {
    h = HashEvent(h, events[i]);
  }
  return h;
}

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
  return std::visit([](auto& m) noexcept -> ReplayResult& { return m.mutable_result(); }, machine);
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
  const auto it =
      std::lower_bound(checkpoints_.begin(), checkpoints_.end(), current_index_,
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
  const auto ub =
      std::upper_bound(checkpoints_.begin(), checkpoints_.end(), clamped,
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

std::size_t PrefixCheckpointCache::LookupKeyHash::operator()(const LookupKey& key) const noexcept {
  std::uint64_t h = kPrefixHashInit;
  h = Mix64(h, static_cast<std::uint64_t>(key.config.model));
  h = Mix64(h, static_cast<std::uint64_t>(key.config.policy));
  h = Mix64(h, static_cast<std::uint64_t>(key.config.queue_limit));
  h = Mix64(h, key.config.validate_full_history ? 1ULL : 0ULL);
  h = Mix64(h, static_cast<std::uint64_t>(key.config.max_actors));
  h = Mix64(h, static_cast<std::uint64_t>(key.config.max_bays));
  h = Mix64(h, static_cast<std::uint64_t>(key.prefix_len));
  h = Mix64(h, key.prefix_hash);
  return static_cast<std::size_t>(h);
}

PrefixCheckpointCache::PrefixCheckpointCache(std::size_t max_entries, std::size_t max_total_events)
    : max_entries_(max_entries), max_total_events_(max_total_events) {}

void PrefixCheckpointCache::Clear() noexcept {
  entries_.clear();
  index_.clear();
  length_counts_.clear();
  total_stored_events_ = 0U;
}

void PrefixCheckpointCache::IncrementLengthCount(std::size_t len) {
  auto it = std::lower_bound(length_counts_.begin(), length_counts_.end(), len,
                             [](const std::pair<std::size_t, std::size_t>& item,
                                std::size_t target) { return item.first < target; });
  if (it != length_counts_.end() && it->first == len) {
    it->second += 1U;
  } else {
    length_counts_.insert(it, {len, 1U});
  }
}

void PrefixCheckpointCache::DecrementLengthCount(std::size_t len) noexcept {
  auto it = std::lower_bound(length_counts_.begin(), length_counts_.end(), len,
                             [](const std::pair<std::size_t, std::size_t>& item,
                                std::size_t target) { return item.first < target; });
  if (it != length_counts_.end() && it->first == len) {
    if (it->second <= 1U) {
      length_counts_.erase(it);
    } else {
      it->second -= 1U;
    }
  }
}

void PrefixCheckpointCache::RemoveFromIndex(const Entry& entry, EntryIter it) noexcept {
  const LookupKey key{entry.config, entry.prefix_len, entry.prefix_hash};
  const auto map_it = index_.find(key);
  if (map_it == index_.end()) {
    return;
  }
  auto& bucket = map_it->second;
  for (std::size_t i = 0U; i < bucket.size(); ++i) {
    if (bucket[i] == it) {
      bucket[i] = bucket.back();
      bucket.pop_back();
      break;
    }
  }
  if (bucket.empty()) {
    index_.erase(map_it);
  }
}

void PrefixCheckpointCache::EvictLru(CacheStats* stats) noexcept {
  if (entries_.empty()) {
    return;
  }
  const EntryIter victim = std::prev(entries_.end());
  RemoveFromIndex(*victim, victim);
  DecrementLengthCount(victim->prefix_len);
  total_stored_events_ -= victim->prefix_len;
  entries_.pop_back();
  if (stats != nullptr) {
    stats->evictions += 1ULL;
  }
}

std::optional<MachineVariant> PrefixCheckpointCache::FindLongestMatch(
    const PrefixCacheKey& config, const std::vector<Event>& sorted_events,
    std::size_t& out_matched_len) {
  out_matched_len = 0U;
  if (entries_.empty() || sorted_events.empty() || length_counts_.empty()) {
    return std::nullopt;
  }

  // Compute rolling prefix hashes in one pass up to the longest eligible cached length.
  std::vector<std::pair<std::size_t, std::uint64_t>> candidates;
  candidates.reserve(length_counts_.size());
  std::uint64_t h = kPrefixHashInit;
  std::size_t hashed_len = 0U;
  for (const auto& [len, count] : length_counts_) {
    (void)count;
    if (len == 0U || len > sorted_events.size()) {
      if (len > sorted_events.size()) {
        break;
      }
      continue;
    }
    while (hashed_len < len) {
      h = HashEvent(h, sorted_events[hashed_len]);
      ++hashed_len;
    }
    candidates.emplace_back(len, h);
  }

  // Probe buckets longest-first in O(1); verify full element-by-element equality on hit.
  for (auto cit = candidates.rbegin(); cit != candidates.rend(); ++cit) {
    const LookupKey key{config, cit->first, cit->second};
    const auto map_it = index_.find(key);
    if (map_it == index_.end()) {
      continue;
    }
    for (EntryIter entry_it : map_it->second) {
      if (std::equal(entry_it->prefix_events.begin(), entry_it->prefix_events.end(),
                     sorted_events.begin())) {
        entries_.splice(entries_.begin(), entries_, entry_it);
        out_matched_len = cit->first;
        return entry_it->machine;
      }
    }
  }

  return std::nullopt;
}

void PrefixCheckpointCache::StoreCleanPrefix(const PrefixCacheKey& config,
                                             const std::vector<Event>& sorted_events,
                                             std::size_t prefix_len, const MachineVariant& snapshot,
                                             CacheStats* stats) {
  if (max_entries_ == 0U || max_total_events_ == 0U || prefix_len == 0U ||
      prefix_len > sorted_events.size() || prefix_len > max_total_events_) {
    return;
  }
  if (MachineIsHalted(snapshot) || MachineHasInternalError(snapshot) ||
      MachineResult(snapshot).verdict != Verdict::kClean) {
    return;
  }

  const std::uint64_t prefix_hash = ComputePrefixHash(sorted_events, prefix_len);
  const LookupKey key{config, prefix_len, prefix_hash};

  // O(1) duplicate check; refresh LRU order if this exact (config, prefix) is already cached.
  if (const auto map_it = index_.find(key); map_it != index_.end()) {
    for (EntryIter entry_it : map_it->second) {
      if (std::equal(entry_it->prefix_events.begin(), entry_it->prefix_events.end(),
                     sorted_events.begin())) {
        entries_.splice(entries_.begin(), entries_, entry_it);
        return;
      }
    }
  }

  while (!entries_.empty() && (entries_.size() >= max_entries_ ||
                               prefix_len > max_total_events_ - total_stored_events_)) {
    EvictLru(stats);
  }

  Entry new_entry{
      config,
      prefix_len,
      prefix_hash,
      std::vector<Event>(sorted_events.begin(),
                         sorted_events.begin() + static_cast<std::ptrdiff_t>(prefix_len)),
      snapshot,
  };

  entries_.push_front(std::move(new_entry));
  const EntryIter inserted_it = entries_.begin();
  bool indexed = false;
  try {
    auto& bucket = index_[key];
    bucket.push_back(inserted_it);
    indexed = true;
    IncrementLengthCount(prefix_len);
  } catch (...) {
    if (indexed) {
      RemoveFromIndex(*inserted_it, inserted_it);
    }
    entries_.pop_front();
    throw;
  }
  total_stored_events_ += prefix_len;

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

  const PrefixCacheKey cfg{trace.header.model,   eff_opts.policy,
                           eff_opts.queue_limit, eff_opts.validate_full_history,
                           eff_opts.max_actors,  eff_opts.max_bays};

  std::size_t start_idx = 0U;
  std::optional<MachineVariant> matched = cache.FindLongestMatch(cfg, sorted_events, start_idx);
  std::optional<MachineVariant> machine_opt;
  if (matched.has_value()) {
    machine_opt.emplace(std::move(*matched));
    if (start_idx < sorted_events.size()) {
      if (auto* dm = std::get_if<DispatchMachine>(&*machine_opt)) {
        dm->SetKnownTraceEvents(sorted_events, start_idx);
      }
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
