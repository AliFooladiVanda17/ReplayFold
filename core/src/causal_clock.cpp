#include "replayfold/causal_clock.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace replayfold {
namespace {

constexpr std::uint32_t kNoParent = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint8_t kItcWireVersion = 0x01U;
constexpr std::uint8_t kItcIdZeroTag = 0x00U;
constexpr std::uint8_t kItcIdOneTag = 0x01U;
constexpr std::uint8_t kItcIdSplitTag = 0x02U;
constexpr std::uint8_t kItcEventLeafTag = 0x00U;
constexpr std::uint8_t kItcEventSplitTag = 0x01U;

using IdNode = IntervalTreeClock::IdNode;
using IdKind = IntervalTreeClock::IdKind;
using EventNode = IntervalTreeClock::EventNode;
using EventKind = IntervalTreeClock::EventKind;

bool CheckedAddU64(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
  if (a > std::numeric_limits<std::uint64_t>::max() - b) {
    return false;
  }
  out = a + b;
  return true;
}

bool CheckedAddU32(std::uint32_t a, std::uint32_t b, std::uint32_t& out) noexcept {
  if (a > std::numeric_limits<std::uint32_t>::max() - b) {
    return false;
  }
  out = a + b;
  return true;
}

void WriteU32Le(std::vector<std::uint8_t>& out, std::uint32_t value) {
  out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
}

void WriteU64Le(std::vector<std::uint8_t>& out, std::uint64_t value) {
  for (unsigned shift = 0U; shift < 64U; shift += 8U) {
    out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
  }
}

std::uint32_t ReadU32Le(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
  return static_cast<std::uint32_t>(bytes[offset]) |
         (static_cast<std::uint32_t>(bytes[offset + 1U]) << 8U) |
         (static_cast<std::uint32_t>(bytes[offset + 2U]) << 16U) |
         (static_cast<std::uint32_t>(bytes[offset + 3U]) << 24U);
}

std::uint64_t ReadU64Le(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
  std::uint64_t value = 0U;
  for (std::size_t i = 0U; i < 8U; ++i) {
    value |= static_cast<std::uint64_t>(bytes[offset + i]) << (i * 8U);
  }
  return value;
}

void EncodeUleb128(std::uint64_t value, std::vector<std::uint8_t>& out) {
  do {
    std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7FU);
    value >>= 7U;
    if (value != 0U) {
      byte = static_cast<std::uint8_t>(byte | 0x80U);
    }
    out.push_back(byte);
  } while (value != 0U);
}

ClockStatus DecodeUleb128(std::span<const std::uint8_t> bytes, std::size_t& pos,
                          std::uint64_t& out) noexcept {
  if (pos >= bytes.size()) {
    return ClockStatus::kMalformedEncoding;
  }
  std::uint64_t result = 0U;
  unsigned shift = 0U;
  std::size_t count = 0U;
  while (pos < bytes.size()) {
    const std::uint8_t byte = bytes[pos++];
    ++count;
    const std::uint8_t payload = static_cast<std::uint8_t>(byte & 0x7FU);
    const bool has_more = (byte & 0x80U) != 0U;
    if (count == 10U) {
      if (has_more || payload > 0x01U) {
        return ClockStatus::kMalformedEncoding;
      }
      if (payload == 0x00U) {
        return ClockStatus::kNonCanonicalEncoding;
      }
      result |= static_cast<std::uint64_t>(payload) << 63U;
      out = result;
      return ClockStatus::kOk;
    }
    result |= static_cast<std::uint64_t>(payload) << shift;
    if (!has_more) {
      if (count > 1U && payload == 0x00U) {
        return ClockStatus::kNonCanonicalEncoding;
      }
      out = result;
      return ClockStatus::kOk;
    }
    shift += 7U;
  }
  return ClockStatus::kMalformedEncoding;
}

ClockStatus MakeIdNode(std::vector<IdNode>& arena, IdNode node, std::uint32_t& out_idx) {
  if (arena.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return ClockStatus::kItcLimitExceeded;
  }
  out_idx = static_cast<std::uint32_t>(arena.size());
  arena.push_back(node);
  return ClockStatus::kOk;
}

ClockStatus MakeEventNode(std::vector<EventNode>& arena, EventNode node, std::uint32_t& out_idx) {
  if (arena.size() >= std::numeric_limits<std::uint32_t>::max()) {
    return ClockStatus::kItcLimitExceeded;
  }
  out_idx = static_cast<std::uint32_t>(arena.size());
  arena.push_back(node);
  return ClockStatus::kOk;
}

ClockStatus MakeNormIdSplit(std::vector<IdNode>& arena, std::uint32_t left_idx,
                            std::uint32_t right_idx, std::uint32_t& out_idx) {
  const IdKind left_kind = arena[left_idx].kind;
  const IdKind right_kind = arena[right_idx].kind;
  if (left_kind == IdKind::kZero && right_kind == IdKind::kZero) {
    out_idx = left_idx;
    return ClockStatus::kOk;
  }
  if (left_kind == IdKind::kOne && right_kind == IdKind::kOne) {
    out_idx = left_idx;
    return ClockStatus::kOk;
  }
  return MakeIdNode(arena, IdNode{IdKind::kSplit, left_idx, right_idx}, out_idx);
}

ClockStatus MakeNormEventSplit(std::vector<EventNode>& arena, std::uint64_t base_val,
                               std::uint32_t left_idx, std::uint32_t right_idx,
                               std::uint32_t& out_idx) {
  const EventNode left_copy = arena[left_idx];
  const EventNode right_copy = arena[right_idx];
  if (left_copy.kind == EventKind::kLeaf && right_copy.kind == EventKind::kLeaf &&
      left_copy.val == right_copy.val) {
    std::uint64_t merged_val = 0U;
    if (!CheckedAddU64(base_val, left_copy.val, merged_val)) {
      return ClockStatus::kCounterOverflow;
    }
    return MakeEventNode(arena, EventNode{EventKind::kLeaf, merged_val, 0U, 0U}, out_idx);
  }
  const std::uint64_t lift = std::min(left_copy.val, right_copy.val);
  std::uint64_t lifted_base = 0U;
  if (!CheckedAddU64(base_val, lift, lifted_base)) {
    return ClockStatus::kCounterOverflow;
  }
  std::uint32_t final_left = left_idx;
  std::uint32_t final_right = right_idx;
  if (lift > 0U) {
    EventNode sunk_left = left_copy;
    EventNode sunk_right = right_copy;
    sunk_left.val -= lift;
    sunk_right.val -= lift;
    ClockStatus status = MakeEventNode(arena, sunk_left, final_left);
    if (status != ClockStatus::kOk) {
      return status;
    }
    status = MakeEventNode(arena, sunk_right, final_right);
    if (status != ClockStatus::kOk) {
      return status;
    }
  }
  return MakeEventNode(arena, EventNode{EventKind::kSplit, lifted_base, final_left, final_right},
                       out_idx);
}

ClockStatus CloneIdSubtree(const std::vector<IdNode>& src, std::uint32_t src_root,
                           std::vector<IdNode>& dst, std::uint32_t& out_root) {
  struct Frame {
    std::uint32_t src_idx = 0U;
    std::uint32_t parent_dst = kNoParent;
    bool is_right = false;
  };
  std::vector<Frame> stack;
  stack.push_back(Frame{src_root, kNoParent, false});
  bool has_root = false;
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    const IdNode node = src[frame.src_idx];
    std::uint32_t dst_idx = 0U;
    const ClockStatus status = MakeIdNode(dst, IdNode{node.kind, 0U, 0U}, dst_idx);
    if (status != ClockStatus::kOk) {
      return status;
    }
    if (!has_root) {
      out_root = dst_idx;
      has_root = true;
    } else if (frame.is_right) {
      dst[frame.parent_dst].right = dst_idx;
    } else {
      dst[frame.parent_dst].left = dst_idx;
    }
    if (node.kind == IdKind::kSplit) {
      stack.push_back(Frame{node.right, dst_idx, true});
      stack.push_back(Frame{node.left, dst_idx, false});
    }
  }
  return ClockStatus::kOk;
}

ClockStatus CloneEventSubtree(const std::vector<EventNode>& src, std::uint32_t src_root,
                              std::optional<std::uint64_t> root_val_override,
                              std::vector<EventNode>& dst, std::uint32_t& out_root) {
  struct Frame {
    std::uint32_t src_idx = 0U;
    std::uint32_t parent_dst = kNoParent;
    bool is_right = false;
    bool is_root = false;
  };
  std::vector<Frame> stack;
  stack.push_back(Frame{src_root, kNoParent, false, true});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    const EventNode node = src[frame.src_idx];
    const std::uint64_t val =
        (frame.is_root && root_val_override.has_value()) ? *root_val_override : node.val;
    std::uint32_t dst_idx = 0U;
    const ClockStatus status = MakeEventNode(dst, EventNode{node.kind, val, 0U, 0U}, dst_idx);
    if (status != ClockStatus::kOk) {
      return status;
    }
    if (frame.is_root) {
      out_root = dst_idx;
    } else if (frame.is_right) {
      dst[frame.parent_dst].right = dst_idx;
    } else {
      dst[frame.parent_dst].left = dst_idx;
    }
    if (node.kind == EventKind::kSplit) {
      stack.push_back(Frame{node.right, dst_idx, true, false});
      stack.push_back(Frame{node.left, dst_idx, false, false});
    }
  }
  return ClockStatus::kOk;
}

