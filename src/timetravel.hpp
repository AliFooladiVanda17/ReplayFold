#pragma once

#include "dispatch.hpp"
#include "replayfold/engine.hpp"
#include "rover.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace replayfold {

struct PendingDelivery {
  EventId event_id = 0;
  VirtualTick emit_tick = 0;
  VirtualTick deliver_tick = 0;

  bool operator==(const PendingDelivery&) const = default;
};

using MachineVariant = std::variant<RetryMachine, DispatchMachine>;

// Deterministic time-travel session over a canonicalized trace.
// Checkpoints store full runtime state, independent observer state, and the
// pending-delivery queue state. Any trace edit via UpdateTrace invalidates all
// cached checkpoints immediately.
class TimeTravelSession {
 public:
  TimeTravelSession(const Trace& trace, Policy policy, std::size_t checkpoint_interval = 16U,
                    bool validate_full_history = false);

  bool StepForward();
  bool StepBack();
  void Seek(std::size_t target_index);
  void Reset();
  void UpdateTrace(const Trace& new_trace);

  [[nodiscard]] std::size_t CurrentIndex() const noexcept { return current_index_; }
  [[nodiscard]] std::size_t TotalEvents() const noexcept { return events_.size(); }
  [[nodiscard]] std::size_t CheckpointCount() const noexcept { return checkpoints_.size(); }
  [[nodiscard]] const ReplayResult& CurrentResult() const noexcept;
  [[nodiscard]] std::string CurrentStateJson() const;
  [[nodiscard]] const std::vector<PendingDelivery>& CurrentPendingQueue() const noexcept {
    return pending_queue_;
  }

 private:
  struct Checkpoint {
    std::size_t index = 0;
    MachineVariant machine;
    std::vector<PendingDelivery> pending_queue;
    std::size_t next_emit_idx = 0;
  };

  void RebuildFromTrace(const Trace& trace);
  MachineVariant MakeFreshMachine() const;
  void AdvancePendingQueue(VirtualTick tick);
  void SaveCheckpointAtCurrent();
  void RestoreCheckpoint(const Checkpoint& ckpt);
  bool IsCurrentHalted() const noexcept;

  Model model_ = Model::kRetry;
  Policy policy_ = Policy::kFaulty;
  bool validate_full_history_ = false;
  std::size_t checkpoint_interval_ = 16U;
  ReplayOptions options_;

  std::vector<Event> events_;
  std::vector<PendingDelivery> delayed_emits_;
  bool queue_overflow_ = false;
  ReplayResult queue_overflow_result_;

  MachineVariant current_machine_;
  std::vector<PendingDelivery> pending_queue_;
  std::size_t next_emit_idx_ = 0;
  std::size_t current_index_ = 0;
  std::vector<Checkpoint> checkpoints_;
};

struct PrefixCacheKey {
  Model model = Model::kRetry;
  Policy policy = Policy::kFaulty;
  std::size_t queue_limit = 4096U;
  bool validate_full_history = false;
  std::size_t max_actors = 4096U;
  std::size_t max_bays = 4096U;

  bool operator==(const PrefixCacheKey&) const = default;
};

struct CacheStats {
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t evictions = 0;
  std::uint64_t stores = 0;
  std::uint64_t events_reused = 0;
  std::uint64_t events_replayed = 0;
};

// Bounded LRU cache of clean, non-halted replay prefixes (runtime + observer
// state). Lookups require exact configuration match AND full element-by-element
// Event vector equality (never a bare hash).
class PrefixCheckpointCache {
 public:
  explicit PrefixCheckpointCache(std::size_t max_entries = 64U);

  [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
  [[nodiscard]] std::size_t capacity() const noexcept { return max_entries_; }
  void Clear() noexcept;

 private:
  struct Entry {
    PrefixCacheKey config;
    std::vector<Event> prefix_events;
    MachineVariant machine;
    std::uint64_t last_used_seq = 0;
  };

  friend ReplayResult ReplayWithCheckpointCache(const Trace& trace, const ReplayOptions& options,
                                                PrefixCheckpointCache& cache, CacheStats* stats);

  std::optional<MachineVariant> FindLongestMatch(const PrefixCacheKey& config,
                                                 const std::vector<Event>& sorted_events,
                                                 std::size_t& out_matched_len);
  void StoreCleanPrefix(const PrefixCacheKey& config, const std::vector<Event>& sorted_events,
                        std::size_t prefix_len, const MachineVariant& snapshot, CacheStats* stats);

  std::size_t max_entries_ = 64U;
  std::uint64_t access_seq_ = 0;
  std::vector<Entry> entries_;
};

// Replays `trace` while reusing the longest verified clean prefix in `cache`.
// Produces results identical to cold ReplayTrace (bypasses reuse when
// options.record_frames == true so frames are fully populated).
ReplayResult ReplayWithCheckpointCache(const Trace& trace, const ReplayOptions& options,
                                       PrefixCheckpointCache& cache,
                                       CacheStats* stats = nullptr);

}  // namespace replayfold
