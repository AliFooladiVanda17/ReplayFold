/**
 * @file causal_clock.hpp
 * @brief Canonical Vector Clocks, Interval Tree Clocks (ITC), and consistent-cut verification.
 *
 * Value types are not internally synchronized; synchronize concurrent mutation externally.
 * Mutating methods documented as strongly failure-safe leave `*this` unchanged on error.
 */
#pragma once

#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replayfold {

using ActorId = std::uint64_t;

enum class ClockStatus : std::uint8_t {
  kOk,
  kInvalidActorId,
  kActorLimitExceeded,
  kCounterOverflow,
  kOverlappingIds,
  kAnonymousStamp,
  kItcLimitExceeded,
  kMalformedEncoding,
  kNonCanonicalEncoding,
};

std::string_view ToString(ClockStatus status) noexcept;

/**
 * @brief Canonical sparse sorted vector clock omitting zero counters.
 *
 * Every stored entry satisfies `actor_id >= 1` and `counter >= 1`, sorted strictly ascending by
 * `actor_id`.
 */
class VectorClock {
public:
  using Entry = std::pair<ActorId, std::uint64_t>;

  VectorClock() = default;

  /** @brief Increments `actor_id`. Strong failure safety: leaves `*this` unmodified unless
   * returning `kOk`. */
  ClockStatus Tick(ActorId actor_id, std::size_t max_actors = 4096U);
  /** @brief Pointwise max merge of `other` into `*this`. Strong failure safety on error. */
  ClockStatus Merge(const VectorClock& other, std::size_t max_actors = 4096U);

  std::uint64_t Get(ActorId actor_id) const noexcept;
  bool Empty() const noexcept {
    return entries_.empty();
  }
  std::size_t Size() const noexcept {
    return entries_.size();
  }
  const std::vector<Entry>& Entries() const noexcept {
    return entries_;
  }

  static bool Equal(const VectorClock& a, const VectorClock& b) noexcept;
  static bool LessOrEqual(const VectorClock& a, const VectorClock& b) noexcept;
  static bool HappensBefore(const VectorClock& a, const VectorClock& b) noexcept;
  static bool IsConcurrent(const VectorClock& a, const VectorClock& b) noexcept;

  bool operator==(const VectorClock& other) const noexcept = default;

  // Canonical little-endian wire format: u32 count, count * (u64 actor_id, u64 counter).
  std::vector<std::uint8_t> Encode() const;
  static ClockStatus Decode(std::span<const std::uint8_t> bytes, VectorClock& out,
                            std::size_t max_actors = 4096U);

private:
  std::vector<Entry> entries_;
};

struct ItcLimits {
  std::size_t max_depth = 32U;
  std::size_t max_nodes = 2048U;
};

// Interval Tree Clock (Almeida, Shoker, Baquero 2008) backed by flat
// index-based arenas with mandatory canonical normalization and bounded
// iterative binary serialization/deserialization.
class IntervalTreeClock {
public:
  enum class IdKind : std::uint8_t {
    kZero = 0,
    kOne = 1,
    kSplit = 2,
  };

  enum class EventKind : std::uint8_t {
    kLeaf = 0,
    kSplit = 1,
  };

  struct IdNode {
    IdKind kind = IdKind::kZero;
    std::uint32_t left = 0;
    std::uint32_t right = 0;

    bool operator==(const IdNode&) const noexcept = default;
  };

  struct EventNode {
    EventKind kind = EventKind::kLeaf;
    std::uint64_t val = 0;
    std::uint32_t left = 0;
    std::uint32_t right = 0;

    bool operator==(const EventNode&) const noexcept = default;
  };

  IntervalTreeClock();

  // Returns the root stamp (Id = 1, Event = Leaf(0)).
  static IntervalTreeClock Seed();

  // Read-only causal snapshot carrying Id = 0 (consumes no identity).
  IntervalTreeClock Peek() const;
  bool IsAnonymous() const noexcept;