ClockStatus CompactId(const std::vector<IdNode>& arena, std::uint32_t root_idx,
                      const ItcLimits& limits, std::vector<IdNode>& out_nodes) {
  if (limits.max_nodes == 0U || arena.empty()) {
    return ClockStatus::kItcLimitExceeded;
  }
  struct Frame {
    std::uint32_t src_idx = 0U;
    std::uint32_t parent_out = kNoParent;
    bool is_right = false;
    std::size_t depth = 0U;
  };
  std::vector<IdNode> compact;
  std::vector<Frame> stack;
  stack.push_back(Frame{root_idx, kNoParent, false, 0U});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    if (frame.depth > limits.max_depth || compact.size() >= limits.max_nodes ||
        compact.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return ClockStatus::kItcLimitExceeded;
    }
    const IdNode node = arena[frame.src_idx];
    const auto out_idx = static_cast<std::uint32_t>(compact.size());
    compact.push_back(IdNode{node.kind, 0U, 0U});
    if (frame.parent_out != kNoParent) {
      if (frame.is_right) {
        compact[frame.parent_out].right = out_idx;
      } else {
        compact[frame.parent_out].left = out_idx;
      }
    }
    if (node.kind == IdKind::kSplit) {
      if (frame.depth >= limits.max_depth) {
        return ClockStatus::kItcLimitExceeded;
      }
      stack.push_back(Frame{node.right, out_idx, true, frame.depth + 1U});
      stack.push_back(Frame{node.left, out_idx, false, frame.depth + 1U});
    }
  }
  out_nodes = std::move(compact);
  return ClockStatus::kOk;
}

ClockStatus CompactEvent(const std::vector<EventNode>& arena, std::uint32_t root_idx,
                         const ItcLimits& limits, std::vector<EventNode>& out_nodes) {
  if (limits.max_nodes == 0U || arena.empty()) {
    return ClockStatus::kItcLimitExceeded;
  }
  struct Frame {
    std::uint32_t src_idx = 0U;
    std::uint32_t parent_out = kNoParent;
    bool is_right = false;
    std::size_t depth = 0U;
    std::uint64_t ancestor_sum = 0U;
  };
  std::vector<EventNode> compact;
  std::vector<Frame> stack;
  stack.push_back(Frame{root_idx, kNoParent, false, 0U, 0U});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    if (frame.depth > limits.max_depth || compact.size() >= limits.max_nodes ||
        compact.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return ClockStatus::kItcLimitExceeded;
    }
    const EventNode node = arena[frame.src_idx];
    std::uint64_t path_sum = 0U;
    if (!CheckedAddU64(frame.ancestor_sum, node.val, path_sum)) {
      return ClockStatus::kCounterOverflow;
    }
    const auto out_idx = static_cast<std::uint32_t>(compact.size());
    compact.push_back(EventNode{node.kind, node.val, 0U, 0U});
    if (frame.parent_out != kNoParent) {
      if (frame.is_right) {
        compact[frame.parent_out].right = out_idx;
      } else {
        compact[frame.parent_out].left = out_idx;
      }
    }
    if (node.kind == EventKind::kSplit) {
      if (frame.depth >= limits.max_depth) {
        return ClockStatus::kItcLimitExceeded;
      }
      stack.push_back(Frame{node.right, out_idx, true, frame.depth + 1U, path_sum});
      stack.push_back(Frame{node.left, out_idx, false, frame.depth + 1U, path_sum});
    }
  }
  out_nodes = std::move(compact);
  return ClockStatus::kOk;
}

std::size_t ComputeIdDepth(const std::vector<IdNode>& nodes) {
  if (nodes.empty()) {
    return 0U;
  }
  struct Frame {
    std::uint32_t idx = 0U;
    std::size_t depth = 0U;
  };
  std::size_t max_depth = 0U;
  std::vector<Frame> stack;
  stack.push_back(Frame{0U, 0U});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    max_depth = std::max(max_depth, frame.depth);
    const IdNode& node = nodes[frame.idx];
    if (node.kind == IdKind::kSplit) {
      stack.push_back(Frame{node.right, frame.depth + 1U});
      stack.push_back(Frame{node.left, frame.depth + 1U});
    }
  }
  return max_depth;
}

std::size_t ComputeEventDepth(const std::vector<EventNode>& nodes) {
  if (nodes.empty()) {
    return 0U;
  }
  struct Frame {
    std::uint32_t idx = 0U;
    std::size_t depth = 0U;
  };
  std::size_t max_depth = 0U;
  std::vector<Frame> stack;
  stack.push_back(Frame{0U, 0U});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    max_depth = std::max(max_depth, frame.depth);
    const EventNode& node = nodes[frame.idx];
    if (node.kind == EventKind::kSplit) {
      stack.push_back(Frame{node.right, frame.depth + 1U});
      stack.push_back(Frame{node.left, frame.depth + 1U});
    }
  }
  return max_depth;
}

ClockStatus ValidateId(const std::vector<IdNode>& nodes, const ItcLimits& limits) {
  if (nodes.empty() || nodes.size() > limits.max_nodes) {
    return ClockStatus::kItcLimitExceeded;
  }
  if (ComputeIdDepth(nodes) > limits.max_depth) {
    return ClockStatus::kItcLimitExceeded;
  }
  return ClockStatus::kOk;
}

ClockStatus ValidateEvent(const std::vector<EventNode>& nodes, const ItcLimits& limits) {
  if (nodes.empty() || nodes.size() > limits.max_nodes) {
    return ClockStatus::kItcLimitExceeded;
  }
  struct Frame {
    std::uint32_t idx = 0U;
    std::size_t depth = 0U;
    std::uint64_t ancestor_sum = 0U;
  };
  std::vector<Frame> stack;
  stack.push_back(Frame{0U, 0U, 0U});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    if (frame.depth > limits.max_depth) {
      return ClockStatus::kItcLimitExceeded;
    }
    const EventNode& node = nodes[frame.idx];
    std::uint64_t path_sum = 0U;
    if (!CheckedAddU64(frame.ancestor_sum, node.val, path_sum)) {
      return ClockStatus::kCounterOverflow;
    }
    if (node.kind == EventKind::kSplit) {
      if (frame.depth >= limits.max_depth) {
        return ClockStatus::kItcLimitExceeded;
      }
      stack.push_back(Frame{node.right, frame.depth + 1U, path_sum});
      stack.push_back(Frame{node.left, frame.depth + 1U, path_sum});
    }
  }
  return ClockStatus::kOk;
}

ClockStatus ComputeMaxEventVal(const std::vector<EventNode>& nodes, std::uint32_t root_idx,
                               std::uint64_t& out_max) {
  struct Frame {
    std::uint32_t idx = 0U;
    std::uint64_t ancestor_sum = 0U;
  };
  std::uint64_t max_val = 0U;
  std::vector<Frame> stack;
  stack.push_back(Frame{root_idx, 0U});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    const EventNode& node = nodes[frame.idx];
    std::uint64_t path_sum = 0U;
    if (!CheckedAddU64(frame.ancestor_sum, node.val, path_sum)) {
      return ClockStatus::kCounterOverflow;
    }
    if (node.kind == EventKind::kLeaf) {
      max_val = std::max(max_val, path_sum);
    } else {
      stack.push_back(Frame{node.right, path_sum});
      stack.push_back(Frame{node.left, path_sum});
    }
  }
  out_max = max_val;
  return ClockStatus::kOk;
}

