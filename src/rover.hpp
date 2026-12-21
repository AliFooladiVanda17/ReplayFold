#pragma once

#include "replayfold/engine.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace replayfold {

struct RoverCheckpoint {
  std::uint64_t position = 0;
  std::optional<CommandId> last_cmd_id;

  bool operator==(const RoverCheckpoint&) const = default;
};

struct RoverRuntimeState {
  std::uint64_t position = 0;
  std::optional<CommandId> last_cmd_id;
  std::optional<RoverCheckpoint> checkpoint;

  bool operator==(const RoverRuntimeState&) const = default;
};

struct RoverObserverState {
  std::uint64_t expected_pos = 0;
  std::optional<CommandId> last_cmd_id;
  bool has_checkpoint = false;
  bool checkpoint_fresh = false;
};

using RetryActorMap = std::map<std::string, RoverRuntimeState>;

// Incremental Case A (model = "retry") stepper separating runtime and observer state.
// Allows lockstep comparison in O(actors) memory when record_frames == false.
//
// State transitions per event (in canonical (tick, event_id) order):
// - drop fault: no runtime transition, no observer transition.
// - STEP(cmd <= 0): observer rejects as invalid_history (non_positive_command_id).
// - STEP(cmd < obs.last_cmd_id): observer rejects as invalid_history (lower_command_id).
// - STEP(cmd == obs.last_cmd_id): retry; fixed is no-op, faulty advances if rt.last_cmd_id != cmd.
//   Observer leaves checkpoint_fresh unchanged and flags duplicate_command_moved iff pos changed.
// - STEP(new higher cmd): runtime pos += 1, rt.last_cmd_id = cmd;
//   observer obs.last_cmd_id = cmd, expected_pos += 1, checkpoint_fresh = false.
// - SAVE (no fault): rt.checkpoint = {pos, rt.last_cmd_id};
//   observer has_checkpoint = true, checkpoint_fresh = true.
// - SAVE (interrupted_write): leaves prior checkpoint and observer flags intact.
// - RESTART: observer requires has_checkpoint && checkpoint_fresh;
//   fixed restores {pos, last_cmd_id}; faulty restores pos and clears rt.last_cmd_id.
//   Observer preserves last_cmd_id, expected_pos, has_checkpoint, checkpoint_fresh.
class RetryMachine {
public:
  explicit RetryMachine(const ReplayOptions& options);

  // Advances one event. Returns false once the machine has halted/stopped.
  bool Step(const Event& ev, bool is_last, FramePolicySnapshot* out_snapshot);

  [[nodiscard]] std::string BuildStateJson() const;
  [[nodiscard]] RetryMachine Snapshot() const {
    return *this;
  }
  [[nodiscard]] bool IsHalted() const noexcept {
    return stopped_;
  }
  [[nodiscard]] bool stopped() const noexcept {
    return stopped_;
  }
  [[nodiscard]] bool internal_error() const noexcept {
    return internal_error_;
  }
  [[nodiscard]] const ReplayResult& result() const noexcept {
    return result_;
  }
  [[nodiscard]] ReplayResult& mutable_result() noexcept {
    return result_;
  }
  [[nodiscard]] const RetryActorMap& runtime() const noexcept {
    return runtime_;
  }

private:
  ReplayOptions options_;
  RetryActorMap runtime_;
  std::map<std::string, RoverObserverState> observer_;
  ReplayResult result_;
  bool first_violation_seen_ = false;
  bool stopped_ = false;
  bool internal_error_ = false;
};

std::string SerializeRetryActorsJson(const RetryActorMap& actors);

std::vector<std::string> ComputeRetryStateDiffKeys(const RetryActorMap& faulty,
                                                   const RetryActorMap& fixed);

}  // namespace replayfold