  // Splits this stamp into two disjoint non-zero-Id stamps carrying the same
  // causal event knowledge. Rejects anonymous stamps (kAnonymousStamp).
  ClockStatus Fork(IntervalTreeClock& out_left, IntervalTreeClock& out_right,
                   const ItcLimits& limits = {}) const;

  // Joins another stamp into *this. Strong failure safety: leaves *this
  // unmodified on error (including kOverlappingIds or kItcLimitExceeded).
  ClockStatus Join(const IntervalTreeClock& other, const ItcLimits& limits = {});

  // Records a causal event on this stamp's identity using Fill or minimal-cost
  // Grow. Rejects anonymous stamps (kAnonymousStamp). Strong failure safety.
  ClockStatus Event(const ItcLimits& limits = {});

  // Causal equivalence compares normalized Event trees only; stamp equality
  // compares both Id and Event trees.
  static bool EqualEvent(const IntervalTreeClock& a, const IntervalTreeClock& b) noexcept;
  static bool EqualStamp(const IntervalTreeClock& a, const IntervalTreeClock& b) noexcept;
  static bool LessOrEqual(const IntervalTreeClock& a, const IntervalTreeClock& b);
  static bool HappensBefore(const IntervalTreeClock& a, const IntervalTreeClock& b);
  static bool IsConcurrent(const IntervalTreeClock& a, const IntervalTreeClock& b);

  std::size_t IdNodeCount() const noexcept {
    return id_nodes_.size();
  }
  std::size_t EventNodeCount() const noexcept {
    return event_nodes_.size();
  }
  std::size_t IdDepth() const;
  std::size_t EventDepth() const;

  const std::vector<IdNode>& IdNodes() const noexcept {
    return id_nodes_;
  }
  const std::vector<EventNode>& EventNodes() const noexcept {
    return event_nodes_;
  }

  // Canonical little-endian binary encoding (version byte 0x01 + pre-order Id
  // + pre-order Event with canonical ULEB128 offsets). Iterative, zero recursion.
  ClockStatus Encode(std::vector<std::uint8_t>& out, const ItcLimits& limits = {}) const;
  static ClockStatus Decode(std::span<const std::uint8_t> bytes, IntervalTreeClock& out,
                            const ItcLimits& limits = {});

private:
  std::vector<IdNode> id_nodes_;
  std::vector<EventNode> event_nodes_;
};

enum class CutStatus : std::uint8_t {
  kConsistent,
  kConsistentWithGap,
  kInconsistent,
};

std::string_view ToString(CutStatus status) noexcept;

struct CutEventView {
  EventId event_id = 0;
  ActorId actor_id = 0;
  std::uint64_t seq_in_actor = 0;
  bool is_discontinuity_gap = false;
  std::uint64_t first_dropped_seq = 0;  // Valid when is_discontinuity_gap is true
  std::vector<EventId> causal_deps;
  std::optional<VectorClock> vector_clock;
  std::optional<IntervalTreeClock> itc_clock;
};

struct CutCheckResult {
  CutStatus status = CutStatus::kInconsistent;
  std::string code;
  std::string message;
  EventId offending_event_id = 0;
  EventId missing_or_earlier_event_id = 0;
  bool cut_contains_gap = false;
  bool missing_leading_seq = false;
  bool trace_has_unscoped_gap = false;
  bool missing_dep_with_trace_gap = false;
};

/**
 * @brief Verifies causal-edge, program-order, and pairwise clock happens-before closure for
 * `cut_ids`.
 *
 * Never uses `join(C)` pruning shortcuts that produce false positives on concurrent events.
 * Returned `CutCheckResult` owns its strings and flags gap-obscured cuts explicitly.
 */
CutCheckResult IsConsistentCut(std::span<const CutEventView> events,
                               std::span<const EventId> cut_ids);

}  // namespace replayfold