ClockStatus SplitIdTrees(const std::vector<IdNode>& src, std::vector<IdNode>& out_left_arena,
                         std::uint32_t& out_left_root, std::vector<IdNode>& out_right_arena,
                         std::uint32_t& out_right_root) {
  enum class Phase : std::uint8_t {
    kEnter,
    kCombineZeroLeft,
    kCombineZeroRight,
  };
  struct Frame {
    std::uint32_t idx = 0U;
    Phase phase = Phase::kEnter;
  };
  std::vector<Frame> stack;
  std::vector<std::uint32_t> left_results;
  std::vector<std::uint32_t> right_results;
  stack.push_back(Frame{0U, Phase::kEnter});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    if (frame.phase == Phase::kEnter) {
      const IdNode node = src[frame.idx];
      if (node.kind == IdKind::kZero) {
        std::uint32_t l_idx = 0U;
        std::uint32_t r_idx = 0U;
        ClockStatus status = MakeIdNode(out_left_arena, IdNode{IdKind::kZero, 0U, 0U}, l_idx);
        if (status != ClockStatus::kOk) {
          return status;
        }
        status = MakeIdNode(out_right_arena, IdNode{IdKind::kZero, 0U, 0U}, r_idx);
        if (status != ClockStatus::kOk) {
          return status;
        }
        left_results.push_back(l_idx);
        right_results.push_back(r_idx);
      } else if (node.kind == IdKind::kOne) {
        std::uint32_t l_one = 0U;
        std::uint32_t l_zero = 0U;
        std::uint32_t l_split = 0U;
        ClockStatus status = MakeIdNode(out_left_arena, IdNode{IdKind::kOne, 0U, 0U}, l_one);
        if (status != ClockStatus::kOk) {
          return status;
        }
        status = MakeIdNode(out_left_arena, IdNode{IdKind::kZero, 0U, 0U}, l_zero);
        if (status != ClockStatus::kOk) {
          return status;
        }
        status = MakeIdNode(out_left_arena, IdNode{IdKind::kSplit, l_one, l_zero}, l_split);
        if (status != ClockStatus::kOk) {
          return status;
        }

        std::uint32_t r_zero = 0U;
        std::uint32_t r_one = 0U;
        std::uint32_t r_split = 0U;
        status = MakeIdNode(out_right_arena, IdNode{IdKind::kZero, 0U, 0U}, r_zero);
        if (status != ClockStatus::kOk) {
          return status;
        }
        status = MakeIdNode(out_right_arena, IdNode{IdKind::kOne, 0U, 0U}, r_one);
        if (status != ClockStatus::kOk) {
          return status;
        }
        status = MakeIdNode(out_right_arena, IdNode{IdKind::kSplit, r_zero, r_one}, r_split);
        if (status != ClockStatus::kOk) {
          return status;
        }

        left_results.push_back(l_split);
        right_results.push_back(r_split);
      } else {
        const IdKind lk = src[node.left].kind;
        const IdKind rk = src[node.right].kind;
        if (lk == IdKind::kZero) {
          stack.push_back(Frame{frame.idx, Phase::kCombineZeroLeft});
          stack.push_back(Frame{node.right, Phase::kEnter});
        } else if (rk == IdKind::kZero) {
          stack.push_back(Frame{frame.idx, Phase::kCombineZeroRight});
          stack.push_back(Frame{node.left, Phase::kEnter});
        } else {
          std::uint32_t l_child = 0U;
          std::uint32_t l_zero = 0U;
          std::uint32_t l_split = 0U;
          ClockStatus status = CloneIdSubtree(src, node.left, out_left_arena, l_child);
          if (status != ClockStatus::kOk) {
            return status;
          }
          status = MakeIdNode(out_left_arena, IdNode{IdKind::kZero, 0U, 0U}, l_zero);
          if (status != ClockStatus::kOk) {
            return status;
          }
          status = MakeNormIdSplit(out_left_arena, l_child, l_zero, l_split);
          if (status != ClockStatus::kOk) {
            return status;
          }

          std::uint32_t r_zero = 0U;
          std::uint32_t r_child = 0U;
          std::uint32_t r_split = 0U;
          status = MakeIdNode(out_right_arena, IdNode{IdKind::kZero, 0U, 0U}, r_zero);
          if (status != ClockStatus::kOk) {
            return status;
          }
          status = CloneIdSubtree(src, node.right, out_right_arena, r_child);
          if (status != ClockStatus::kOk) {
            return status;
          }
          status = MakeNormIdSplit(out_right_arena, r_zero, r_child, r_split);
          if (status != ClockStatus::kOk) {
            return status;
          }

          left_results.push_back(l_split);
          right_results.push_back(r_split);
        }
      }
    } else if (frame.phase == Phase::kCombineZeroLeft) {
      const std::uint32_t l_right = left_results.back();
      left_results.pop_back();
      const std::uint32_t r_right = right_results.back();
      right_results.pop_back();

      std::uint32_t l_zero = 0U;
      std::uint32_t l_split = 0U;
      ClockStatus status = MakeIdNode(out_left_arena, IdNode{IdKind::kZero, 0U, 0U}, l_zero);
      if (status != ClockStatus::kOk) {
        return status;
      }
      status = MakeNormIdSplit(out_left_arena, l_zero, l_right, l_split);
      if (status != ClockStatus::kOk) {
        return status;
      }

      std::uint32_t r_zero = 0U;
      std::uint32_t r_split = 0U;
      status = MakeIdNode(out_right_arena, IdNode{IdKind::kZero, 0U, 0U}, r_zero);
      if (status != ClockStatus::kOk) {
        return status;
      }
      status = MakeNormIdSplit(out_right_arena, r_zero, r_right, r_split);
      if (status != ClockStatus::kOk) {
        return status;
      }

      left_results.push_back(l_split);
      right_results.push_back(r_split);
    } else {
      const std::uint32_t l_left = left_results.back();
      left_results.pop_back();
      const std::uint32_t r_left = right_results.back();
      right_results.pop_back();

      std::uint32_t l_zero = 0U;
      std::uint32_t l_split = 0U;
      ClockStatus status = MakeIdNode(out_left_arena, IdNode{IdKind::kZero, 0U, 0U}, l_zero);
      if (status != ClockStatus::kOk) {
        return status;
      }
      status = MakeNormIdSplit(out_left_arena, l_left, l_zero, l_split);
      if (status != ClockStatus::kOk) {
        return status;
      }

      std::uint32_t r_zero = 0U;
      std::uint32_t r_split = 0U;
      status = MakeIdNode(out_right_arena, IdNode{IdKind::kZero, 0U, 0U}, r_zero);
      if (status != ClockStatus::kOk) {
        return status;
      }
      status = MakeNormIdSplit(out_right_arena, r_left, r_zero, r_split);
      if (status != ClockStatus::kOk) {
        return status;
      }

      left_results.push_back(l_split);
      right_results.push_back(r_split);
    }
  }
  out_left_root = left_results.back();
  out_right_root = right_results.back();
  return ClockStatus::kOk;
}

ClockStatus SumIdTrees(const std::vector<IdNode>& a, const std::vector<IdNode>& b,
                       std::vector<IdNode>& out_arena, std::uint32_t& out_root) {
  enum class Phase : std::uint8_t {
    kEnter,
    kCombine,
  };
  struct Frame {
    std::uint32_t idx_a = 0U;
    std::uint32_t idx_b = 0U;
    Phase phase = Phase::kEnter;
  };
  std::vector<Frame> stack;
  std::vector<std::uint32_t> results;
  stack.push_back(Frame{0U, 0U, Phase::kEnter});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    if (frame.phase == Phase::kEnter) {
      const IdNode node_a = a[frame.idx_a];
      const IdNode node_b = b[frame.idx_b];
      if (node_a.kind == IdKind::kZero) {
        std::uint32_t cloned = 0U;
        const ClockStatus status = CloneIdSubtree(b, frame.idx_b, out_arena, cloned);
        if (status != ClockStatus::kOk) {
          return status;
        }
        results.push_back(cloned);
      } else if (node_b.kind == IdKind::kZero) {
        std::uint32_t cloned = 0U;
        const ClockStatus status = CloneIdSubtree(a, frame.idx_a, out_arena, cloned);
        if (status != ClockStatus::kOk) {
          return status;
        }
        results.push_back(cloned);
      } else if (node_a.kind == IdKind::kSplit && node_b.kind == IdKind::kSplit) {
        stack.push_back(Frame{0U, 0U, Phase::kCombine});
        stack.push_back(Frame{node_a.right, node_b.right, Phase::kEnter});
        stack.push_back(Frame{node_a.left, node_b.left, Phase::kEnter});
      } else {
        // Explicit overlap rejection: (1, 1), (1, Split), or (Split, 1).
        return ClockStatus::kOverlappingIds;
      }
    } else {
      const std::uint32_t right_idx = results.back();
      results.pop_back();
      const std::uint32_t left_idx = results.back();
      results.pop_back();
      std::uint32_t norm_idx = 0U;
      const ClockStatus status = MakeNormIdSplit(out_arena, left_idx, right_idx, norm_idx);
      if (status != ClockStatus::kOk) {
        return status;
      }
      results.push_back(norm_idx);
    }
  }
  out_root = results.back();
  return ClockStatus::kOk;
}

ClockStatus JoinEventTrees(const std::vector<EventNode>& a, const std::vector<EventNode>& b,
                           std::vector<EventNode>& out_arena, std::uint32_t& out_root) {
  enum class EvSrc : std::uint8_t {
    kA,
    kB,
    kVirtualZeroLeaf,
  };
  struct EvRef {
    EvSrc src = EvSrc::kVirtualZeroLeaf;
    std::uint32_t idx = 0U;
    std::uint64_t offset = 0U;
  };
  enum class Phase : std::uint8_t {
    kEnter,
    kCombine,
  };
  struct Frame {
    EvRef ref_a;
    EvRef ref_b;
    std::uint64_t base_val = 0U;
    Phase phase = Phase::kEnter;
  };
  auto read_ref = [&](const EvRef& ref, EventKind& kind, std::uint64_t& val, std::uint32_t& left,
                      std::uint32_t& right) -> ClockStatus {
    if (ref.src == EvSrc::kVirtualZeroLeaf) {
      kind = EventKind::kLeaf;
      val = ref.offset;
      left = 0U;
      right = 0U;
      return ClockStatus::kOk;
    }
    const EventNode& node = (ref.src == EvSrc::kA) ? a[ref.idx] : b[ref.idx];
    if (!CheckedAddU64(node.val, ref.offset, val)) {
      return ClockStatus::kCounterOverflow;
    }
    kind = node.kind;
    left = node.left;
    right = node.right;
    return ClockStatus::kOk;
  };

  std::vector<Frame> stack;
  std::vector<std::uint32_t> results;
  stack.push_back(Frame{EvRef{EvSrc::kA, 0U, 0U}, EvRef{EvSrc::kB, 0U, 0U}, 0U, Phase::kEnter});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    if (frame.phase == Phase::kEnter) {
      EvRef ref_a = frame.ref_a;
      EvRef ref_b = frame.ref_b;
      EventKind kind_a = EventKind::kLeaf;
      EventKind kind_b = EventKind::kLeaf;
      std::uint64_t val_a = 0U;
      std::uint64_t val_b = 0U;
      std::uint32_t left_a = 0U;
      std::uint32_t right_a = 0U;
      std::uint32_t left_b = 0U;
      std::uint32_t right_b = 0U;
      ClockStatus status = read_ref(ref_a, kind_a, val_a, left_a, right_a);
      if (status != ClockStatus::kOk) {
        return status;
      }
      status = read_ref(ref_b, kind_b, val_b, left_b, right_b);
      if (status != ClockStatus::kOk) {
        return status;
      }

      if (kind_a == EventKind::kLeaf && kind_b == EventKind::kLeaf) {
        std::uint32_t leaf_idx = 0U;
        status = MakeEventNode(
            out_arena, EventNode{EventKind::kLeaf, std::max(val_a, val_b), 0U, 0U}, leaf_idx);
        if (status != ClockStatus::kOk) {
          return status;
        }
        results.push_back(leaf_idx);
      } else if (kind_a == EventKind::kSplit && kind_b == EventKind::kSplit) {
        if (val_a > val_b) {
          std::swap(ref_a, ref_b);
          std::swap(val_a, val_b);
          std::swap(left_a, left_b);
          std::swap(right_a, right_b);
        }
        const std::uint64_t lift = val_b - val_a;
        stack.push_back(Frame{{}, {}, val_a, Phase::kCombine});
        stack.push_back(Frame{EvRef{ref_a.src, right_a, 0U}, EvRef{ref_b.src, right_b, lift}, 0U,
                              Phase::kEnter});
        stack.push_back(
            Frame{EvRef{ref_a.src, left_a, 0U}, EvRef{ref_b.src, left_b, lift}, 0U, Phase::kEnter});
      } else {
        if (kind_b == EventKind::kSplit) {
          std::swap(ref_a, ref_b);
          std::swap(val_a, val_b);
          std::swap(left_a, left_b);
          std::swap(right_a, right_b);
        }
        if (val_a >= val_b) {
          const std::vector<EventNode>& src_vec = (ref_a.src == EvSrc::kA) ? a : b;
          std::uint32_t cloned = 0U;
          status = CloneEventSubtree(src_vec, ref_a.idx, val_a, out_arena, cloned);
          if (status != ClockStatus::kOk) {
            return status;
          }
          results.push_back(cloned);
        } else {
          const std::uint64_t lift = val_b - val_a;
          stack.push_back(Frame{{}, {}, val_a, Phase::kCombine});
          stack.push_back(Frame{EvRef{ref_a.src, right_a, 0U},
                                EvRef{EvSrc::kVirtualZeroLeaf, 0U, lift}, 0U, Phase::kEnter});
          stack.push_back(Frame{EvRef{ref_a.src, left_a, 0U},
                                EvRef{EvSrc::kVirtualZeroLeaf, 0U, lift}, 0U, Phase::kEnter});
        }
      }
    } else {
      const std::uint32_t right_idx = results.back();
      results.pop_back();
      const std::uint32_t left_idx = results.back();
      results.pop_back();
      std::uint32_t norm_idx = 0U;
      const ClockStatus status =
          MakeNormEventSplit(out_arena, frame.base_val, left_idx, right_idx, norm_idx);
      if (status != ClockStatus::kOk) {
        return status;
      }
      results.push_back(norm_idx);
    }
  }
  out_root = results.back();
  return ClockStatus::kOk;
}

ClockStatus FillEventTree(const std::vector<IdNode>& id_nodes,
                          const std::vector<EventNode>& ev_nodes, std::vector<EventNode>& out_arena,
                          std::uint32_t& out_root) {
  enum class Phase : std::uint8_t {
    kEnter,
    kCombineLeftOne,
    kCombineRightOne,
    kCombineBoth,
  };
  struct Frame {
    std::uint32_t id_idx = 0U;
    std::uint32_t ev_idx = 0U;
    std::uint32_t sibling_ev_idx = 0U;
    std::uint64_t base_val = 0U;
    Phase phase = Phase::kEnter;
  };
  std::vector<Frame> stack;
  std::vector<std::uint32_t> results;
  stack.push_back(Frame{0U, 0U, 0U, 0U, Phase::kEnter});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    if (frame.phase == Phase::kEnter) {
      const IdNode id_node = id_nodes[frame.id_idx];
      const EventNode ev_node = ev_nodes[frame.ev_idx];
      if (id_node.kind == IdKind::kZero) {
        std::uint32_t cloned = 0U;
        const ClockStatus status =
            CloneEventSubtree(ev_nodes, frame.ev_idx, std::nullopt, out_arena, cloned);
        if (status != ClockStatus::kOk) {
          return status;
        }
        results.push_back(cloned);
      } else if (id_node.kind == IdKind::kOne) {
        std::uint64_t max_val = 0U;
        ClockStatus status = ComputeMaxEventVal(ev_nodes, frame.ev_idx, max_val);
        if (status != ClockStatus::kOk) {
          return status;
        }
        std::uint32_t leaf_idx = 0U;
        status = MakeEventNode(out_arena, EventNode{EventKind::kLeaf, max_val, 0U, 0U}, leaf_idx);
        if (status != ClockStatus::kOk) {
          return status;
        }
        results.push_back(leaf_idx);
      } else if (ev_node.kind == EventKind::kLeaf) {
        std::uint32_t leaf_idx = 0U;
        const ClockStatus status =
            MakeEventNode(out_arena, EventNode{EventKind::kLeaf, ev_node.val, 0U, 0U}, leaf_idx);
        if (status != ClockStatus::kOk) {
          return status;
        }
        results.push_back(leaf_idx);
      } else if (id_nodes[id_node.left].kind == IdKind::kOne) {
        stack.push_back(Frame{0U, 0U, ev_node.left, ev_node.val, Phase::kCombineLeftOne});
        stack.push_back(Frame{id_node.right, ev_node.right, 0U, 0U, Phase::kEnter});
      } else if (id_nodes[id_node.right].kind == IdKind::kOne) {
        stack.push_back(Frame{0U, 0U, ev_node.right, ev_node.val, Phase::kCombineRightOne});
        stack.push_back(Frame{id_node.left, ev_node.left, 0U, 0U, Phase::kEnter});
      } else {
        stack.push_back(Frame{0U, 0U, 0U, ev_node.val, Phase::kCombineBoth});
        stack.push_back(Frame{id_node.right, ev_node.right, 0U, 0U, Phase::kEnter});
        stack.push_back(Frame{id_node.left, ev_node.left, 0U, 0U, Phase::kEnter});
      }
    } else if (frame.phase == Phase::kCombineLeftOne) {
      const std::uint32_t er_prime = results.back();
      results.pop_back();
      std::uint64_t max_left = 0U;
      ClockStatus status = ComputeMaxEventVal(ev_nodes, frame.sibling_ev_idx, max_left);
      if (status != ClockStatus::kOk) {
        return status;
      }
      const std::uint64_t filled_val = std::max(max_left, out_arena[er_prime].val);
      std::uint32_t el_leaf = 0U;
      status = MakeEventNode(out_arena, EventNode{EventKind::kLeaf, filled_val, 0U, 0U}, el_leaf);
      if (status != ClockStatus::kOk) {
        return status;
      }
      std::uint32_t norm_idx = 0U;
      status = MakeNormEventSplit(out_arena, frame.base_val, el_leaf, er_prime, norm_idx);
      if (status != ClockStatus::kOk) {
        return status;
      }
      results.push_back(norm_idx);
    } else if (frame.phase == Phase::kCombineRightOne) {
      const std::uint32_t el_prime = results.back();
      results.pop_back();
      std::uint64_t max_right = 0U;
      ClockStatus status = ComputeMaxEventVal(ev_nodes, frame.sibling_ev_idx, max_right);
      if (status != ClockStatus::kOk) {
        return status;
      }
      const std::uint64_t filled_val = std::max(max_right, out_arena[el_prime].val);
      std::uint32_t er_leaf = 0U;
      status = MakeEventNode(out_arena, EventNode{EventKind::kLeaf, filled_val, 0U, 0U}, er_leaf);
      if (status != ClockStatus::kOk) {
        return status;
      }
      std::uint32_t norm_idx = 0U;
      status = MakeNormEventSplit(out_arena, frame.base_val, el_prime, er_leaf, norm_idx);
      if (status != ClockStatus::kOk) {
        return status;
      }
      results.push_back(norm_idx);
    } else {
      const std::uint32_t er_prime = results.back();
      results.pop_back();
      const std::uint32_t el_prime = results.back();
      results.pop_back();
      std::uint32_t norm_idx = 0U;
      const ClockStatus status =
          MakeNormEventSplit(out_arena, frame.base_val, el_prime, er_prime, norm_idx);
      if (status != ClockStatus::kOk) {
        return status;
      }
      results.push_back(norm_idx);
    }
  }
  out_root = results.back();
  return ClockStatus::kOk;
}

struct GrowCost {
  std::uint32_t splits = 0U;
  std::uint32_t depth = 0U;
};

// Prefers left on exact ties.
bool IsCostLessOrEqual(GrowCost a, GrowCost b) noexcept {
  if (a.splits != b.splits) {
    return a.splits < b.splits;
  }
  return a.depth <= b.depth;
}

ClockStatus GrowEventTree(const std::vector<IdNode>& id_nodes,
                          const std::vector<EventNode>& ev_nodes, std::vector<EventNode>& out_arena,
                          std::uint32_t& out_root) {
  enum class Phase : std::uint8_t {
    kEnter,
    kCombine,
  };
  enum class ChildMode : std::uint8_t {
    kRightOnly,
    kLeftOnly,
    kBoth,
  };
  struct GrowResult {
    std::uint32_t idx = 0U;
    GrowCost cost{};
  };
  struct Frame {
    std::uint32_t id_idx = 0U;
    std::uint32_t ev_idx = 0U;
    bool virtual_zero_leaf = false;
    std::uint64_t ancestor_sum = 0U;
    Phase phase = Phase::kEnter;
    ChildMode child_mode = ChildMode::kBoth;
    bool created_split = false;
    std::uint64_t base_val = 0U;
    std::uint32_t orig_left = 0U;
    std::uint32_t orig_right = 0U;
  };
  auto bump_cost = [](GrowCost cost, bool add_split, GrowCost& out_cost) -> ClockStatus {
    out_cost = cost;
    if (add_split && !CheckedAddU32(out_cost.splits, 1U, out_cost.splits)) {
      return ClockStatus::kItcLimitExceeded;
    }
    if (!CheckedAddU32(out_cost.depth, 1U, out_cost.depth)) {
      return ClockStatus::kItcLimitExceeded;
    }
    return ClockStatus::kOk;
  };

  std::vector<Frame> stack;
  std::vector<GrowResult> results;
  stack.push_back(Frame{0U, 0U, false, 0U, Phase::kEnter, ChildMode::kBoth, false, 0U, 0U, 0U});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    if (frame.phase == Phase::kEnter) {
      const IdNode id_node = id_nodes[frame.id_idx];
      const EventKind ev_kind =
          frame.virtual_zero_leaf ? EventKind::kLeaf : ev_nodes[frame.ev_idx].kind;
      const std::uint64_t ev_val = frame.virtual_zero_leaf ? 0U : ev_nodes[frame.ev_idx].val;
      const std::uint32_t ev_left = frame.virtual_zero_leaf ? 0U : ev_nodes[frame.ev_idx].left;
      const std::uint32_t ev_right = frame.virtual_zero_leaf ? 0U : ev_nodes[frame.ev_idx].right;

      if (id_node.kind == IdKind::kZero) {
        return ClockStatus::kAnonymousStamp;
      }
      if (id_node.kind == IdKind::kOne) {
        std::uint64_t base_val = ev_val;
        if (ev_kind == EventKind::kSplit) {
          // Unreachable after Fill(id, e) == e; handled safely if ever encountered.
          const ClockStatus max_status = ComputeMaxEventVal(ev_nodes, frame.ev_idx, base_val);
          if (max_status != ClockStatus::kOk) {
            return max_status;
          }
        }
        std::uint64_t next_val = 0U;
        std::uint64_t leaf_abs = 0U;
        std::uint64_t next_abs = 0U;
        if (!CheckedAddU64(base_val, 1U, next_val) ||
            !CheckedAddU64(frame.ancestor_sum, base_val, leaf_abs) ||
            !CheckedAddU64(leaf_abs, 1U, next_abs)) {
          return ClockStatus::kCounterOverflow;
        }
        std::uint32_t leaf_idx = 0U;
        const ClockStatus status =
            MakeEventNode(out_arena, EventNode{EventKind::kLeaf, next_val, 0U, 0U}, leaf_idx);
        if (status != ClockStatus::kOk) {
          return status;
        }
        results.push_back(GrowResult{leaf_idx, GrowCost{0U, 0U}});
        continue;
      }

      std::uint64_t child_ancestor = 0U;
      if (!CheckedAddU64(frame.ancestor_sum, ev_val, child_ancestor)) {
        return ClockStatus::kCounterOverflow;
      }
      const bool from_leaf = (ev_kind == EventKind::kLeaf);
      const bool left_zero = (id_nodes[id_node.left].kind == IdKind::kZero);
      const bool right_zero = (id_nodes[id_node.right].kind == IdKind::kZero);
      ChildMode mode = ChildMode::kBoth;
      if (left_zero) {
        mode = ChildMode::kRightOnly;
      } else if (right_zero) {
        mode = ChildMode::kLeftOnly;
      }

      stack.push_back(Frame{0U, 0U, from_leaf, 0U, Phase::kCombine, mode, from_leaf, ev_val,
                            ev_left, ev_right});
      if (mode == ChildMode::kRightOnly || mode == ChildMode::kBoth) {
        stack.push_back(Frame{id_node.right, ev_right, from_leaf, child_ancestor, Phase::kEnter,
                              ChildMode::kBoth, false, 0U, 0U, 0U});
      }
      if (mode == ChildMode::kLeftOnly || mode == ChildMode::kBoth) {
        stack.push_back(Frame{id_node.left, ev_left, from_leaf, child_ancestor, Phase::kEnter,
                              ChildMode::kBoth, false, 0U, 0U, 0U});
      }
    } else {
      auto make_untouched = [&](bool is_left, std::uint32_t& out_idx) -> ClockStatus {
        if (frame.virtual_zero_leaf) {
          return MakeEventNode(out_arena, EventNode{EventKind::kLeaf, 0U, 0U, 0U}, out_idx);
        }
        const std::uint32_t src_idx = is_left ? frame.orig_left : frame.orig_right;
        return CloneEventSubtree(ev_nodes, src_idx, std::nullopt, out_arena, out_idx);
      };

      std::uint32_t final_left = 0U;
      std::uint32_t final_right = 0U;
      GrowCost chosen_cost{};
      if (frame.child_mode == ChildMode::kRightOnly) {
        const GrowResult right_res = results.back();
        results.pop_back();
        const ClockStatus status = make_untouched(true, final_left);
        if (status != ClockStatus::kOk) {
          return status;
        }
        final_right = right_res.idx;
        chosen_cost = right_res.cost;
      } else if (frame.child_mode == ChildMode::kLeftOnly) {
        const GrowResult left_res = results.back();
        results.pop_back();
        final_left = left_res.idx;
        const ClockStatus status = make_untouched(false, final_right);
        if (status != ClockStatus::kOk) {
          return status;
        }
        chosen_cost = left_res.cost;
      } else {
        const GrowResult right_res = results.back();
        results.pop_back();
        const GrowResult left_res = results.back();
        results.pop_back();
        if (IsCostLessOrEqual(left_res.cost, right_res.cost)) {
          final_left = left_res.idx;
          const ClockStatus status = make_untouched(false, final_right);
          if (status != ClockStatus::kOk) {
            return status;
          }
          chosen_cost = left_res.cost;
        } else {
          const ClockStatus status = make_untouched(true, final_left);
          if (status != ClockStatus::kOk) {
            return status;
          }
          final_right = right_res.idx;
          chosen_cost = right_res.cost;
        }
      }

      std::uint32_t norm_idx = 0U;
      ClockStatus status =
          MakeNormEventSplit(out_arena, frame.base_val, final_left, final_right, norm_idx);
      if (status != ClockStatus::kOk) {
        return status;
      }
      GrowCost total_cost{};
      status = bump_cost(chosen_cost, frame.created_split, total_cost);
      if (status != ClockStatus::kOk) {
        return status;
      }
      results.push_back(GrowResult{norm_idx, total_cost});
    }
  }
  out_root = results.back().idx;
  return ClockStatus::kOk;
}

}  // namespace

std::string_view ToString(ClockStatus status) noexcept {
  switch (status) {
    case ClockStatus::kOk:
      return "ok";
    case ClockStatus::kInvalidActorId:
      return "invalid_actor_id";
    case ClockStatus::kActorLimitExceeded:
      return "actor_limit_exceeded";
    case ClockStatus::kCounterOverflow:
      return "counter_overflow";
    case ClockStatus::kOverlappingIds:
      return "overlapping_ids";
    case ClockStatus::kAnonymousStamp:
      return "anonymous_stamp";
    case ClockStatus::kItcLimitExceeded:
      return "itc_limit_exceeded";
    case ClockStatus::kMalformedEncoding:
      return "malformed_encoding";
    case ClockStatus::kNonCanonicalEncoding:
      return "non_canonical_encoding";
  }
  return "malformed_encoding";
}

ClockStatus VectorClock::Tick(ActorId actor_id, std::size_t max_actors) {
  if (actor_id == 0U) {
    return ClockStatus::kInvalidActorId;
  }
  const auto it =
      std::lower_bound(entries_.begin(), entries_.end(), actor_id,
                       [](const Entry& entry, ActorId target) { return entry.first < target; });
  if (it != entries_.end() && it->first == actor_id) {
    if (it->second == std::numeric_limits<std::uint64_t>::max()) {
      return ClockStatus::kCounterOverflow;
    }
    ++(it->second);
    return ClockStatus::kOk;
  }
  if (entries_.size() >= max_actors) {
    return ClockStatus::kActorLimitExceeded;
  }
  entries_.insert(it, Entry{actor_id, 1U});
  return ClockStatus::kOk;
}

ClockStatus VectorClock::Merge(const VectorClock& other, std::size_t max_actors) {
  std::vector<Entry> merged;
  const std::size_t reserve_hint =
      (other.entries_.size() <= max_actors && entries_.size() <= max_actors - other.entries_.size())
          ? (entries_.size() + other.entries_.size())
          : max_actors;
  merged.reserve(reserve_hint);

  std::size_t i = 0U;
  std::size_t j = 0U;
  while (i < entries_.size() && j < other.entries_.size()) {
    if (merged.size() >= max_actors) {
      return ClockStatus::kActorLimitExceeded;
    }
    if (entries_[i].first < other.entries_[j].first) {
      merged.push_back(entries_[i]);
      ++i;
    } else if (other.entries_[j].first < entries_[i].first) {
      merged.push_back(other.entries_[j]);
      ++j;
    } else {
      merged.emplace_back(entries_[i].first,
                          std::max(entries_[i].second, other.entries_[j].second));
      ++i;
      ++j;
    }
  }
  while (i < entries_.size()) {
    if (merged.size() >= max_actors) {
      return ClockStatus::kActorLimitExceeded;
    }
    merged.push_back(entries_[i]);
    ++i;
  }
  while (j < other.entries_.size()) {
    if (merged.size() >= max_actors) {
      return ClockStatus::kActorLimitExceeded;
    }
    merged.push_back(other.entries_[j]);
    ++j;
  }

  entries_ = std::move(merged);
  return ClockStatus::kOk;
}

std::uint64_t VectorClock::Get(ActorId actor_id) const noexcept {
  if (actor_id == 0U) {
    return 0U;
  }
  const auto it =
      std::lower_bound(entries_.begin(), entries_.end(), actor_id,
                       [](const Entry& entry, ActorId target) { return entry.first < target; });
  if (it == entries_.end() || it->first != actor_id) {
    return 0U;
  }
  return it->second;
}

bool VectorClock::Equal(const VectorClock& a, const VectorClock& b) noexcept {
  return a.entries_ == b.entries_;
}

bool VectorClock::LessOrEqual(const VectorClock& a, const VectorClock& b) noexcept {
  if (a.entries_.size() > b.entries_.size()) {
    return false;
  }
  std::size_t i = 0U;
  std::size_t j = 0U;
  while (i < a.entries_.size()) {
    while (j < b.entries_.size() && b.entries_[j].first < a.entries_[i].first) {
      ++j;
    }
    if (j == b.entries_.size() || b.entries_[j].first != a.entries_[i].first ||
        a.entries_[i].second > b.entries_[j].second) {
      return false;
    }
    ++i;
    ++j;
  }
  return true;
}

bool VectorClock::HappensBefore(const VectorClock& a, const VectorClock& b) noexcept {
  return LessOrEqual(a, b) && !Equal(a, b);
}

bool VectorClock::IsConcurrent(const VectorClock& a, const VectorClock& b) noexcept {
  return !LessOrEqual(a, b) && !LessOrEqual(b, a);
}

std::vector<std::uint8_t> VectorClock::Encode() const {
  std::vector<std::uint8_t> out;
  out.reserve(4U + entries_.size() * 16U);
  WriteU32Le(out, static_cast<std::uint32_t>(entries_.size()));
  for (const auto& [actor_id, counter] : entries_) {
    WriteU64Le(out, actor_id);
    WriteU64Le(out, counter);
  }
  return out;
}

ClockStatus VectorClock::Decode(std::span<const std::uint8_t> bytes, VectorClock& out,
                                std::size_t max_actors) {
  if (bytes.size() < 4U) {
    return ClockStatus::kMalformedEncoding;
  }
  const std::uint32_t count = ReadU32Le(bytes, 0U);
  const std::uint64_t expected_size = 4ULL + static_cast<std::uint64_t>(count) * 16ULL;
  if (expected_size != static_cast<std::uint64_t>(bytes.size())) {
    return ClockStatus::kMalformedEncoding;
  }
  if (static_cast<std::size_t>(count) > max_actors) {
    return ClockStatus::kActorLimitExceeded;
  }
  std::vector<Entry> decoded;
  decoded.reserve(static_cast<std::size_t>(count));
  ActorId prev_actor = 0U;
  bool has_prev = false;
  for (std::uint32_t i = 0U; i < count; ++i) {
    const std::size_t offset = 4U + static_cast<std::size_t>(i) * 16U;
    const ActorId actor_id = ReadU64Le(bytes, offset);
    const std::uint64_t counter = ReadU64Le(bytes, offset + 8U);
    if (actor_id == 0U || counter == 0U) {
      return ClockStatus::kNonCanonicalEncoding;
    }
    if (has_prev && actor_id <= prev_actor) {
      return ClockStatus::kNonCanonicalEncoding;
    }
    prev_actor = actor_id;
    has_prev = true;
    decoded.emplace_back(actor_id, counter);
  }
  out.entries_ = std::move(decoded);
  return ClockStatus::kOk;
}

IntervalTreeClock::IntervalTreeClock()
    : id_nodes_{IdNode{IdKind::kZero, 0U, 0U}},
      event_nodes_{EventNode{EventKind::kLeaf, 0U, 0U, 0U}} {}

IntervalTreeClock IntervalTreeClock::Seed() {
  IntervalTreeClock clock;
  clock.id_nodes_[0].kind = IdKind::kOne;
  return clock;
}

IntervalTreeClock IntervalTreeClock::Peek() const {
  IntervalTreeClock snapshot;
  if (!event_nodes_.empty()) {
    snapshot.event_nodes_ = event_nodes_;
  }
  return snapshot;
}

bool IntervalTreeClock::IsAnonymous() const noexcept {
  return id_nodes_.empty() || id_nodes_[0].kind == IdKind::kZero;
}

ClockStatus IntervalTreeClock::Fork(IntervalTreeClock& out_left, IntervalTreeClock& out_right,
                                    const ItcLimits& limits) const {
  if (IsAnonymous()) {
    return ClockStatus::kAnonymousStamp;
  }
  ClockStatus status = ValidateId(id_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }
  status = ValidateEvent(event_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }

  std::vector<IdNode> left_arena;
  std::vector<IdNode> right_arena;
  std::uint32_t left_root = 0U;
  std::uint32_t right_root = 0U;
  status = SplitIdTrees(id_nodes_, left_arena, left_root, right_arena, right_root);
  if (status != ClockStatus::kOk) {
    return status;
  }

  std::vector<IdNode> left_compact;
  std::vector<IdNode> right_compact;
  status = CompactId(left_arena, left_root, limits, left_compact);
  if (status != ClockStatus::kOk) {
    return status;
  }
  status = CompactId(right_arena, right_root, limits, right_compact);
  if (status != ClockStatus::kOk) {
    return status;
  }

  IntervalTreeClock next_left;
  IntervalTreeClock next_right;
  next_left.id_nodes_ = std::move(left_compact);
  next_left.event_nodes_ = event_nodes_;
  next_right.id_nodes_ = std::move(right_compact);
  next_right.event_nodes_ = event_nodes_;

  out_left = std::move(next_left);
  out_right = std::move(next_right);
  return ClockStatus::kOk;
}

ClockStatus IntervalTreeClock::Join(const IntervalTreeClock& other, const ItcLimits& limits) {
  ClockStatus status = ValidateId(id_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }
  status = ValidateId(other.id_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }
  status = ValidateEvent(event_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }
  status = ValidateEvent(other.event_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }

  std::vector<IdNode> id_arena;
  std::uint32_t id_root = 0U;
  status = SumIdTrees(id_nodes_, other.id_nodes_, id_arena, id_root);
  if (status != ClockStatus::kOk) {
    return status;
  }
  std::vector<IdNode> id_compact;
  status = CompactId(id_arena, id_root, limits, id_compact);
  if (status != ClockStatus::kOk) {
    return status;
  }

  std::vector<EventNode> ev_arena;
  std::uint32_t ev_root = 0U;
  status = JoinEventTrees(event_nodes_, other.event_nodes_, ev_arena, ev_root);
  if (status != ClockStatus::kOk) {
    return status;
  }
  std::vector<EventNode> ev_compact;
  status = CompactEvent(ev_arena, ev_root, limits, ev_compact);
  if (status != ClockStatus::kOk) {
    return status;
  }

  id_nodes_ = std::move(id_compact);
  event_nodes_ = std::move(ev_compact);
  return ClockStatus::kOk;
}

ClockStatus IntervalTreeClock::Event(const ItcLimits& limits) {
  if (IsAnonymous()) {
    return ClockStatus::kAnonymousStamp;
  }
  ClockStatus status = ValidateId(id_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }
  status = ValidateEvent(event_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }

  std::vector<EventNode> filled_arena;
  std::uint32_t filled_root = 0U;
  status = FillEventTree(id_nodes_, event_nodes_, filled_arena, filled_root);
  if (status != ClockStatus::kOk) {
    return status;
  }
  std::vector<EventNode> filled_compact;
  status = CompactEvent(filled_arena, filled_root, limits, filled_compact);
  if (status != ClockStatus::kOk) {
    return status;
  }
  if (filled_compact != event_nodes_) {
    event_nodes_ = std::move(filled_compact);
    return ClockStatus::kOk;
  }

  std::vector<EventNode> grown_arena;
  std::uint32_t grown_root = 0U;
  status = GrowEventTree(id_nodes_, event_nodes_, grown_arena, grown_root);
  if (status != ClockStatus::kOk) {
    return status;
  }
  std::vector<EventNode> grown_compact;
  status = CompactEvent(grown_arena, grown_root, limits, grown_compact);
  if (status != ClockStatus::kOk) {
    return status;
  }
  event_nodes_ = std::move(grown_compact);
  return ClockStatus::kOk;
}

bool IntervalTreeClock::EqualEvent(const IntervalTreeClock& a,
                                   const IntervalTreeClock& b) noexcept {
  return a.event_nodes_ == b.event_nodes_;
}

bool IntervalTreeClock::EqualStamp(const IntervalTreeClock& a,
                                   const IntervalTreeClock& b) noexcept {
  return a.id_nodes_ == b.id_nodes_ && a.event_nodes_ == b.event_nodes_;
}

bool IntervalTreeClock::LessOrEqual(const IntervalTreeClock& a, const IntervalTreeClock& b) {
  if (a.event_nodes_.empty() || b.event_nodes_.empty()) {
    return false;
  }
  struct Frame {
    std::uint32_t idx_a = 0U;
    std::uint64_t base_a = 0U;
    std::uint32_t idx_b = 0U;
    std::uint64_t base_b = 0U;
  };
  std::vector<Frame> stack;
  stack.push_back(Frame{0U, 0U, 0U, 0U});
  while (!stack.empty()) {
    const Frame frame = stack.back();
    stack.pop_back();
    const EventNode& node_a = a.event_nodes_[frame.idx_a];
    const EventNode& node_b = b.event_nodes_[frame.idx_b];
    std::uint64_t abs_a = 0U;
    std::uint64_t abs_b = 0U;
    if (!CheckedAddU64(frame.base_a, node_a.val, abs_a) ||
        !CheckedAddU64(frame.base_b, node_b.val, abs_b)) {
      return false;
    }
    if (abs_a > abs_b) {
      return false;
    }
    if (node_a.kind == EventKind::kLeaf) {
      // Normalized Event trees satisfy min_val(node_b) == node_b.val, so
      // abs_a <= abs_b suffices for both Leaf and Split targets.
      continue;
    }
    if (node_b.kind == EventKind::kLeaf) {
      stack.push_back(Frame{node_a.right, abs_a, frame.idx_b, frame.base_b});
      stack.push_back(Frame{node_a.left, abs_a, frame.idx_b, frame.base_b});
    } else {
      stack.push_back(Frame{node_a.right, abs_a, node_b.right, abs_b});
      stack.push_back(Frame{node_a.left, abs_a, node_b.left, abs_b});
    }
  }
  return true;
}

bool IntervalTreeClock::HappensBefore(const IntervalTreeClock& a, const IntervalTreeClock& b) {
  return LessOrEqual(a, b) && !EqualEvent(a, b);
}

bool IntervalTreeClock::IsConcurrent(const IntervalTreeClock& a, const IntervalTreeClock& b) {
  return !LessOrEqual(a, b) && !LessOrEqual(b, a);
}

std::size_t IntervalTreeClock::IdDepth() const {
  return ComputeIdDepth(id_nodes_);
}

std::size_t IntervalTreeClock::EventDepth() const {
  return ComputeEventDepth(event_nodes_);
}

ClockStatus IntervalTreeClock::Encode(std::vector<std::uint8_t>& out,
                                      const ItcLimits& limits) const {
  ClockStatus status = ValidateId(id_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }
  status = ValidateEvent(event_nodes_, limits);
  if (status != ClockStatus::kOk) {
    return status;
  }

  std::vector<std::uint8_t> encoded;
  encoded.reserve(1U + id_nodes_.size() + event_nodes_.size() * 2U);
  encoded.push_back(kItcWireVersion);

  std::vector<std::uint32_t> id_stack;
  id_stack.push_back(0U);
  while (!id_stack.empty()) {
    const std::uint32_t idx = id_stack.back();
    id_stack.pop_back();
    const IdNode& node = id_nodes_[idx];
    switch (node.kind) {
      case IdKind::kZero:
        encoded.push_back(kItcIdZeroTag);
        break;
      case IdKind::kOne:
        encoded.push_back(kItcIdOneTag);
        break;
      case IdKind::kSplit:
        encoded.push_back(kItcIdSplitTag);
        id_stack.push_back(node.right);
        id_stack.push_back(node.left);
        break;
    }
  }

  std::vector<std::uint32_t> ev_stack;
  ev_stack.push_back(0U);
  while (!ev_stack.empty()) {
    const std::uint32_t idx = ev_stack.back();
    ev_stack.pop_back();
    const EventNode& node = event_nodes_[idx];
    switch (node.kind) {
      case EventKind::kLeaf:
        encoded.push_back(kItcEventLeafTag);
        EncodeUleb128(node.val, encoded);
        break;
      case EventKind::kSplit:
        encoded.push_back(kItcEventSplitTag);
        EncodeUleb128(node.val, encoded);
        ev_stack.push_back(node.right);
        ev_stack.push_back(node.left);
        break;
    }
  }

  out = std::move(encoded);
  return ClockStatus::kOk;
}

ClockStatus IntervalTreeClock::Decode(std::span<const std::uint8_t> bytes, IntervalTreeClock& out,
                                      const ItcLimits& limits) {
  if (bytes.empty() || bytes[0] != kItcWireVersion) {
    return ClockStatus::kMalformedEncoding;
  }
  if (limits.max_nodes == 0U) {
    return ClockStatus::kItcLimitExceeded;
  }

  std::size_t pos = 1U;

  std::vector<IdNode> decoded_ids;
  struct IdSlot {
    std::uint32_t parent = kNoParent;
    bool is_right = false;
    std::size_t depth = 0U;
  };
  std::vector<IdSlot> id_stack;
  id_stack.push_back(IdSlot{kNoParent, false, 0U});
  while (!id_stack.empty()) {
    const IdSlot slot = id_stack.back();
    id_stack.pop_back();
    if (slot.depth > limits.max_depth || decoded_ids.size() >= limits.max_nodes ||
        decoded_ids.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return ClockStatus::kItcLimitExceeded;
    }
    if (pos >= bytes.size()) {
      return ClockStatus::kMalformedEncoding;
    }
    const std::uint8_t tag = bytes[pos++];
    if (tag > kItcIdSplitTag) {
      return ClockStatus::kMalformedEncoding;
    }
    const auto idx = static_cast<std::uint32_t>(decoded_ids.size());
    decoded_ids.push_back(IdNode{static_cast<IdKind>(tag), 0U, 0U});
    if (slot.parent != kNoParent) {
      if (slot.is_right) {
        decoded_ids[slot.parent].right = idx;
      } else {
        decoded_ids[slot.parent].left = idx;
      }
    }
    if (tag == kItcIdSplitTag) {
      if (slot.depth >= limits.max_depth) {
        return ClockStatus::kItcLimitExceeded;
      }
      id_stack.push_back(IdSlot{idx, true, slot.depth + 1U});
      id_stack.push_back(IdSlot{idx, false, slot.depth + 1U});
    }
  }

  std::vector<EventNode> decoded_events;
  struct EventSlot {
    std::uint32_t parent = kNoParent;
    bool is_right = false;
    std::size_t depth = 0U;
    std::uint64_t ancestor_sum = 0U;
  };
  std::vector<EventSlot> ev_stack;
  ev_stack.push_back(EventSlot{kNoParent, false, 0U, 0U});
  while (!ev_stack.empty()) {
    const EventSlot slot = ev_stack.back();
    ev_stack.pop_back();
    if (slot.depth > limits.max_depth || decoded_events.size() >= limits.max_nodes ||
        decoded_events.size() >= std::numeric_limits<std::uint32_t>::max()) {
      return ClockStatus::kItcLimitExceeded;
    }
    if (pos >= bytes.size()) {
      return ClockStatus::kMalformedEncoding;
    }
    const std::uint8_t tag = bytes[pos++];
    if (tag > kItcEventSplitTag) {
      return ClockStatus::kMalformedEncoding;
    }
    std::uint64_t val = 0U;
    const ClockStatus uleb_status = DecodeUleb128(bytes, pos, val);
    if (uleb_status != ClockStatus::kOk) {
      return uleb_status;
    }
    std::uint64_t path_sum = 0U;
    if (!CheckedAddU64(slot.ancestor_sum, val, path_sum)) {
      return ClockStatus::kCounterOverflow;
    }
    const auto idx = static_cast<std::uint32_t>(decoded_events.size());
    decoded_events.push_back(EventNode{static_cast<EventKind>(tag), val, 0U, 0U});
    if (slot.parent != kNoParent) {
      if (slot.is_right) {
        decoded_events[slot.parent].right = idx;
      } else {
        decoded_events[slot.parent].left = idx;
      }
    }
    if (tag == kItcEventSplitTag) {
      if (slot.depth >= limits.max_depth) {
        return ClockStatus::kItcLimitExceeded;
      }
      ev_stack.push_back(EventSlot{idx, true, slot.depth + 1U, path_sum});
      ev_stack.push_back(EventSlot{idx, false, slot.depth + 1U, path_sum});
    }
  }

  if (pos != bytes.size()) {
    return ClockStatus::kMalformedEncoding;
  }

  for (const IdNode& node : decoded_ids) {
    if (node.kind == IdKind::kSplit) {
      const IdKind lk = decoded_ids[node.left].kind;
      const IdKind rk = decoded_ids[node.right].kind;
      if ((lk == IdKind::kZero && rk == IdKind::kZero) ||
          (lk == IdKind::kOne && rk == IdKind::kOne)) {
        return ClockStatus::kNonCanonicalEncoding;
      }
    }
  }

  for (const EventNode& node : decoded_events) {
    if (node.kind == EventKind::kSplit) {
      const EventNode& left_child = decoded_events[node.left];
      const EventNode& right_child = decoded_events[node.right];
      if (left_child.kind == EventKind::kLeaf && right_child.kind == EventKind::kLeaf &&
          left_child.val == right_child.val) {
        return ClockStatus::kNonCanonicalEncoding;
      }
      if (std::min(left_child.val, right_child.val) != 0U) {
        return ClockStatus::kNonCanonicalEncoding;
      }
    }
  }

  out.id_nodes_ = std::move(decoded_ids);
  out.event_nodes_ = std::move(decoded_events);
  return ClockStatus::kOk;
}

std::string_view ToString(CutStatus status) noexcept {
  switch (status) {
    case CutStatus::kConsistent:
      return "consistent";
    case CutStatus::kConsistentWithGap:
      return "consistent_with_gap";
    case CutStatus::kInconsistent:
      return "inconsistent";
  }
  return "inconsistent";
}

CutCheckResult IsConsistentCut(std::span<const CutEventView> events,
                               std::span<const EventId> cut_ids) {
  CutCheckResult result;
  std::unordered_map<EventId, std::size_t> id_to_index;
  id_to_index.reserve(events.size());
  bool trace_has_gap = false;

  for (std::size_t i = 0U; i < events.size(); ++i) {
    const CutEventView& ev = events[i];
    if (ev.is_discontinuity_gap) {
      trace_has_gap = true;
    }
    const auto [it, inserted] = id_to_index.emplace(ev.event_id, i);
    if (!inserted) {
      result.status = CutStatus::kInconsistent;
      result.code = "duplicate_event_id";
      result.message = "trace contains duplicate event_id";
      result.offending_event_id = ev.event_id;
      result.trace_has_unscoped_gap = trace_has_gap;
      return result;
    }
  }

  result.trace_has_unscoped_gap = trace_has_gap;

  std::vector<bool> in_cut(events.size(), false);
  std::vector<std::size_t> cut_indices;
  cut_indices.reserve(cut_ids.size());
  bool cut_contains_gap = false;

  for (const EventId cut_id : cut_ids) {
    const auto it = id_to_index.find(cut_id);
    if (it == id_to_index.end()) {
      result.status = CutStatus::kInconsistent;
      result.code = "unknown_cut_event_id";
      result.message = "cut references unknown event_id";
      result.offending_event_id = cut_id;
      return result;
    }
    const std::size_t idx = it->second;
    if (in_cut[idx]) {
      result.status = CutStatus::kInconsistent;
      result.code = "duplicate_cut_event_id";
      result.message = "cut contains duplicate event_id";
      result.offending_event_id = cut_id;
      result.cut_contains_gap = cut_contains_gap;
      return result;
    }
    in_cut[idx] = true;
    cut_indices.push_back(idx);
    if (events[idx].is_discontinuity_gap) {
      cut_contains_gap = true;
    }
  }
  result.cut_contains_gap = cut_contains_gap;

  struct ActorMaxInfo {
    std::uint64_t max_seq = 0U;
    EventId max_event_id = 0U;
  };
  std::unordered_map<ActorId, ActorMaxInfo> max_seq_in_cut;
  std::unordered_map<ActorId, std::uint64_t> max_vc_in_cut;
  std::vector<std::size_t> cut_vc_indices;
  std::vector<std::size_t> cut_itc_indices;

  for (const std::size_t idx : cut_indices) {
    const CutEventView& ev = events[idx];
    const auto [actor_it, inserted] =
        max_seq_in_cut.emplace(ev.actor_id, ActorMaxInfo{ev.seq_in_actor, ev.event_id});
    if (!inserted && ev.seq_in_actor > actor_it->second.max_seq) {
      actor_it->second.max_seq = ev.seq_in_actor;
      actor_it->second.max_event_id = ev.event_id;
    }
    if (ev.vector_clock.has_value()) {
      cut_vc_indices.push_back(idx);
      for (const auto& [actor_id, counter] : ev.vector_clock->Entries()) {
        const auto [vc_it, vc_inserted] = max_vc_in_cut.emplace(actor_id, counter);
        if (!vc_inserted && counter > vc_it->second) {
          vc_it->second = counter;
        }
      }
    }
    if (ev.itc_clock.has_value()) {
      cut_itc_indices.push_back(idx);
    }
  }

  // Check unexplained missing leading or intermediate sequence numbers up to each
  // actor's max seq_in_actor in the cut. Discontinuity gaps cover [first_dropped_seq, seq].
  std::unordered_map<ActorId, std::vector<std::pair<std::uint64_t, std::uint64_t>>> actor_ranges;
  actor_ranges.reserve(max_seq_in_cut.size());
  for (const CutEventView& ev : events) {
    const auto actor_it = max_seq_in_cut.find(ev.actor_id);
    if (actor_it == max_seq_in_cut.end() || ev.seq_in_actor > actor_it->second.max_seq) {
      continue;
    }
    std::uint64_t range_start = ev.seq_in_actor;
    if (ev.is_discontinuity_gap && ev.first_dropped_seq >= 1U &&
        ev.first_dropped_seq <= ev.seq_in_actor) {
      range_start = ev.first_dropped_seq;
    }
    actor_ranges[ev.actor_id].emplace_back(range_start, ev.seq_in_actor);
  }
  bool missing_leading_seq = false;
  for (const auto& [actor_id, max_info] : max_seq_in_cut) {
    if (max_info.max_seq == 0U) {
      missing_leading_seq = true;
      break;
    }
    const auto range_it = actor_ranges.find(actor_id);
    if (range_it == actor_ranges.end() || range_it->second.empty()) {
      missing_leading_seq = true;
      break;
    }
    std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges = range_it->second;
    std::sort(ranges.begin(), ranges.end());
    std::uint64_t expected_next = 1U;
    bool covered = false;
    for (const auto& [start, end] : ranges) {
      if (start > expected_next) {
        missing_leading_seq = true;
        break;
      }
      if (end >= max_info.max_seq) {
        covered = true;
        break;
      }
      if (end >= expected_next) {
        expected_next = end + 1U;
      }
    }
    if (!covered && !missing_leading_seq && expected_next <= max_info.max_seq) {
      missing_leading_seq = true;
    }
    if (missing_leading_seq) {
      break;
    }
  }
  result.missing_leading_seq = missing_leading_seq;

  // Rule 2: causal-edge closure.
  for (const std::size_t idx : cut_indices) {
    const CutEventView& ev = events[idx];
    for (const EventId dep_id : ev.causal_deps) {
      const auto dep_it = id_to_index.find(dep_id);
      if (dep_it == id_to_index.end()) {
        result.status = CutStatus::kInconsistent;
        result.code = "missing_causal_dep";
        result.message = "event in cut references causal dependency absent from trace";
        result.offending_event_id = ev.event_id;
        result.missing_or_earlier_event_id = dep_id;
        result.missing_dep_with_trace_gap = trace_has_gap;
        return result;
      }
      if (!in_cut[dep_it->second]) {
        result.status = CutStatus::kInconsistent;
        result.code = "causal_dep_outside_cut";
        result.message = "causal dependency of event in cut is not included in cut";
        result.offending_event_id = ev.event_id;
        result.missing_or_earlier_event_id = dep_id;
        return result;
      }
    }
  }

  // Rule 3: program-order closure.
  for (std::size_t i = 0U; i < events.size(); ++i) {
    if (in_cut[i]) {
      continue;
    }
    const CutEventView& ev = events[i];
    const auto actor_it = max_seq_in_cut.find(ev.actor_id);
    if (actor_it != max_seq_in_cut.end() && ev.seq_in_actor < actor_it->second.max_seq) {
      result.status = CutStatus::kInconsistent;
      result.code = "program_order_violation";
      result.message = "earlier event from same actor is excluded from cut";
      result.offending_event_id = actor_it->second.max_event_id;
      result.missing_or_earlier_event_id = ev.event_id;
      return result;
    }
  }

  // Rule 4: pairwise clock happens-before closure (no join(C) shortcut).
  for (std::size_t i = 0U; i < events.size(); ++i) {
    if (in_cut[i]) {
      continue;
    }
    const CutEventView& candidate = events[i];

    if (candidate.vector_clock.has_value() && !cut_vc_indices.empty()) {
      bool can_prune = false;
      for (const auto& [actor_id, counter] : candidate.vector_clock->Entries()) {
        const auto max_it = max_vc_in_cut.find(actor_id);
        if (max_it == max_vc_in_cut.end() || counter > max_it->second) {
          can_prune = true;
          break;
        }
      }
      if (!can_prune) {
        for (const std::size_t cut_idx : cut_vc_indices) {
          if (VectorClock::HappensBefore(*candidate.vector_clock, *events[cut_idx].vector_clock)) {
            result.status = CutStatus::kInconsistent;
            result.code = "clock_order_violation";
            result.message = "event with earlier vector clock is excluded from cut";
            result.offending_event_id = events[cut_idx].event_id;
            result.missing_or_earlier_event_id = candidate.event_id;
            return result;
          }
        }
      }
    }

    if (candidate.itc_clock.has_value() && !cut_itc_indices.empty()) {
      for (const std::size_t cut_idx : cut_itc_indices) {
        if (IntervalTreeClock::HappensBefore(*candidate.itc_clock, *events[cut_idx].itc_clock)) {
          result.status = CutStatus::kInconsistent;
          result.code = "clock_order_violation";
          result.message = "event with earlier interval tree clock is excluded from cut";
          result.offending_event_id = events[cut_idx].event_id;
          result.missing_or_earlier_event_id = candidate.event_id;
          return result;
        }
      }
    }
  }

  if (cut_contains_gap || missing_leading_seq || trace_has_gap) {
    result.status = CutStatus::kConsistentWithGap;
    result.code = "consistent_with_gap";
    result.message =
        "cut satisfies recorded closure rules, but discontinuity or missing sequence "
        "was observed";
    return result;
  }

  result.status = CutStatus::kConsistent;
  result.code = "consistent";
  result.message = "cut satisfies causal, program-order, and clock closure without gaps";
  return result;
}

}  // namespace replayfold
