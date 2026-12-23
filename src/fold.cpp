#include "replayfold/fold.hpp"

#include "replayfold/causal_clock.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/merkle.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace replayfold {
namespace {

inline constexpr std::uint32_t kSymKindMask = 0xC0000000U;
inline constexpr std::uint32_t kSymIndexMask = 0x3FFFFFFFU;
inline constexpr std::uint32_t kSymTemplateTag = 0x00000000U;
inline constexpr std::uint32_t kSymRuleTag = 0x40000000U;
inline constexpr std::uint32_t kSymLiteralTag = 0x80000000U;
inline constexpr std::uint32_t kMaxSymIndex = 0x3FFFFFFFU;

inline constexpr std::size_t kMinBlockEvents = 64U;
inline constexpr std::size_t kMaxBlockEvents = 65536U;
inline constexpr std::size_t kInlineActorLimit = 16U;
inline constexpr std::size_t kMaxTemplateInlineBytes = 4096U;
inline constexpr std::uint64_t kMaxRftfFileBytes = 1024ULL * 1024ULL * 1024ULL;
inline constexpr std::size_t kMaxRftfChunkPayloadBytes = 256ULL * 1024ULL * 1024ULL;

Verdict SetError(Verdict verdict, Diagnostic& error, std::string code, std::string message,
                 EventId event_id = 0ULL) {
  error.code = std::move(code);
  error.message = std::move(message);
  error.line = 0U;
  error.col = 0U;
  error.event_id = event_id;
  return verdict;
}

bool IsPowerOfTwo(std::size_t value) noexcept {
  return value != 0U && (value & (value - 1U)) == 0U;
}

bool CheckedAddU64(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
  if (a > std::numeric_limits<std::uint64_t>::max() - b) {
    return false;
  }
  out = a + b;
  return true;
}

std::uint64_t SatAddU64(std::uint64_t a, std::uint64_t b, bool& overflow) noexcept {
  if (a > std::numeric_limits<std::uint64_t>::max() - b) {
    overflow = true;
    return std::numeric_limits<std::uint64_t>::max();
  }
  return a + b;
}

std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint32_t>(p[0]) |
                                    (static_cast<std::uint32_t>(p[1]) << 8U));
}

std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

std::uint64_t ReadLe64(const std::uint8_t* p) noexcept {
  return static_cast<std::uint64_t>(ReadLe32(p)) |
         (static_cast<std::uint64_t>(ReadLe32(p + 4U)) << 32U);
}

void WriteLe16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
}

void WriteLe32(std::uint8_t* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
}

void WriteLe64(std::uint8_t* p, std::uint64_t v) noexcept {
  WriteLe32(p, static_cast<std::uint32_t>(v & 0xFFFFFFFFULL));
  WriteLe32(p + 4U, static_cast<std::uint32_t>((v >> 32U) & 0xFFFFFFFFULL));
}

void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
  std::uint8_t buf[4];
  WriteLe32(buf, v);
  out.insert(out.end(), buf, buf + 4);
}

void AppendLe64(std::vector<std::uint8_t>& out, std::uint64_t v) {
  std::uint8_t buf[8];
  WriteLe64(buf, v);
  out.insert(out.end(), buf, buf + 8);
}

void AppendUleb128(std::vector<std::uint8_t>& out, std::uint64_t v) {
  do {
    std::uint8_t b = static_cast<std::uint8_t>(v & 0x7FU);
    v >>= 7U;
    if (v != 0ULL) {
      b = static_cast<std::uint8_t>(b | 0x80U);
    }
    out.push_back(b);
  } while (v != 0ULL);
}

std::uint64_t ZigZagEncodeU64(std::uint64_t v) noexcept {
  return (v << 1U) ^ (0ULL - (v >> 63U));
}

std::uint64_t ZigZagDecodeU64(std::uint64_t z) noexcept {
  return (z >> 1U) ^ (0ULL - (z & 1ULL));
}

void AppendZigZag(std::vector<std::uint8_t>& out, std::uint64_t v) {
  AppendUleb128(out, ZigZagEncodeU64(v));
}

class ByteReader {
public:
  explicit ByteReader(std::span<const std::uint8_t> data) noexcept : data_(data) {}

  std::size_t Remaining() const noexcept {
    return data_.size() - pos_;
  }

  bool ReadU8(std::uint8_t& out) noexcept {
    if (Remaining() < 1U) {
      return false;
    }
    out = data_[pos_++];
    return true;
  }

  bool ReadU16(std::uint16_t& out) noexcept {
    if (Remaining() < 2U) {
      return false;
    }
    out = ReadLe16(data_.data() + pos_);
    pos_ += 2U;
    return true;
  }

  bool ReadU32(std::uint32_t& out) noexcept {
    if (Remaining() < 4U) {
      return false;
    }
    out = ReadLe32(data_.data() + pos_);
    pos_ += 4U;
    return true;
  }

  bool ReadU64(std::uint64_t& out) noexcept {
    if (Remaining() < 8U) {
      return false;
    }
    out = ReadLe64(data_.data() + pos_);
    pos_ += 8U;
    return true;
  }

  bool ReadUleb128(std::uint64_t& out) noexcept {
    std::uint64_t value = 0ULL;
    unsigned shift = 0U;
    for (int i = 0; i < 10; ++i) {
      std::uint8_t b = 0U;
      if (!ReadU8(b)) {
        return false;
      }
      const std::uint64_t payload = static_cast<std::uint64_t>(b & 0x7FU);
      const bool more = (b & 0x80U) != 0U;
      if (i == 9 && (more || payload > 1ULL)) {
        return false;
      }
      if (i > 0 && !more && b == 0U) {
        return false;
      }
      value |= (payload << shift);
      if (!more) {
        out = value;
        return true;
      }
      shift += 7U;
    }
    return false;
  }

  bool ReadZigZag(std::uint64_t& out) noexcept {
    std::uint64_t z = 0ULL;
    if (!ReadUleb128(z)) {
      return false;
    }
    out = ZigZagDecodeU64(z);
    return true;
  }

  bool ReadBytes(std::size_t n, std::vector<std::uint8_t>& out) {
    if (Remaining() < n) {
      return false;
    }
    out.assign(data_.data() + pos_, data_.data() + pos_ + n);
    pos_ += n;
    return true;
  }

  bool ReadFixed(std::uint8_t* dst, std::size_t n) noexcept {
    if (Remaining() < n) {
      return false;
    }
    std::memcpy(dst, data_.data() + pos_, n);
    pos_ += n;
    return true;
  }

  bool ReadString(std::size_t n, std::string& out) {
    if (Remaining() < n) {
      return false;
    }
    out.assign(reinterpret_cast<const char*>(data_.data() + pos_), n);
    pos_ += n;
    return true;
  }

private:
  std::span<const std::uint8_t> data_;
  std::size_t pos_ = 0U;
};

void AppendBytesPrefixed(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> bytes) {
  AppendLe32(out, static_cast<std::uint32_t>(bytes.size()));
  out.insert(out.end(), bytes.begin(), bytes.end());
}

void AppendStringPrefixed(std::vector<std::uint8_t>& out, std::string_view text) {
  AppendLe32(out, static_cast<std::uint32_t>(text.size()));
  for (const char ch : text) {
    out.push_back(static_cast<std::uint8_t>(ch));
  }
}

void AppendGap(std::vector<std::uint8_t>& out, const std::optional<CpgGapMetadata>& gap) {
  out.push_back(gap.has_value() ? 1U : 0U);
  if (gap.has_value()) {
    AppendLe64(out, gap->dropped_count);
    AppendLe64(out, gap->first_dropped_seq);
    AppendLe64(out, gap->last_dropped_seq);
    out.push_back(static_cast<std::uint8_t>(gap->drop_reason));
  }
}

bool ReadGap(ByteReader& br, std::optional<CpgGapMetadata>& out) noexcept {
  std::uint8_t has_gap = 0U;
  if (!br.ReadU8(has_gap)) {
    return false;
  }
  if (has_gap == 0U) {
    out.reset();
    return true;
  }
  if (has_gap != 1U) {
    return false;
  }
  CpgGapMetadata g;
  std::uint8_t reason = 0U;
  if (!br.ReadU64(g.dropped_count) || !br.ReadU64(g.first_dropped_seq) ||
      !br.ReadU64(g.last_dropped_seq) || !br.ReadU8(reason)) {
    return false;
  }
  g.drop_reason = static_cast<DropReason>(reason);
  out = g;
  return true;
}

void EncodeRawEvent(const CpgEvent& ev, std::vector<std::uint8_t>& out) {
  AppendLe64(out, ev.event_id);
  AppendLe64(out, ev.actor_id);
  AppendLe64(out, ev.seq_in_actor);
  out.push_back(static_cast<std::uint8_t>(ev.kind));
  out.push_back(ev.event_flags);
  out.push_back(static_cast<std::uint8_t>(ev.clock_tag));
  AppendGap(out, ev.gap);
  AppendLe32(out, static_cast<std::uint32_t>(ev.causal_deps.size()));
  for (const EventId dep : ev.causal_deps) {
    AppendLe64(out, dep);
  }
  AppendBytesPrefixed(out, ev.clock_bytes);
  AppendStringPrefixed(out, ev.op_descriptor);
  AppendBytesPrefixed(out, ev.input_bytes);
  AppendBytesPrefixed(out, ev.output_bytes);
  AppendBytesPrefixed(out, ev.state_snapshot_bytes);
}

bool DecodeRawEvent(ByteReader& br, const CpgLimits& limits, CpgEvent& ev) {
  std::uint8_t kind = 0U;
  std::uint8_t tag = 0U;
  std::uint32_t dep_count = 0U;
  std::uint32_t clock_len = 0U;
  std::uint32_t op_len = 0U;
  std::uint32_t in_len = 0U;
  std::uint32_t out_len = 0U;
  std::uint32_t snap_len = 0U;

  if (!br.ReadU64(ev.event_id) || !br.ReadU64(ev.actor_id) || !br.ReadU64(ev.seq_in_actor) ||
      !br.ReadU8(kind) || !br.ReadU8(ev.event_flags) || !br.ReadU8(tag) || !ReadGap(br, ev.gap) ||
      !br.ReadU32(dep_count)) {
    return false;
  }
  if (dep_count > limits.max_deps || br.Remaining() < static_cast<std::size_t>(dep_count) * 8U) {
    return false;
  }
  ev.kind = static_cast<CpgEventKind>(kind);
  ev.clock_tag = static_cast<ClockTag>(tag);
  ev.causal_deps.resize(dep_count);
  for (std::uint32_t i = 0U; i < dep_count; ++i) {
    if (!br.ReadU64(ev.causal_deps[i])) {
      return false;
    }
  }
  if (!br.ReadU32(clock_len) || clock_len > limits.max_clock_bytes ||
      !br.ReadBytes(clock_len, ev.clock_bytes)) {
    return false;
  }
  if (!br.ReadU32(op_len) || op_len > limits.max_op_bytes ||
      !br.ReadString(op_len, ev.op_descriptor)) {
    return false;
  }
  if (!br.ReadU32(in_len) || in_len > limits.max_input_bytes ||
      !br.ReadBytes(in_len, ev.input_bytes)) {
    return false;
  }
  if (!br.ReadU32(out_len) || out_len > limits.max_output_bytes ||
      !br.ReadBytes(out_len, ev.output_bytes)) {
    return false;
  }
  if (!br.ReadU32(snap_len) || snap_len > limits.max_snapshot_bytes ||
      !br.ReadBytes(snap_len, ev.state_snapshot_bytes)) {
    return false;
  }
  return true;
}

void BloomInsert(std::array<std::uint64_t, 2>& bloom, std::uint64_t value) noexcept {
  // SplitMix64-style deterministic double hash for 128-bit advisory Bloom filter.
  std::uint64_t z = value + 0x9E3779B97F4A7C15ULL;
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  z = z ^ (z >> 31U);
  const std::uint64_t b1 = z & 127U;
  const std::uint64_t b2 = (z >> 7U) & 127U;
  bloom[b1 >> 6U] |= (1ULL << (b1 & 63U));
  bloom[b2 >> 6U] |= (1ULL << (b2 & 63U));
}

void BloomMerge(std::array<std::uint64_t, 2>& dst,
                const std::array<std::uint64_t, 2>& src) noexcept {
  dst[0] |= src[0];
  dst[1] |= src[1];
}

void MergeVcBounds(const VectorClock& vc, bool first, VectorClock& vc_min, VectorClock& vc_max,
                   std::size_t max_actors, bool& comparable) {
  if (!comparable) {
    return;
  }
  if (first) {
    if (vc.Size() > max_actors) {
      comparable = false;
      return;
    }
    vc_min = vc;
    vc_max = vc;
    return;
  }
  // Upper bound: componentwise max.
  if (vc_max.Merge(vc, max_actors) != ClockStatus::kOk) {
    comparable = false;
    vc_min = VectorClock{};
    vc_max = VectorClock{};
    return;
  }
  // Lower bound: intersection with componentwise min (absent actors have value 0).
  // Build canonical sparse VC via wire decoder (O(|a|+|b|), zero loop over counter value!).
  VectorClock next_min;
  std::vector<std::uint8_t> buf;
  std::uint32_t pair_count = 0U;
  AppendLe32(buf, 0U);
  for (const auto& [aid, cnt] : vc_min.Entries()) {
    const std::uint64_t other_cnt = vc.Get(aid);
    if (other_cnt > 0ULL) {
      AppendLe64(buf, aid);
      AppendLe64(buf, std::min(cnt, other_cnt));
      ++pair_count;
    }
  }
  WriteLe32(buf.data(), pair_count);
  if (VectorClock::Decode(buf, next_min, max_actors) != ClockStatus::kOk) {
    comparable = false;
    vc_min = VectorClock{};
    vc_max = VectorClock{};
    return;
  }
  vc_min = std::move(next_min);
}

void MergeVcBoundPair(const VectorClock& min_a, const VectorClock& max_a, const VectorClock& min_b,
                      const VectorClock& max_b, std::size_t max_actors, VectorClock& out_min,
                      VectorClock& out_max, bool& comparable) {
  if (!comparable) {
    return;
  }
  VectorClock merged_max = max_a;
  if (merged_max.Merge(max_b, max_actors) != ClockStatus::kOk) {
    comparable = false;
    out_min = VectorClock{};
    out_max = VectorClock{};
    return;
  }
  std::vector<std::uint8_t> buf;
  std::uint32_t pair_count = 0U;
  AppendLe32(buf, 0U);
  for (const auto& [aid, cnt] : min_a.Entries()) {
    const std::uint64_t other_cnt = min_b.Get(aid);
    if (other_cnt > 0ULL) {
      AppendLe64(buf, aid);
      AppendLe64(buf, std::min(cnt, other_cnt));
      ++pair_count;
    }
  }
  WriteLe32(buf.data(), pair_count);
  VectorClock merged_min;
  if (VectorClock::Decode(buf, merged_min, max_actors) != ClockStatus::kOk) {
    comparable = false;
    out_min = VectorClock{};
    out_max = VectorClock{};
    return;
  }
  out_min = std::move(merged_min);
  out_max = std::move(merged_max);
}

std::uint64_t SaturatingVcSum(const VectorClock& vc) noexcept {
  std::uint64_t sum = 0ULL;
  bool ov = false;
  for (const auto& [aid, cnt] : vc.Entries()) {
    (void)aid;
    sum = SatAddU64(sum, cnt, ov);
  }
  return sum;
}

enum class PayloadMode : std::uint8_t {
  kEmpty = 0U,
  kChunkDigest = 1U,
  kInline = 2U,
  kResidual = 3U,
};

enum class DepMode : std::uint8_t {
  kNone = 0U,
  kTemplateDeltas = 1U,
  kResidualLiterals = 2U,
};

enum class ClockMode : std::uint8_t {
  kNone = 0U,
  kLiteralResidual = 1U,
  kVcSingleActorTick = 2U,
};

struct PayloadRef {
  PayloadMode mode = PayloadMode::kEmpty;
  Digest256 digest{};
  std::vector<std::uint8_t> inline_bytes;

  bool operator==(const PayloadRef&) const noexcept = default;
};

struct EventTemplate {
  ActorId actor_id = 0ULL;
  std::uint8_t raw_kind = 0U;
  std::uint8_t event_flags = 0U;
  std::uint8_t raw_clock_tag = 0U;
  std::uint32_t op_id = 0U;
  DepMode dep_mode = DepMode::kNone;
  std::vector<std::uint64_t> dep_deltas;  // wrapping dep_id - event_id
  ClockMode clock_mode = ClockMode::kNone;
  PayloadRef input;
  PayloadRef output;
  PayloadRef snapshot;

  bool operator==(const EventTemplate&) const noexcept = default;
};

struct RuleEntry {
  bool is_repeat = false;
  std::uint32_t a = 0U;           // lhs or body_sym
  std::uint32_t b_or_count = 0U;  // rhs or repeat_count (>= 2)
  std::uint32_t depth = 0U;
  std::uint64_t event_count = 0ULL;
};

struct StrideRun {
  std::uint32_t start_local = 0U;
  std::uint32_t count = 0U;
  std::uint64_t base = 0ULL;
  std::uint64_t stride = 0ULL;
};

struct VcRefRun {
  std::uint32_t start_local = 0U;
  std::uint32_t count = 0U;
  std::uint32_t cp_idx = 0U;
  std::uint32_t base_offset = 0U;
  std::uint32_t stride = 0U;
};

struct SparseGap {
  std::uint32_t local_pos = 0U;
  CpgGapMetadata gap{};
};

struct SparseDeps {
  std::uint32_t local_pos = 0U;
  std::vector<EventId> deps;
};

struct SparseClock {
  std::uint32_t local_pos = 0U;
  PayloadRef ref;
};

struct SparsePayloadTriple {
  std::uint32_t local_pos = 0U;
  std::uint8_t mask = 0U;  // bit 0: in, bit 1: out, bit 2: snap
  std::vector<std::uint8_t> in_bytes;
  std::vector<std::uint8_t> out_bytes;
  std::vector<std::uint8_t> snap_bytes;
};

struct ActorBoundary {
  ActorId actor_id = 0ULL;
  std::uint64_t first_seq = 0ULL;
  std::uint64_t last_seq = 0ULL;
  std::uint64_t first_pos = 0ULL;
  std::uint64_t last_pos = 0ULL;
};

struct LeafBlock {
  std::uint64_t start_pos = 0ULL;
  std::uint32_t event_count = 0U;
  std::vector<std::uint32_t> root_syms;
  std::vector<std::uint32_t> root_prefix;  // size == root_syms.size() + 1
  std::vector<CpgEvent> literals;
  std::vector<StrideRun> id_runs;
  std::vector<StrideRun> seq_runs;
  std::vector<VectorClock> vc_checkpoints;
  std::vector<VcRefRun> vc_ref_runs;
  std::vector<SparseGap> gaps;
  std::vector<SparseDeps> dep_literals;
  std::vector<SparseClock> clock_literals;
  std::vector<SparsePayloadTriple> payload_literals;
  std::vector<ActorBoundary> actor_boundaries;
  FoldBlockSummary summary{};
};

struct TreeNode {
  std::size_t left = 0U;
  std::size_t right = 0U;
  bool is_leaf = false;
  std::size_t leaf_index = 0U;
  FoldBlockSummary summary{};
};

struct DigestHash {
  std::size_t operator()(const Digest256& d) const noexcept {
    std::size_t h = 0U;
    std::memcpy(&h, d.data(), sizeof(std::size_t));
    return h;
  }
};

Digest256 HashTemplate(const EventTemplate& t) noexcept {
  Sha256Hasher h;
  h.UpdateByte(0xA1U);
  std::uint8_t buf[16];
  WriteLe64(buf, t.actor_id);
  h.Update({buf, 8U});
  h.UpdateByte(t.raw_kind);
  h.UpdateByte(t.event_flags);
  h.UpdateByte(t.raw_clock_tag);
  WriteLe32(buf, t.op_id);
  h.Update({buf, 4U});
  h.UpdateByte(static_cast<std::uint8_t>(t.dep_mode));
  WriteLe32(buf, static_cast<std::uint32_t>(t.dep_deltas.size()));
  h.Update({buf, 4U});
  for (const std::uint64_t d : t.dep_deltas) {
    WriteLe64(buf, d);
    h.Update({buf, 8U});
  }
  h.UpdateByte(static_cast<std::uint8_t>(t.clock_mode));
  auto hash_ref = [&](const PayloadRef& r) {
    h.UpdateByte(static_cast<std::uint8_t>(r.mode));
    if (r.mode == PayloadMode::kChunkDigest) {
      h.Update(r.digest);
    } else if (r.mode == PayloadMode::kInline) {
      WriteLe32(buf, static_cast<std::uint32_t>(r.inline_bytes.size()));
      h.Update({buf, 4U});
      h.Update(r.inline_bytes);
    }
  };
  hash_ref(t.input);
  hash_ref(t.output);
  hash_ref(t.snapshot);
  return h.Finalize();
}

void AppendStrideRun(std::vector<StrideRun>& runs, std::uint32_t local_pos, std::uint64_t val) {
  if (!runs.empty()) {
    StrideRun& back = runs.back();
    const std::uint64_t step = static_cast<std::uint64_t>(back.count);
    if (back.count == 1U) {
      back.stride = val - back.base;  // modular uint64_t
      back.count = 2U;
      return;
    }
    const std::uint64_t expected = back.base + (step * back.stride);
    if (expected == val) {
      ++back.count;
      return;
    }
  }
  runs.push_back(StrideRun{local_pos, 1U, val, 0ULL});
}

std::uint64_t LookupStrideRun(const std::vector<StrideRun>& runs, std::uint32_t local_pos) {
  const auto it = std::upper_bound(
      runs.begin(), runs.end(), local_pos,
      [](std::uint32_t pos, const StrideRun& run) { return pos < run.start_local; });
  if (it == runs.begin()) {
    return 0ULL;
  }
  const StrideRun& r = *std::prev(it);
  const std::uint64_t off = static_cast<std::uint64_t>(local_pos - r.start_local);
  return r.base + (off * r.stride);
}

void AppendVcRefRun(std::vector<VcRefRun>& runs, std::uint32_t local_pos, std::uint32_t cp_idx,
                    std::uint32_t offset) {
  if (!runs.empty()) {
    VcRefRun& back = runs.back();
    if (back.cp_idx == cp_idx && back.start_local + back.count == local_pos) {
      if (back.count == 1U) {
        back.stride = offset - back.base_offset;
        back.count = 2U;
        return;
      }
      const std::uint32_t expected = back.base_offset + (back.count * back.stride);
      if (expected == offset) {
        ++back.count;
        return;
      }
    }
  }
  runs.push_back(VcRefRun{local_pos, 1U, cp_idx, offset, 0U});
}

bool LookupVcRef(const std::vector<VcRefRun>& runs, std::uint32_t local_pos, std::uint32_t& cp_idx,
                 std::uint32_t& offset) noexcept {
  const auto it = std::upper_bound(
      runs.begin(), runs.end(), local_pos,
      [](std::uint32_t pos, const VcRefRun& run) { return pos < run.start_local; });
  if (it == runs.begin()) {
    return false;
  }
  const VcRefRun& r = *std::prev(it);
  if (local_pos >= r.start_local + r.count) {
    return false;
  }
  cp_idx = r.cp_idx;
  offset = r.base_offset + ((local_pos - r.start_local) * r.stride);
  return true;
}

template <typename T>
const T* LookupSparse(const std::vector<T>& items, std::uint32_t local_pos) noexcept {
  const auto it =
      std::lower_bound(items.begin(), items.end(), local_pos,
                       [](const T& item, std::uint32_t pos) { return item.local_pos < pos; });
  if (it != items.end() && it->local_pos == local_pos) {
    return &(*it);
  }
  return nullptr;
}

bool ValidateFoldOptions(const FoldOptions& options, Diagnostic& error) {
  const auto& lim = options.limits;
  if (!IsPowerOfTwo(lim.block_events) || lim.block_events < kMinBlockEvents ||
      lim.block_events > kMaxBlockEvents) {
    SetError(Verdict::kMalformedInput, error, "invalid_block_events",
             "block_events must be a power of 2 in [64, 65536]");
    return false;
  }
  if (lim.window_events < lim.block_events || (lim.window_events % lim.block_events) != 0U) {
    SetError(Verdict::kMalformedInput, error, "invalid_window_events",
             "window_events must be a positive multiple of block_events");
    return false;
  }
  if (lim.max_rule_depth == 0U || lim.checkpoint_stride == 0U) {
    SetError(Verdict::kMalformedInput, error, "invalid_fold_limits",
             "max_rule_depth and checkpoint_stride must be >= 1");
    return false;
  }
  if (options.mode != FoldMode::kBitIdentical &&
      options.mode != FoldMode::kObservationalEquivalence) {
    SetError(Verdict::kMalformedInput, error, "invalid_fold_mode", "unsupported FoldMode value");
    return false;
  }
  return true;
}

// Compute canonical Kahn order for kObservationalEquivalence (valid DAG already confirmed).
std::vector<CpgEvent> CanonicalizeObservational(std::span<const CpgEvent> events,
                                                const FoldOptions& options) {
  std::unordered_map<EventId, std::size_t> id_to_idx;
  id_to_idx.reserve(events.size());
  for (std::size_t i = 0U; i < events.size(); ++i) {
    id_to_idx.emplace(events[i].event_id, i);
  }

  std::vector<std::vector<std::size_t>> adj(events.size());
  std::vector<std::size_t> indegree(events.size(), 0U);
  std::unordered_map<ActorId, std::vector<std::size_t>> by_actor;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    by_actor[events[i].actor_id].push_back(i);
    for (const EventId dep : events[i].causal_deps) {
      const auto it = id_to_idx.find(dep);
      if (it != id_to_idx.end()) {
        adj[it->second].push_back(i);
        ++indegree[i];
      }
    }
  }
  for (auto& [aid, idxs] : by_actor) {
    (void)aid;
    std::sort(idxs.begin(), idxs.end(), [&](std::size_t a, std::size_t b) {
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
    for (std::size_t pos = 1U; pos < idxs.size(); ++pos) {
      adj[idxs[pos - 1U]].push_back(idxs[pos]);
      ++indegree[idxs[pos]];
    }
  }

  auto cmp = [&](std::size_t a, std::size_t b) {
    if (events[a].actor_id != events[b].actor_id) {
      return events[a].actor_id > events[b].actor_id;
    }
    if (events[a].seq_in_actor != events[b].seq_in_actor) {
      return events[a].seq_in_actor > events[b].seq_in_actor;
    }
    return a > b;
  };
  std::vector<std::size_t> heap;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    if (indegree[i] == 0U) {
      heap.push_back(i);
    }
  }
  std::make_heap(heap.begin(), heap.end(), cmp);

  std::vector<std::size_t> order;
  order.reserve(events.size());
  while (!heap.empty()) {
    std::pop_heap(heap.begin(), heap.end(), cmp);
    const std::size_t cur = heap.back();
    heap.pop_back();
    order.push_back(cur);
    for (const std::size_t nxt : adj[cur]) {
      --indegree[nxt];
      if (indegree[nxt] == 0U) {
        heap.push_back(nxt);
        std::push_heap(heap.begin(), heap.end(), cmp);
      }
    }
  }

  std::unordered_map<EventId, EventId> remap;
  std::unordered_map<EventId, std::vector<EventId>> dropped_meta_deps;
  remap.reserve(order.size());
  std::vector<CpgEvent> out;
  out.reserve(order.size());
  EventId next_id = 1ULL;
  for (const std::size_t idx : order) {
    const CpgEvent& src = events[idx];
    if (options.drop_metadata_events && src.kind == CpgEventKind::kMetadata) {
      dropped_meta_deps.emplace(src.event_id, src.causal_deps);
      continue;
    }
    CpgEvent copy = src;
    copy.event_id = next_id;
    remap.emplace(src.event_id, next_id);
    ++next_id;
    if (options.drop_state_snapshots) {
      copy.state_snapshot_bytes.clear();
      copy.event_flags = static_cast<std::uint8_t>(
          copy.event_flags &
          static_cast<std::uint8_t>(~(kCpgFlagHasStateSnapshot | kCpgFlagSnapshotTruncated)));
    }
    out.push_back(std::move(copy));
  }
  for (CpgEvent& ev : out) {
    std::vector<EventId> new_deps;
    new_deps.reserve(ev.causal_deps.size());
    std::vector<EventId> stack(ev.causal_deps.begin(), ev.causal_deps.end());
    std::unordered_set<EventId> visited;
    while (!stack.empty()) {
      const EventId old_dep = stack.back();
      stack.pop_back();
      if (!visited.insert(old_dep).second) {
        continue;
      }
      const auto it = remap.find(old_dep);
      if (it != remap.end()) {
        new_deps.push_back(it->second);
        continue;
      }
      const auto dit = dropped_meta_deps.find(old_dep);
      if (dit != dropped_meta_deps.end()) {
        for (const EventId parent_dep : dit->second) {
          stack.push_back(parent_dep);
        }
      }
    }
    std::sort(new_deps.begin(), new_deps.end());
    new_deps.erase(std::unique(new_deps.begin(), new_deps.end()), new_deps.end());
    ev.causal_deps = std::move(new_deps);
  }
  return out;
}

void WriteChunkFrame(std::uint16_t chunk_type, std::uint16_t chunk_flags,
                     std::uint32_t record_count, std::span<const std::uint8_t> payload,
                     std::vector<std::uint8_t>& out) {
  std::uint8_t ch[kRftbChunkHeaderBytes];
  WriteLe16(ch + 0U, chunk_type);
  WriteLe16(ch + 2U, chunk_flags);
  WriteLe32(ch + 4U, static_cast<std::uint32_t>(payload.size()));
  WriteLe32(ch + 8U, record_count);
  WriteLe32(ch + 12U, 0U);
  out.insert(out.end(), ch, ch + kRftbChunkHeaderBytes);
  out.insert(out.end(), payload.begin(), payload.end());
  std::uint32_t crc = CpgUpdateCrc32c(0U, ch);
  crc = CpgUpdateCrc32c(crc, payload);
  AppendLe32(out, crc);
}

Verdict WriteFileSafe(const std::filesystem::path& path, std::span<const std::uint8_t> data,
                      bool force_overwrite, Diagnostic& error) {
  if (path.empty()) {
    return SetError(Verdict::kMalformedInput, error, "empty_output_path",
                    "output path must not be empty");
  }
#ifdef _WIN32
  const DWORD disposition = force_overwrite ? OPEN_ALWAYS : CREATE_NEW;
  const HANDLE handle =
      CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, disposition,
                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD ec = GetLastError();
    if (!force_overwrite && (ec == ERROR_FILE_EXISTS || ec == ERROR_ALREADY_EXISTS)) {
      return SetError(Verdict::kMalformedInput, error, "output_exists",
                      "output file already exists: " + PathToUtf8(path));
    }
    return SetError(Verdict::kInternalError, error, "file_open_failed",
                    "failed to open output file (" + std::to_string(ec) + "): " + PathToUtf8(path));
  }
  if (force_overwrite) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) {
      const DWORD ec = GetLastError();
      CloseHandle(handle);
      return SetError(Verdict::kInternalError, error, "file_stat_failed",
                      "GetFileInformationByHandle failed (" + std::to_string(ec) + ")");
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
      CloseHandle(handle);
      return SetError(Verdict::kMalformedInput, error, "output_is_symlink",
                      "refusing to follow symlink/reparse point output path: " + PathToUtf8(path));
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
      CloseHandle(handle);
      return SetError(Verdict::kMalformedInput, error, "output_is_directory",
                      "output path is a directory: " + PathToUtf8(path));
    }
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(handle, zero, nullptr, FILE_BEGIN) || !SetEndOfFile(handle)) {
      const DWORD ec = GetLastError();
      CloseHandle(handle);
      return SetError(Verdict::kInternalError, error, "file_truncate_failed",
                      "failed to truncate output file (" + std::to_string(ec) + ")");
    }
  }
  std::size_t off = 0U;
  while (off < data.size()) {
    const DWORD want =
        static_cast<DWORD>(std::min<std::size_t>(data.size() - off, 16ULL * 1024ULL * 1024ULL));
    DWORD written = 0U;
    if (!WriteFile(handle, data.data() + off, want, &written, nullptr) || written == 0U) {
      const DWORD ec = GetLastError();
      CloseHandle(handle);
      return SetError(Verdict::kInternalError, error, "file_write_failed",
                      "WriteFile failed (" + std::to_string(ec) + ")");
    }
    off += static_cast<std::size_t>(written);
  }
  const BOOL flushed = FlushFileBuffers(handle);
  const DWORD flush_ec = flushed ? 0U : GetLastError();
  CloseHandle(handle);
  if (!flushed) {
    return SetError(Verdict::kInternalError, error, "file_sync_failed",
                    "FlushFileBuffers failed (" + std::to_string(flush_ec) + ")");
  }
  return Verdict::kClean;
#else
  const int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | (force_overwrite ? O_TRUNC : O_EXCL);
  const int fd = ::open(path.c_str(), flags, 0644);
  if (fd < 0) {
    const int en = errno;
    if (!force_overwrite && en == EEXIST) {
      return SetError(Verdict::kMalformedInput, error, "output_exists",
                      "output file already exists: " + PathToUtf8(path));
    }
    if (en == ELOOP) {
      return SetError(Verdict::kMalformedInput, error, "output_is_symlink",
                      "refusing to follow symlink output path: " + PathToUtf8(path));
    }
    return SetError(
        Verdict::kInternalError, error, "file_open_failed",
        "failed to open output file (errno " + std::to_string(en) + "): " + PathToUtf8(path));
  }
  std::size_t off = 0U;
  while (off < data.size()) {
    const ssize_t w = ::write(fd, data.data() + off, data.size() - off);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int en = errno;
      (void)::close(fd);
      return SetError(Verdict::kInternalError, error, "file_write_failed",
                      "write failed (errno " + std::to_string(en) + ")");
    }
    if (w == 0) {
      (void)::close(fd);
      return SetError(Verdict::kInternalError, error, "file_write_failed", "write returned 0");
    }
    off += static_cast<std::size_t>(w);
  }
  while (::fsync(fd) < 0) {
    if (errno == EINTR) {
      continue;
    }
    const int en = errno;
    (void)::close(fd);
    return SetError(Verdict::kInternalError, error, "file_sync_failed",
                    "fsync failed (errno " + std::to_string(en) + ")");
  }
  if (::close(fd) < 0 && errno != EINTR) {
    return SetError(Verdict::kInternalError, error, "file_close_failed",
                    "close failed (errno " + std::to_string(errno) + ")");
  }
  return Verdict::kClean;
#endif
}

}  // namespace

struct FoldedTrace::Impl {
  FoldMode mode = FoldMode::kBitIdentical;
  std::uint64_t trace_id = 0ULL;
  std::uint32_t feature_flags = 0U;
  std::size_t block_events = 4096U;
  std::uint64_t total_events = 0ULL;
  FoldLimits limits{};
  FoldStats stats{};
  Digest256 root_digest = HashEmptyRoot();
  FoldBlockSummary empty_summary{};

  ChunkStore chunk_store{};
  std::vector<std::string> op_dict;
  std::unordered_map<std::string, std::uint32_t> op_index;
  std::vector<EventTemplate> templates;
  std::unordered_map<Digest256, std::vector<std::uint32_t>, DigestHash> template_buckets;
  std::vector<RuleEntry> rules;
  std::vector<LeafBlock> leaves;
  std::vector<TreeNode> nodes;
  std::size_t root_node_index = 0U;

  // Global leaf-level CSR crossing-edge index.
  std::vector<CrossEdge> cross_edges;
  std::vector<std::size_t> cross_in_offsets;
  std::vector<std::size_t> cross_out_offsets;
  std::vector<std::uint32_t> cross_out_idx;

  // Optional full RFC 6962 Merkle tree (only populated if persist_full_merkle == true).
  bool has_full_merkle = false;
  MerkleTree full_merkle{};

  Impl() {
    empty_summary.state_hash = HashEmptyRoot();
  }

  std::uint32_t InternOp(std::string_view op) {
    const std::string key(op);
    const auto it = op_index.find(key);
    if (it != op_index.end()) {
      return it->second;
    }
    const std::uint32_t id = static_cast<std::uint32_t>(op_dict.size());
    op_dict.push_back(key);
    op_index.emplace(key, id);
    return id;
  }

  PayloadRef MakePayloadRef(std::span<const std::uint8_t> bytes) {
    PayloadRef ref;
    if (bytes.empty()) {
      ref.mode = PayloadMode::kEmpty;
      return ref;
    }
    Digest256 digest{};
    Diagnostic ignored;
    if (chunk_store.Put(bytes, digest, ignored) == Verdict::kClean) {
      ref.mode = PayloadMode::kChunkDigest;
      ref.digest = digest;
      return ref;
    }
    ref.mode = PayloadMode::kInline;
    ref.inline_bytes.assign(bytes.begin(), bytes.end());
    return ref;
  }

  std::optional<std::uint32_t> InternTemplate(const EventTemplate& tmpl) {
    const Digest256 h = HashTemplate(tmpl);
    const auto bit = template_buckets.find(h);
    if (bit != template_buckets.end()) {
      for (const std::uint32_t tid : bit->second) {
        if (templates[tid] == tmpl) {
          return tid;
        }
      }
    }
    if (templates.size() >= limits.max_templates || templates.size() >= kMaxSymIndex) {
      stats.templates_saturated = true;
      return std::nullopt;
    }
    const std::uint32_t id = static_cast<std::uint32_t>(templates.size());
    templates.push_back(tmpl);
    template_buckets[h].push_back(id);
    return id;
  }

  std::uint32_t SymbolDepth(std::uint32_t sym) const noexcept {
    if ((sym & kSymKindMask) == kSymRuleTag) {
      return rules[sym & kSymIndexMask].depth;
    }
    return 0U;
  }

  std::uint64_t SymbolEventCount(std::uint32_t sym) const noexcept {
    if ((sym & kSymKindMask) == kSymRuleTag) {
      return rules[sym & kSymIndexMask].event_count;
    }
    return 1ULL;
  }

  std::optional<std::uint32_t> AddPairRule(std::uint32_t lhs, std::uint32_t rhs) {
    if (rules.size() >= limits.max_rules || rules.size() >= kMaxSymIndex) {
      stats.rules_saturated = true;
      return std::nullopt;
    }
    const std::uint32_t d = std::max(SymbolDepth(lhs), SymbolDepth(rhs)) + 1U;
    if (d > limits.max_rule_depth) {
      return std::nullopt;
    }
    std::uint64_t total = 0ULL;
    if (!CheckedAddU64(SymbolEventCount(lhs), SymbolEventCount(rhs), total)) {
      return std::nullopt;
    }
    const std::uint32_t id = static_cast<std::uint32_t>(rules.size());
    rules.push_back(RuleEntry{false, lhs, rhs, d, total});
    return kSymRuleTag | id;
  }

  std::optional<std::uint32_t> AddRepeatRule(std::uint32_t body_sym, std::uint32_t count) {
    if (count < 2U) {
      return body_sym;
    }
    if (rules.size() >= limits.max_rules || rules.size() >= kMaxSymIndex) {
      stats.rules_saturated = true;
      return std::nullopt;
    }
    const std::uint32_t d = SymbolDepth(body_sym) + 1U;
    if (d > limits.max_rule_depth) {
      return std::nullopt;
    }
    const std::uint64_t body_len = SymbolEventCount(body_sym);
    if (body_len == 0ULL || count > std::numeric_limits<std::uint64_t>::max() / body_len) {
      return std::nullopt;
    }
    const std::uint32_t id = static_cast<std::uint32_t>(rules.size());
    rules.push_back(
        RuleEntry{true, body_sym, count, d, body_len * static_cast<std::uint64_t>(count)});
    ++stats.repeat_nodes;
    return kSymRuleTag | id;
  }

  void CompressTandemRepeats(std::vector<std::uint32_t>& syms) {
    if (syms.size() < 2U || limits.max_loop_period == 0U) {
      return;
    }
    const std::size_t max_p = limits.max_loop_period;
    std::vector<std::uint32_t> out;
    out.reserve(syms.size());
    std::size_t i = 0U;
    while (i < syms.size()) {
      bool matched = false;
      const std::size_t rem = syms.size() - i;
      const std::size_t p_lim = std::min(max_p, rem / 2U);
      for (std::size_t p = 1U; p <= p_lim; ++p) {
        std::size_t reps = 1U;
        while (i + ((reps + 1U) * p) <= syms.size()) {
          bool same = true;
          for (std::size_t k = 0U; k < p; ++k) {
            if (syms[i + k] != syms[i + (reps * p) + k]) {
              same = false;
              break;
            }
          }
          if (!same) {
            break;
          }
          ++reps;
        }
        if (reps >= 2U) {
          // Build body symbol for period p using left-to-right pair rules.
          std::uint32_t body = syms[i];
          bool ok = true;
          for (std::size_t k = 1U; k < p; ++k) {
            const auto pair_sym = AddPairRule(body, syms[i + k]);
            if (!pair_sym.has_value()) {
              ok = false;
              break;
            }
            body = *pair_sym;
          }
          if (ok && reps <= static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
            const auto rep_sym = AddRepeatRule(body, static_cast<std::uint32_t>(reps));
            if (rep_sym.has_value()) {
              out.push_back(*rep_sym);
              i += reps * p;
              matched = true;
              break;
            }
          }
        }
      }
      if (!matched) {
        out.push_back(syms[i]);
        ++i;
      }
    }
    syms = std::move(out);
  }

  void CompressRepair(std::vector<std::uint32_t>& syms) {
    if (syms.size() < 4U || limits.max_repair_steps_per_block == 0U) {
      return;
    }
    std::unordered_map<std::uint64_t, std::uint32_t> counts;
    for (std::size_t step = 0U; step < limits.max_repair_steps_per_block; ++step) {
      if (syms.size() < 4U || stats.rules_saturated) {
        break;
      }
      counts.clear();
      std::size_t i = 0U;
      while (i + 1U < syms.size()) {
        const std::uint64_t key =
            (static_cast<std::uint64_t>(syms[i]) << 32U) | static_cast<std::uint64_t>(syms[i + 1U]);
        ++counts[key];
        if (syms[i] == syms[i + 1U] && i + 2U < syms.size() && syms[i + 1U] == syms[i + 2U]) {
          // Avoid overlapping count on triple run.
          i += 2U;
        } else {
          ++i;
        }
      }
      std::uint32_t best_freq = 1U;
      std::uint32_t best_a = 0U;
      std::uint32_t best_b = 0U;
      bool found = false;
      for (const auto& [key, freq] : counts) {
        if (freq < 2U) {
          continue;
        }
        const std::uint32_t a = static_cast<std::uint32_t>(key >> 32U);
        const std::uint32_t b = static_cast<std::uint32_t>(key & 0xFFFFFFFFULL);
        if (!found || freq > best_freq ||
            (freq == best_freq && (a < best_a || (a == best_a && b < best_b)))) {
          found = true;
          best_freq = freq;
          best_a = a;
          best_b = b;
        }
      }
      if (!found) {
        break;
      }
      const auto rule_sym = AddPairRule(best_a, best_b);
      if (!rule_sym.has_value()) {
        break;
      }
      std::vector<std::uint32_t> next;
      next.reserve(syms.size());
      std::size_t j = 0U;
      while (j < syms.size()) {
        if (j + 1U < syms.size() && syms[j] == best_a && syms[j + 1U] == best_b) {
          next.push_back(*rule_sym);
          j += 2U;
        } else {
          next.push_back(syms[j]);
          ++j;
        }
      }
      syms = std::move(next);
    }
  }

  Verdict FoldLeafBlock(std::span<const CpgEvent> events, std::uint64_t start_pos,
                        const FoldFaultPredicate& fault_pred,
                        std::vector<Digest256>* all_leaf_digests, LeafBlock& out_leaf,
                        Diagnostic& error) {
    out_leaf = LeafBlock{};
    out_leaf.start_pos = start_pos;
    out_leaf.event_count = static_cast<std::uint32_t>(events.size());

    FoldBlockSummary& sum = out_leaf.summary;
    sum.start_pos = start_pos;
    sum.event_count = static_cast<std::uint64_t>(events.size());

    std::unordered_map<ActorId, std::pair<std::uint32_t, VectorClock>> actor_vc_cp;
    std::unordered_map<ActorId, std::uint32_t> actor_vc_offset;
    std::unordered_map<ActorId, ActorBoundary> actor_bounds;
    std::unordered_set<ActorId> actor_set;

    MerkleBuilder block_merkle;
    std::vector<std::uint8_t> leaf_buf;
    std::vector<std::uint32_t> syms;
    syms.reserve(events.size());

    bool first_ev = true;
    bool first_vc = true;
    bool vc_homogeneous = true;
    bool vc_comparable = true;

    for (std::size_t li = 0U; li < events.size(); ++li) {
      const std::uint32_t local_pos = static_cast<std::uint32_t>(li);
      const std::uint64_t global_pos = start_pos + li;
      const CpgEvent& ev = events[li];

      // Canonical leaf hash.
      EncodeCanonicalEventLeaf(ev, leaf_buf);
      const Digest256 leaf_digest = HashLeaf(leaf_buf);
      block_merkle.PushLeafDigest(leaf_digest);
      if (all_leaf_digests != nullptr) {
        all_leaf_digests->push_back(leaf_digest);
      }

      // Feature flag bits.
      if (ev.clock_tag == ClockTag::kVectorClock) {
        feature_flags |= kRftfFeatVectorClock;
      } else if (ev.clock_tag == ClockTag::kIntervalTreeClock) {
        feature_flags |= kRftfFeatIntervalTreeClock;
      }

      // Basic min/max & actor tracking.
      if (first_ev) {
        sum.min_seq = ev.seq_in_actor;
        sum.max_seq = ev.seq_in_actor;
        sum.min_event_id = ev.event_id;
        sum.max_event_id = ev.event_id;
        first_ev = false;
      } else {
        sum.min_seq = std::min(sum.min_seq, ev.seq_in_actor);
        sum.max_seq = std::max(sum.max_seq, ev.seq_in_actor);
        sum.min_event_id = std::min(sum.min_event_id, ev.event_id);
        sum.max_event_id = std::max(sum.max_event_id, ev.event_id);
      }
      actor_set.insert(ev.actor_id);
      BloomInsert(sum.actor_bloom, ev.actor_id);
      auto [abit, ains] = actor_bounds.emplace(
          ev.actor_id,
          ActorBoundary{ev.actor_id, ev.seq_in_actor, ev.seq_in_actor, global_pos, global_pos});
      if (!ains) {
        abit->second.last_seq = ev.seq_in_actor;
        abit->second.last_pos = global_pos;
      }

      // Structural & caller fault rollups.
      std::uint32_t fflags = 0U;
      if ((ev.event_flags & kCpgFlagInputTruncated) != 0U) {
        fflags |= kFaultFlagInputTruncated;
      }
      if ((ev.event_flags & kCpgFlagOutputTruncated) != 0U) {
        fflags |= kFaultFlagOutputTruncated;
      }
      if ((ev.event_flags & kCpgFlagSnapshotTruncated) != 0U) {
        fflags |= kFaultFlagSnapshotTruncated;
      }
      if (ev.kind == CpgEventKind::kDiscontinuityGap || ev.gap.has_value()) {
        sum.has_gap = true;
        ++sum.gap_event_count;
        fflags |= kFaultFlagGapPresent;
        if (ev.gap.has_value()) {
          sum.dropped_event_count =
              SatAddU64(sum.dropped_event_count, ev.gap->dropped_count, sum.dropped_count_overflow);
        }
      }

      // Clock summary & optional VC single-actor tick factoring.
      const std::uint8_t tag_byte = static_cast<std::uint8_t>(ev.clock_tag);
      if (tag_byte < 8U) {
        sum.clock_summary.clock_tags_present_mask = static_cast<std::uint8_t>(
            sum.clock_summary.clock_tags_present_mask | static_cast<std::uint8_t>(1U << tag_byte));
      }

      ClockMode clock_mode = ClockMode::kNone;
      std::uint32_t vc_cp_idx = 0U;
      std::uint32_t vc_tick_off = 0U;
      bool pending_new_vc_cp = false;
      bool pending_tick_vc_cp = false;
      VectorClock pending_vc;

      if (ev.clock_tag == ClockTag::kVectorClock) {
        VectorClock vc;
        if (VectorClock::Decode(ev.clock_bytes, vc, limits.cpg_limits.max_actors) ==
            ClockStatus::kOk) {
          const std::uint64_t vc_sum = SaturatingVcSum(vc);
          if (first_vc) {
            sum.clock_summary.min_vc_sum = vc_sum;
            sum.clock_summary.max_vc_sum = vc_sum;
          } else {
            sum.clock_summary.min_vc_sum = std::min(sum.clock_summary.min_vc_sum, vc_sum);
            sum.clock_summary.max_vc_sum = std::max(sum.clock_summary.max_vc_sum, vc_sum);
          }
          MergeVcBounds(vc, first_vc, sum.clock_summary.vc_min, sum.clock_summary.vc_max,
                        limits.max_summary_vc_actors, vc_comparable);
          first_vc = false;

          // Check single-actor +1 tick relative to actor's checkpoint.
          // Require base_c > 0 so ev.actor_id is guaranteed present in the checkpoint entry list.
          if (ev.actor_id != 0ULL) {
            const auto cit = actor_vc_cp.find(ev.actor_id);
            if (cit != actor_vc_cp.end()) {
              const std::uint32_t prev_off = actor_vc_offset[ev.actor_id];
              const VectorClock& expected = cit->second.second;
              const bool can_tick = (prev_off < limits.checkpoint_stride &&
                                     prev_off < std::numeric_limits<std::uint32_t>::max());
              if (can_tick) {
                const std::uint64_t base_c = expected.Get(ev.actor_id);
                const std::uint64_t cur_c = vc.Get(ev.actor_id);
                if (base_c > 0ULL &&
                    base_c <= std::numeric_limits<std::uint64_t>::max() - (prev_off + 1U) &&
                    cur_c == base_c + static_cast<std::uint64_t>(prev_off + 1U)) {
                  // Verify every other entry matches identically.
                  bool exact_match = (vc.Size() == expected.Size());
                  if (exact_match) {
                    for (const auto& [aid, cnt] : vc.Entries()) {
                      if (aid != ev.actor_id && expected.Get(aid) != cnt) {
                        exact_match = false;
                        break;
                      }
                    }
                  }
                  if (exact_match) {
                    clock_mode = ClockMode::kVcSingleActorTick;
                    vc_cp_idx = cit->second.first;
                    vc_tick_off = prev_off + 1U;
                    pending_tick_vc_cp = true;
                  }
                }
              }
            }
            if (clock_mode != ClockMode::kVcSingleActorTick) {
              // Stage a new checkpoint; commit only if template interning succeeds.
              if (out_leaf.vc_checkpoints.size() < std::numeric_limits<std::uint32_t>::max()) {
                clock_mode = ClockMode::kVcSingleActorTick;
                vc_cp_idx = static_cast<std::uint32_t>(out_leaf.vc_checkpoints.size());
                vc_tick_off = 0U;
                pending_new_vc_cp = true;
                pending_vc = std::move(vc);
              } else {
                clock_mode = ClockMode::kLiteralResidual;
              }
            }
          } else {
            clock_mode = ClockMode::kLiteralResidual;
          }
        } else {
          vc_homogeneous = false;
          vc_comparable = false;
          fflags |= kFaultFlagInvalidClock;
          clock_mode = ClockMode::kLiteralResidual;
        }
      } else if (ev.clock_tag == ClockTag::kIntervalTreeClock) {
        vc_homogeneous = false;
        vc_comparable = false;
        IntervalTreeClock itc;
        if (IntervalTreeClock::Decode(ev.clock_bytes, itc, limits.cpg_limits.itc_limits) ==
            ClockStatus::kOk) {
          sum.clock_summary.max_itc_depth =
              std::max(sum.clock_summary.max_itc_depth, itc.EventDepth());
          sum.clock_summary.max_itc_nodes =
              std::max(sum.clock_summary.max_itc_nodes, itc.EventNodeCount());
        } else {
          fflags |= kFaultFlagInvalidClock;
        }
        clock_mode = ClockMode::kLiteralResidual;
      } else {
        if (!ev.clock_bytes.empty()) {
          vc_homogeneous = false;
          vc_comparable = false;
          fflags |= kFaultFlagInvalidClock;
          clock_mode = ClockMode::kLiteralResidual;
        } else {
          if (ev.clock_tag != ClockTag::kNone) {
            vc_homogeneous = false;
            vc_comparable = false;
          }
          clock_mode = ClockMode::kNone;
        }
      }

      if (fault_pred) {
        const std::uint32_t caller_bits = fault_pred(ev) & kFaultCallerFlagMask;
        fflags |= caller_bits;
      }
      if (fflags != 0U) {
        sum.fault_flags |= fflags;
        if ((fflags & kFaultCallerFlagMask) != 0U || (fflags & ~kFaultFlagGapPresent) != 0U) {
          sum.has_fault = true;
        }
      }

      // Columnar ID / seq stride runs.
      AppendStrideRun(out_leaf.id_runs, local_pos, ev.event_id);
      AppendStrideRun(out_leaf.seq_runs, local_pos, ev.seq_in_actor);

      // Build structural template without leaking op_dict, chunk_store, or vc_checkpoints
      // when the template dictionary is saturated.
      const bool tmpl_saturated =
          (templates.size() >= limits.max_templates || templates.size() >= kMaxSymIndex);
      bool can_intern = true;
      std::uint32_t op_id = 0U;
      const auto existing_op = op_index.find(ev.op_descriptor);
      if (existing_op != op_index.end()) {
        op_id = existing_op->second;
      } else if (tmpl_saturated) {
        stats.templates_saturated = true;
        can_intern = false;
      }

      std::optional<std::uint32_t> tid;
      std::uint8_t payload_res_mask = 0U;
      EventTemplate tmpl;
      if (can_intern) {
        tmpl.actor_id = ev.actor_id;
        tmpl.raw_kind = static_cast<std::uint8_t>(ev.kind);
        tmpl.event_flags = ev.event_flags;
        tmpl.raw_clock_tag = static_cast<std::uint8_t>(ev.clock_tag);
        tmpl.clock_mode = clock_mode;

        if (ev.causal_deps.empty()) {
          tmpl.dep_mode = DepMode::kNone;
        } else if (ev.causal_deps.size() <= 8U) {
          tmpl.dep_mode = DepMode::kTemplateDeltas;
          tmpl.dep_deltas.reserve(ev.causal_deps.size());
          for (const EventId dep : ev.causal_deps) {
            tmpl.dep_deltas.push_back(dep - ev.event_id);  // wrapping modular uint64_t
          }
        } else {
          tmpl.dep_mode = DepMode::kResidualLiterals;
        }

        auto check_or_make_payload = [&](std::span<const std::uint8_t> bytes, PayloadRef& ref,
                                         std::uint8_t bit) -> bool {
          if (bytes.empty()) {
            ref.mode = PayloadMode::kEmpty;
            return true;
          }
          if (bytes.size() > kMaxTemplateInlineBytes) {
            ref.mode = PayloadMode::kResidual;
            payload_res_mask = static_cast<std::uint8_t>(payload_res_mask | bit);
            return true;
          }
          if (tmpl_saturated) {
            const Digest256 d = HashChunk(bytes);
            if (!chunk_store.Contains(d)) {
              stats.templates_saturated = true;
              return false;
            }
            ref.mode = PayloadMode::kChunkDigest;
            ref.digest = d;
            return true;
          }
          ref = MakePayloadRef(bytes);
          return true;
        };
        if (check_or_make_payload(ev.input_bytes, tmpl.input, 1U) &&
            check_or_make_payload(ev.output_bytes, tmpl.output, 2U) &&
            check_or_make_payload(ev.state_snapshot_bytes, tmpl.snapshot, 4U)) {
          if (existing_op == op_index.end()) {
            // Only reachable when !tmpl_saturated, so InternTemplate cannot fail.
            op_id = InternOp(ev.op_descriptor);
          }
          tmpl.op_id = op_id;
          tid = InternTemplate(tmpl);
        }
      }

      if (tid.has_value()) {
        if (pending_new_vc_cp) {
          out_leaf.vc_checkpoints.push_back(pending_vc);
          actor_vc_cp[ev.actor_id] = std::make_pair(vc_cp_idx, std::move(pending_vc));
          actor_vc_offset[ev.actor_id] = 0U;
        } else if (pending_tick_vc_cp) {
          actor_vc_offset[ev.actor_id] = vc_tick_off;
        }
        syms.push_back(kSymTemplateTag | *tid);
        if (ev.gap.has_value()) {
          out_leaf.gaps.push_back(SparseGap{local_pos, *ev.gap});
        }
        if (tmpl.dep_mode == DepMode::kResidualLiterals) {
          out_leaf.dep_literals.push_back(SparseDeps{local_pos, ev.causal_deps});
        }
        if (clock_mode == ClockMode::kLiteralResidual) {
          out_leaf.clock_literals.push_back(SparseClock{local_pos, MakePayloadRef(ev.clock_bytes)});
        } else if (clock_mode == ClockMode::kVcSingleActorTick) {
          AppendVcRefRun(out_leaf.vc_ref_runs, local_pos, vc_cp_idx, vc_tick_off);
        }
        if (payload_res_mask != 0U) {
          SparsePayloadTriple trip;
          trip.local_pos = local_pos;
          trip.mask = payload_res_mask;
          if ((payload_res_mask & 1U) != 0U) {
            trip.in_bytes = ev.input_bytes;
          }
          if ((payload_res_mask & 2U) != 0U) {
            trip.out_bytes = ev.output_bytes;
          }
          if ((payload_res_mask & 4U) != 0U) {
            trip.snap_bytes = ev.state_snapshot_bytes;
          }
          out_leaf.payload_literals.push_back(std::move(trip));
        }
      } else {
        if (out_leaf.literals.size() >= kMaxSymIndex) {
          return SetError(Verdict::kResourceExhaustion, error, "literal_limit_exceeded",
                          "too many literal fallback events in leaf block");
        }
        const std::uint32_t lit_idx = static_cast<std::uint32_t>(out_leaf.literals.size());
        out_leaf.literals.push_back(ev);
        syms.push_back(kSymLiteralTag | lit_idx);
      }
    }

    sum.state_hash = block_merkle.FinalizeRoot();
    sum.clock_summary.has_comparable_bounds =
        vc_homogeneous && vc_comparable && !first_vc &&
        sum.clock_summary.clock_tags_present_mask ==
            static_cast<std::uint8_t>(1U << static_cast<std::uint8_t>(ClockTag::kVectorClock));
    if (!sum.clock_summary.has_comparable_bounds) {
      sum.clock_summary.vc_min = VectorClock{};
      sum.clock_summary.vc_max = VectorClock{};
      sum.clock_summary.min_vc_sum = 0ULL;
      sum.clock_summary.max_vc_sum = 0ULL;
    }

    sum.distinct_actor_count = actor_set.size();
    if (actor_set.size() <= kInlineActorLimit) {
      sum.actors_inline_exact.assign(actor_set.begin(), actor_set.end());
      std::sort(sum.actors_inline_exact.begin(), sum.actors_inline_exact.end());
    }
    out_leaf.actor_boundaries.reserve(actor_bounds.size());
    for (const auto& [aid, b] : actor_bounds) {
      (void)aid;
      out_leaf.actor_boundaries.push_back(b);
    }
    std::sort(
        out_leaf.actor_boundaries.begin(), out_leaf.actor_boundaries.end(),
        [](const ActorBoundary& a, const ActorBoundary& b) { return a.actor_id < b.actor_id; });

    // Apply grammar folding passes.
    CompressTandemRepeats(syms);
    CompressRepair(syms);
    CompressTandemRepeats(syms);

    out_leaf.root_syms = std::move(syms);
    out_leaf.root_prefix.reserve(out_leaf.root_syms.size() + 1U);
    out_leaf.root_prefix.push_back(0U);
    std::uint32_t acc = 0U;
    for (const std::uint32_t s : out_leaf.root_syms) {
      acc += static_cast<std::uint32_t>(SymbolEventCount(s));
      out_leaf.root_prefix.push_back(acc);
    }
    return Verdict::kClean;
  }

  static void MergeSummaries(const FoldBlockSummary& a, const FoldBlockSummary& b,
                             std::size_t max_vc_actors, FoldBlockSummary& out) {
    out = FoldBlockSummary{};
    out.start_pos = a.start_pos;
    out.event_count = a.event_count + b.event_count;
    out.state_hash = HashNode(a.state_hash, b.state_hash);
    out.min_seq = std::min(a.min_seq, b.min_seq);
    out.max_seq = std::max(a.max_seq, b.max_seq);
    out.min_event_id = std::min(a.min_event_id, b.min_event_id);
    out.max_event_id = std::max(a.max_event_id, b.max_event_id);
    out.has_gap = a.has_gap || b.has_gap;
    out.gap_event_count = a.gap_event_count + b.gap_event_count;
    out.dropped_count_overflow = a.dropped_count_overflow || b.dropped_count_overflow;
    out.dropped_event_count =
        SatAddU64(a.dropped_event_count, b.dropped_event_count, out.dropped_count_overflow);
    out.has_fault = a.has_fault || b.has_fault;
    out.fault_flags = a.fault_flags | b.fault_flags;
    out.dangling_dep_count = a.dangling_dep_count + b.dangling_dep_count;

    out.clock_summary.clock_tags_present_mask = static_cast<std::uint8_t>(
        a.clock_summary.clock_tags_present_mask | b.clock_summary.clock_tags_present_mask);
    out.clock_summary.max_itc_depth =
        std::max(a.clock_summary.max_itc_depth, b.clock_summary.max_itc_depth);
    out.clock_summary.max_itc_nodes =
        std::max(a.clock_summary.max_itc_nodes, b.clock_summary.max_itc_nodes);
    out.clock_summary.has_comparable_bounds =
        a.clock_summary.has_comparable_bounds && b.clock_summary.has_comparable_bounds;
    if (out.clock_summary.has_comparable_bounds) {
      MergeVcBoundPair(a.clock_summary.vc_min, a.clock_summary.vc_max, b.clock_summary.vc_min,
                       b.clock_summary.vc_max, max_vc_actors, out.clock_summary.vc_min,
                       out.clock_summary.vc_max, out.clock_summary.has_comparable_bounds);
      if (out.clock_summary.has_comparable_bounds) {
        out.clock_summary.min_vc_sum =
            std::min(a.clock_summary.min_vc_sum, b.clock_summary.min_vc_sum);
        out.clock_summary.max_vc_sum =
            std::max(a.clock_summary.max_vc_sum, b.clock_summary.max_vc_sum);
      } else {
        out.clock_summary.min_vc_sum = 0ULL;
        out.clock_summary.max_vc_sum = 0ULL;
      }
    }

    out.actor_bloom = a.actor_bloom;
    BloomMerge(out.actor_bloom, b.actor_bloom);
    out.peer_actor_bloom = a.peer_actor_bloom;
    BloomMerge(out.peer_actor_bloom, b.peer_actor_bloom);

    if (a.distinct_actor_count <= kInlineActorLimit &&
        b.distinct_actor_count <= kInlineActorLimit) {
      std::vector<ActorId> merged;
      merged.reserve(a.actors_inline_exact.size() + b.actors_inline_exact.size());
      std::set_union(a.actors_inline_exact.begin(), a.actors_inline_exact.end(),
                     b.actors_inline_exact.begin(), b.actors_inline_exact.end(),
                     std::back_inserter(merged));
      out.distinct_actor_count = merged.size();
      if (merged.size() <= kInlineActorLimit) {
        out.actors_inline_exact = std::move(merged);
      }
    } else {
      out.distinct_actor_count = std::max(a.distinct_actor_count, b.distinct_actor_count);
    }
  }

  void BuildUpperTree() {
    nodes.clear();
    if (leaves.empty()) {
      root_digest = HashEmptyRoot();
      root_node_index = 0U;
      stats.leaf_blocks = 0ULL;
      stats.tree_nodes = 0ULL;
      return;
    }
    // Create leaf TreeNodes first.
    std::vector<std::size_t> level;
    level.reserve(leaves.size());
    for (std::size_t i = 0U; i < leaves.size(); ++i) {
      TreeNode n;
      n.is_leaf = true;
      n.leaf_index = i;
      n.summary = leaves[i].summary;
      level.push_back(nodes.size());
      nodes.push_back(std::move(n));
    }
    // Left-to-right RFC 6962 binary pairing (odd rightmost node promoted unchanged).
    while (level.size() > 1U) {
      std::vector<std::size_t> next;
      next.reserve((level.size() + 1U) / 2U);
      for (std::size_t i = 0U; i < level.size(); i += 2U) {
        if (i + 1U < level.size()) {
          TreeNode parent;
          parent.left = level[i];
          parent.right = level[i + 1U];
          parent.is_leaf = false;
          MergeSummaries(nodes[parent.left].summary, nodes[parent.right].summary,
                         limits.max_summary_vc_actors, parent.summary);
          next.push_back(nodes.size());
          nodes.push_back(std::move(parent));
        } else {
          next.push_back(level[i]);
        }
      }
      level = std::move(next);
    }
    root_node_index = level[0];
    root_digest = nodes[root_node_index].summary.state_hash;
    stats.leaf_blocks = static_cast<std::uint64_t>(leaves.size());
    stats.tree_nodes = static_cast<std::uint64_t>(nodes.size());
  }

  static void UpdateExtMin(std::uint64_t& dst, std::uint64_t val) noexcept {
    if (dst == kFoldMissingPos || val < dst) {
      dst = val;
    }
  }

  static void UpdateExtMax(std::uint64_t& dst, std::uint64_t val) noexcept {
    if (dst == kFoldMissingPos || val > dst) {
      dst = val;
    }
  }

  Verdict BuildCrossEdgeIndexFromUnfolded(Diagnostic& error) {
    cross_edges.clear();
    cross_in_offsets.assign(leaves.size() + 1U, 0U);
    cross_out_offsets.assign(leaves.size() + 1U, 0U);
    cross_out_idx.clear();
    stats.cross_index_complete = true;
    stats.cross_edges_indexed = 0ULL;

    if (leaves.empty()) {
      return Verdict::kClean;
    }

    // First pass: map event_id -> (global_pos, actor_id).
    struct IdLoc {
      std::uint64_t pos = 0ULL;
      ActorId actor = 0ULL;
    };
    std::unordered_map<EventId, IdLoc> id_map;
    id_map.reserve(static_cast<std::size_t>(total_events));
    CpgEvent tmp;
    for (std::uint64_t i = 0ULL; i < total_events; ++i) {
      const Verdict v = EventAt(i, tmp, error);
      if (v != Verdict::kClean) {
        return v;
      }
      id_map.emplace(tmp.event_id, IdLoc{i, tmp.actor_id});
    }

    // Reset leaf crossing counters.
    for (LeafBlock& leaf : leaves) {
      leaf.summary.inbound_cross_count = 0ULL;
      leaf.summary.outbound_cross_count = 0ULL;
      leaf.summary.dangling_dep_count = 0ULL;
      leaf.summary.min_external_src_pos = kFoldMissingPos;
      leaf.summary.max_external_src_pos = kFoldMissingPos;
      leaf.summary.min_external_dst_pos = kFoldMissingPos;
      leaf.summary.max_external_dst_pos = kFoldMissingPos;
      leaf.summary.peer_actor_bloom = {};
    }

    // Second pass: collect cross-leaf causal_deps edges sorted by dst_leaf.
    for (std::size_t dst_leaf = 0U; dst_leaf < leaves.size(); ++dst_leaf) {
      cross_in_offsets[dst_leaf] = cross_edges.size();
      const LeafBlock& lf = leaves[dst_leaf];
      for (std::uint32_t li = 0U; li < lf.event_count; ++li) {
        const std::uint64_t dst_pos = lf.start_pos + li;
        const Verdict v = EventAt(dst_pos, tmp, error);
        if (v != Verdict::kClean) {
          return v;
        }
        for (const EventId dep_id : tmp.causal_deps) {
          const auto it = id_map.find(dep_id);
          if (it == id_map.end()) {
            ++leaves[dst_leaf].summary.dangling_dep_count;
            leaves[dst_leaf].summary.fault_flags |= kFaultFlagDanglingDep;
            leaves[dst_leaf].summary.has_fault = true;
            if (cross_edges.size() >= limits.max_indexed_cross_edges) {
              stats.cross_index_complete = false;
              return SetError(
                  Verdict::kResourceExhaustion, error, "max_cross_edges_exceeded",
                  "cross-leaf causal edge count exceeds limits.max_indexed_cross_edges");
            }
            cross_edges.push_back(CrossEdge{dep_id, kFoldMissingPos, tmp.event_id, dst_pos});
            continue;
          }
          const std::uint64_t src_pos = it->second.pos;
          const std::size_t src_leaf = static_cast<std::size_t>(src_pos / block_events);
          if (src_leaf == dst_leaf) {
            continue;
          }
          if (cross_edges.size() >= limits.max_indexed_cross_edges) {
            stats.cross_index_complete = false;
            return SetError(Verdict::kResourceExhaustion, error, "max_cross_edges_exceeded",
                            "cross-leaf causal edge count exceeds limits.max_indexed_cross_edges");
          }
          cross_edges.push_back(CrossEdge{dep_id, src_pos, tmp.event_id, dst_pos});
          ++leaves[dst_leaf].summary.inbound_cross_count;
          UpdateExtMin(leaves[dst_leaf].summary.min_external_src_pos, src_pos);
          UpdateExtMax(leaves[dst_leaf].summary.max_external_src_pos, src_pos);
          BloomInsert(leaves[dst_leaf].summary.peer_actor_bloom, it->second.actor);

          ++leaves[src_leaf].summary.outbound_cross_count;
          UpdateExtMin(leaves[src_leaf].summary.min_external_dst_pos, dst_pos);
          UpdateExtMax(leaves[src_leaf].summary.max_external_dst_pos, dst_pos);
          BloomInsert(leaves[src_leaf].summary.peer_actor_bloom, tmp.actor_id);
        }
      }
    }
    cross_in_offsets[leaves.size()] = cross_edges.size();

    // Build outbound CSR cross_out_offsets / cross_out_idx (excluding dangling edges).
    std::vector<std::size_t> out_counts(leaves.size(), 0U);
    std::size_t non_dangling_count = 0U;
    for (const CrossEdge& e : cross_edges) {
      if (e.src_pos != kFoldMissingPos) {
        ++out_counts[static_cast<std::size_t>(e.src_pos / block_events)];
        ++non_dangling_count;
      }
    }
    std::size_t acc = 0U;
    for (std::size_t i = 0U; i < leaves.size(); ++i) {
      cross_out_offsets[i] = acc;
      acc += out_counts[i];
    }
    cross_out_offsets[leaves.size()] = acc;
    if (cross_edges.size() > std::numeric_limits<std::uint32_t>::max()) {
      stats.cross_index_complete = false;
      return SetError(Verdict::kResourceExhaustion, error, "max_cross_edges_exceeded",
                      "cross-leaf causal edge index exceeds uint32_t capacity");
    }
    cross_out_idx.assign(non_dangling_count, 0U);
    std::vector<std::size_t> cursor = cross_out_offsets;
    for (std::size_t ei = 0U; ei < cross_edges.size(); ++ei) {
      if (cross_edges[ei].src_pos == kFoldMissingPos) {
        continue;
      }
      const std::size_t sl = static_cast<std::size_t>(cross_edges[ei].src_pos / block_events);
      cross_out_idx[cursor[sl]++] = static_cast<std::uint32_t>(ei);
    }

    stats.cross_edges_indexed = static_cast<std::uint64_t>(cross_edges.size());
    feature_flags |= kRftfOptHasCrossIndex;
    RecomputeInternalSummariesFromLeaves();
    return Verdict::kClean;
  }

  void RecomputeInternalSummariesFromLeaves() {
    if (nodes.empty()) {
      return;
    }
    // Nodes were appended bottom-up, so forward scan guarantees children precede parents.
    for (TreeNode& n : nodes) {
      if (n.is_leaf) {
        n.summary = leaves[n.leaf_index].summary;
        continue;
      }
      const FoldBlockSummary& a = nodes[n.left].summary;
      const FoldBlockSummary& b = nodes[n.right].summary;
      const std::uint64_t start = a.start_pos;
      const std::uint64_t end = a.start_pos + a.event_count + b.event_count;
      MergeSummaries(a, b, limits.max_summary_vc_actors, n.summary);

      // Compute exact node-level inbound/outbound counts and external min/max bounds
      // directly from leaf CSR edges, excluding dangling deps (counted in dangling_dep_count).
      n.summary.inbound_cross_count = 0ULL;
      n.summary.outbound_cross_count = 0ULL;
      n.summary.min_external_src_pos = kFoldMissingPos;
      n.summary.max_external_src_pos = kFoldMissingPos;
      n.summary.min_external_dst_pos = kFoldMissingPos;
      n.summary.max_external_dst_pos = kFoldMissingPos;
      const std::size_t l_begin = static_cast<std::size_t>(start / block_events);
      const std::size_t l_end = static_cast<std::size_t>((end + block_events - 1U) / block_events);
      if (cross_in_offsets.size() == leaves.size() + 1U &&
          cross_out_offsets.size() == leaves.size() + 1U) {
        for (std::size_t lf = l_begin; lf < l_end; ++lf) {
          for (std::size_t ei = cross_in_offsets[lf]; ei < cross_in_offsets[lf + 1U]; ++ei) {
            const std::uint64_t src_pos = cross_edges[ei].src_pos;
            if (src_pos == kFoldMissingPos) {
              continue;
            }
            if (src_pos < start || src_pos >= end) {
              ++n.summary.inbound_cross_count;
              UpdateExtMin(n.summary.min_external_src_pos, src_pos);
              UpdateExtMax(n.summary.max_external_src_pos, src_pos);
            }
          }
          for (std::size_t oi = cross_out_offsets[lf]; oi < cross_out_offsets[lf + 1U]; ++oi) {
            const CrossEdge& e = cross_edges[cross_out_idx[oi]];
            if (e.dst_pos < start || e.dst_pos >= end) {
              ++n.summary.outbound_cross_count;
              UpdateExtMin(n.summary.min_external_dst_pos, e.dst_pos);
              UpdateExtMax(n.summary.max_external_dst_pos, e.dst_pos);
            }
          }
        }
      }
    }
  }

  Verdict ResolvePayloadRef(const PayloadRef& ref, std::vector<std::uint8_t>& out,
                            Diagnostic& error) const {
    if (ref.mode == PayloadMode::kEmpty) {
      out.clear();
      return Verdict::kClean;
    }
    if (ref.mode == PayloadMode::kInline) {
      out = ref.inline_bytes;
      return Verdict::kClean;
    }
    if (ref.mode == PayloadMode::kChunkDigest) {
      return chunk_store.Get(ref.digest, out, error, /*verify_integrity=*/true);
    }
    out.clear();
    return Verdict::kClean;
  }

  Verdict MaterializeLeafEvent(const LeafBlock& lf, std::uint32_t local_pos, std::uint32_t leaf_sym,
                               CpgEvent& out, Diagnostic& error) const {
    if ((leaf_sym & kSymKindMask) == kSymLiteralTag) {
      const std::uint32_t idx = leaf_sym & kSymIndexMask;
      if (idx >= lf.literals.size()) {
        return SetError(Verdict::kMalformedInput, error, "invalid_literal_index",
                        "literal index out of bounds");
      }
      out = lf.literals[idx];
      return Verdict::kClean;
    }
    if ((leaf_sym & kSymKindMask) != kSymTemplateTag) {
      return SetError(Verdict::kMalformedInput, error, "invalid_leaf_symbol",
                      "unexpected symbol tag at leaf");
    }
    const std::uint32_t tid = leaf_sym & kSymIndexMask;
    if (tid >= templates.size()) {
      return SetError(Verdict::kMalformedInput, error, "invalid_template_id",
                      "template index out of bounds");
    }
    const EventTemplate& tmpl = templates[tid];
    out = CpgEvent{};
    out.event_id = LookupStrideRun(lf.id_runs, local_pos);
    out.actor_id = tmpl.actor_id;
    out.seq_in_actor = LookupStrideRun(lf.seq_runs, local_pos);
    out.kind = static_cast<CpgEventKind>(tmpl.raw_kind);
    out.event_flags = tmpl.event_flags;
    out.clock_tag = static_cast<ClockTag>(tmpl.raw_clock_tag);
    if (tmpl.op_id >= op_dict.size()) {
      return SetError(Verdict::kMalformedInput, error, "invalid_op_id", "op index out of bounds");
    }
    out.op_descriptor = op_dict[tmpl.op_id];

    if (const SparseGap* g = LookupSparse(lf.gaps, local_pos); g != nullptr) {
      out.gap = g->gap;
    }

    if (tmpl.dep_mode == DepMode::kTemplateDeltas) {
      out.causal_deps.reserve(tmpl.dep_deltas.size());
      for (const std::uint64_t delta : tmpl.dep_deltas) {
        out.causal_deps.push_back(out.event_id + delta);  // modular uint64_t inverse
      }
    } else if (tmpl.dep_mode == DepMode::kResidualLiterals) {
      const SparseDeps* sd = LookupSparse(lf.dep_literals, local_pos);
      if (sd == nullptr) {
        return SetError(Verdict::kMalformedInput, error, "missing_dep_residual",
                        "missing residual causal_deps entry");
      }
      out.causal_deps = sd->deps;
    }

    if (tmpl.clock_mode == ClockMode::kLiteralResidual) {
      const SparseClock* sc = LookupSparse(lf.clock_literals, local_pos);
      if (sc == nullptr) {
        return SetError(Verdict::kMalformedInput, error, "missing_clock_residual",
                        "missing residual clock entry");
      }
      const Verdict cv = ResolvePayloadRef(sc->ref, out.clock_bytes, error);
      if (cv != Verdict::kClean) {
        return cv;
      }
    } else if (tmpl.clock_mode == ClockMode::kVcSingleActorTick) {
      std::uint32_t cp_idx = 0U;
      std::uint32_t tick_off = 0U;
      if (!LookupVcRef(lf.vc_ref_runs, local_pos, cp_idx, tick_off) ||
          cp_idx >= lf.vc_checkpoints.size()) {
        return SetError(Verdict::kMalformedInput, error, "missing_vc_checkpoint",
                        "invalid VC checkpoint reference");
      }
      const VectorClock& base = lf.vc_checkpoints[cp_idx];
      if (tick_off == 0U) {
        out.clock_bytes = base.Encode();
      } else {
        std::vector<std::uint8_t> buf;
        AppendLe32(buf, static_cast<std::uint32_t>(base.Size()));
        for (const auto& [aid, cnt] : base.Entries()) {
          AppendLe64(buf, aid);
          if (aid == out.actor_id) {
            if (cnt > std::numeric_limits<std::uint64_t>::max() - tick_off) {
              return SetError(Verdict::kMalformedInput, error, "vc_tick_overflow",
                              "VC checkpoint tick overflow");
            }
            AppendLe64(buf, cnt + tick_off);
          } else {
            AppendLe64(buf, cnt);
          }
        }
        out.clock_bytes = std::move(buf);
      }
    }

    const SparsePayloadTriple* trip = LookupSparse(lf.payload_literals, local_pos);
    auto load_p = [&](const PayloadRef& ref, std::uint8_t bit, std::vector<std::uint8_t>& dst) {
      if (ref.mode == PayloadMode::kResidual) {
        if (trip == nullptr || (trip->mask & bit) == 0U) {
          return SetError(Verdict::kMalformedInput, error, "missing_payload_residual",
                          "missing residual payload bytes");
        }
        dst = (bit == 1U) ? trip->in_bytes : ((bit == 2U) ? trip->out_bytes : trip->snap_bytes);
        return Verdict::kClean;
      }
      return ResolvePayloadRef(ref, dst, error);
    };
    Verdict pv = load_p(tmpl.input, 1U, out.input_bytes);
    if (pv != Verdict::kClean) {
      return pv;
    }
    pv = load_p(tmpl.output, 2U, out.output_bytes);
    if (pv != Verdict::kClean) {
      return pv;
    }
    return load_p(tmpl.snapshot, 4U, out.state_snapshot_bytes);
  }

  Verdict DescendSymbol(std::uint32_t sym, std::uint32_t offset, std::uint32_t& out_leaf_sym,
                        Diagnostic& error) const {
    std::uint32_t cur = sym;
    std::uint32_t off = offset;
    for (std::size_t depth = 0U; depth <= limits.max_rule_depth + 2U; ++depth) {
      if ((cur & kSymKindMask) != kSymRuleTag) {
        if (off != 0U) {
          return SetError(Verdict::kMalformedInput, error, "symbol_offset_oob",
                          "offset non-zero at leaf symbol");
        }
        out_leaf_sym = cur;
        return Verdict::kClean;
      }
      const std::uint32_t ridx = cur & kSymIndexMask;
      if (ridx >= rules.size()) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rule_index",
                        "rule index out of bounds");
      }
      const RuleEntry& r = rules[ridx];
      if (r.is_repeat) {
        const std::uint64_t body_len = SymbolEventCount(r.a);
        if (body_len == 0ULL) {
          return SetError(Verdict::kMalformedInput, error, "empty_repeat_body",
                          "repeat body has zero event count");
        }
        off = static_cast<std::uint32_t>(off % body_len);
        cur = r.a;
      } else {
        const std::uint64_t left_len = SymbolEventCount(r.a);
        if (off < left_len) {
          cur = r.a;
        } else {
          off = static_cast<std::uint32_t>(off - left_len);
          cur = r.b_or_count;
        }
      }
    }
    return SetError(Verdict::kMalformedInput, error, "rule_depth_exceeded",
                    "grammar descent exceeded max_rule_depth");
  }

  Verdict EventAt(std::uint64_t index, CpgEvent& out, Diagnostic& error) const {
    if (index >= total_events || leaves.empty()) {
      return SetError(Verdict::kMalformedInput, error, "event_index_oob",
                      "event index out of bounds");
    }
    const std::size_t leaf_idx = static_cast<std::size_t>(index / block_events);
    const std::uint32_t local_pos = static_cast<std::uint32_t>(index % block_events);
    const LeafBlock& lf = leaves[leaf_idx];
    const auto it = std::upper_bound(lf.root_prefix.begin(), lf.root_prefix.end(), local_pos);
    if (it == lf.root_prefix.begin() || std::prev(it) >= lf.root_prefix.end() - 1) {
      return SetError(Verdict::kMalformedInput, error, "leaf_prefix_oob",
                      "local_pos outside leaf root prefix sums");
    }
    const std::size_t sym_pos =
        static_cast<std::size_t>(std::distance(lf.root_prefix.begin(), std::prev(it)));
    const std::uint32_t sym_off = local_pos - lf.root_prefix[sym_pos];
    std::uint32_t leaf_sym = 0U;
    const Verdict dv = DescendSymbol(lf.root_syms[sym_pos], sym_off, leaf_sym, error);
    if (dv != Verdict::kClean) {
      return dv;
    }
    return MaterializeLeafEvent(lf, local_pos, leaf_sym, out, error);
  }

  Verdict ExpandLeafRange(std::size_t leaf_idx, std::uint32_t start_local, std::uint32_t count,
                          const std::function<Verdict(const CpgEvent&, Diagnostic&)>& cb,
                          Diagnostic& error) const {
    const LeafBlock& lf = leaves[leaf_idx];
    if (count == 0U) {
      return Verdict::kClean;
    }
    const std::uint32_t end_local = start_local + count;
    // Locate starting root symbol.
    const auto it = std::upper_bound(lf.root_prefix.begin(), lf.root_prefix.end(), start_local);
    if (it == lf.root_prefix.begin()) {
      return SetError(Verdict::kMalformedInput, error, "leaf_prefix_oob", "invalid leaf prefix");
    }
    std::size_t sym_idx =
        static_cast<std::size_t>(std::distance(lf.root_prefix.begin(), std::prev(it)));
    std::uint32_t cur_local = start_local;
    CpgEvent ev;

    struct IterFrame {
      std::uint32_t sym = 0U;
      std::uint32_t next_rep = 0U;  // for repeat node: next iteration index (1..count)
      std::uint32_t total_rep = 0U;
      std::uint32_t skip = 0U;
      bool resume_rep = false;
    };
    std::vector<IterFrame> istack;

    while (cur_local < end_local && sym_idx < lf.root_syms.size()) {
      istack.clear();
      istack.push_back(
          IterFrame{lf.root_syms[sym_idx], 0U, 0U, cur_local - lf.root_prefix[sym_idx], false});
      while (!istack.empty() && cur_local < end_local) {
        IterFrame f = istack.back();
        istack.pop_back();
        if (f.resume_rep) {
          if (f.next_rep < f.total_rep) {
            istack.push_back(IterFrame{f.sym, f.next_rep + 1U, f.total_rep, 0U, true});
            istack.push_back(IterFrame{rules[f.sym & kSymIndexMask].a, 0U, 0U, 0U, false});
          }
          continue;
        }
        if ((f.sym & kSymKindMask) != kSymRuleTag) {
          const Verdict mv = MaterializeLeafEvent(lf, cur_local, f.sym, ev, error);
          if (mv != Verdict::kClean) {
            return mv;
          }
          const Verdict cv = cb(ev, error);
          if (cv != Verdict::kClean) {
            return cv;
          }
          ++cur_local;
          continue;
        }
        const std::uint32_t ridx = f.sym & kSymIndexMask;
        if (ridx >= rules.size()) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rule_index",
                          "rule index out of bounds");
        }
        const RuleEntry& r = rules[ridx];
        if (r.is_repeat) {
          const std::uint64_t bl = SymbolEventCount(r.a);
          const std::uint32_t first_rep = static_cast<std::uint32_t>(f.skip / bl);
          const std::uint32_t inner_skip = static_cast<std::uint32_t>(f.skip % bl);
          if (first_rep < r.b_or_count) {
            if (first_rep + 1U < r.b_or_count) {
              istack.push_back(IterFrame{f.sym, first_rep + 1U, r.b_or_count, 0U, true});
            }
            istack.push_back(IterFrame{r.a, 0U, 0U, inner_skip, false});
          }
        } else {
          const std::uint64_t ll = SymbolEventCount(r.a);
          if (f.skip < ll) {
            istack.push_back(IterFrame{r.b_or_count, 0U, 0U, 0U, false});
            istack.push_back(IterFrame{r.a, 0U, 0U, f.skip, false});
          } else {
            istack.push_back(
                IterFrame{r.b_or_count, 0U, 0U, static_cast<std::uint32_t>(f.skip - ll), false});
          }
        }
      }
      ++sym_idx;
    }
    return Verdict::kClean;
  }

  void FinalizeStats() {
    stats.mode = mode;
    stats.bit_identical = (mode == FoldMode::kBitIdentical);
    stats.folded_events = total_events;
    stats.unique_templates = static_cast<std::uint64_t>(templates.size());
    stats.grammar_rules = static_cast<std::uint64_t>(rules.size());
    const ChunkStoreStats cs = chunk_store.Stats();
    stats.unique_chunks = cs.unique_chunks;
    stats.unique_chunk_bytes = cs.unique_bytes;
    stats.logical_chunk_bytes = cs.logical_bytes;
  }

  Verdict FinalizeFromLeaves(std::vector<Digest256>* all_leaf_digests, Diagnostic& error) {
    BuildUpperTree();
    if (has_full_merkle && all_leaf_digests != nullptr) {
      MerkleLimits mlim;
      mlim.max_leaves = limits.max_events;
      const Verdict mv =
          MerkleTree::BuildFromLeafDigests(*all_leaf_digests, full_merkle, error, mlim);
      if (mv != Verdict::kClean) {
        return mv;
      }
      feature_flags |= kRftfOptHasFullMerkle;
    }
    const Verdict cv = BuildCrossEdgeIndexFromUnfolded(error);
    if (cv != Verdict::kClean) {
      return cv;
    }
    FinalizeStats();
    return Verdict::kClean;
  }

  Verdict VerifyAndRebuildAfterDecode(bool verify_merkle, const Digest256& trailer_root,
                                      Diagnostic& error) {
    // Validate root_prefix & symbols in every leaf block.
    std::uint64_t expected_start = 0ULL;
    std::vector<Digest256> all_leaf_digests;
    std::vector<std::uint8_t> decoded_dangling_flag;
    if (verify_merkle) {
      decoded_dangling_flag.reserve(leaves.size());
      if (has_full_merkle) {
        all_leaf_digests.reserve(static_cast<std::size_t>(total_events));
      }
    }

    for (std::size_t li = 0U; li < leaves.size(); ++li) {
      LeafBlock& lf = leaves[li];
      lf.start_pos = expected_start;
      if (li + 1U < leaves.size() && lf.event_count != block_events) {
        return SetError(Verdict::kMalformedInput, error, "non_aligned_leaf_block",
                        "interior leaf block must contain exactly block_events events");
      }
      if (lf.event_count == 0U || lf.event_count > block_events) {
        return SetError(Verdict::kMalformedInput, error, "invalid_leaf_event_count",
                        "leaf block event_count out of range");
      }
      for (const ActorBoundary& ab : lf.actor_boundaries) {
        if (ab.first_pos < lf.start_pos || ab.last_pos >= lf.start_pos + lf.event_count) {
          return SetError(Verdict::kMalformedInput, error, "actor_boundaries_mismatch",
                          "leaf actor_boundaries position outside leaf bounds");
        }
      }
      lf.root_prefix.clear();
      lf.root_prefix.reserve(lf.root_syms.size() + 1U);
      lf.root_prefix.push_back(0U);
      std::uint64_t sum = 0ULL;
      for (const std::uint32_t s : lf.root_syms) {
        const std::uint32_t kind = s & kSymKindMask;
        const std::uint32_t idx = s & kSymIndexMask;
        if (kind == kSymTemplateTag && idx >= templates.size()) {
          return SetError(Verdict::kMalformedInput, error, "invalid_template_id",
                          "leaf references unknown template");
        }
        if (kind == kSymRuleTag && idx >= rules.size()) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rule_index",
                          "leaf references unknown rule");
        }
        if (kind == kSymLiteralTag && idx >= lf.literals.size()) {
          return SetError(Verdict::kMalformedInput, error, "invalid_literal_index",
                          "leaf references unknown literal");
        }
        if (kind == kSymKindMask) {
          return SetError(Verdict::kMalformedInput, error, "invalid_symbol_tag",
                          "unknown symbol tag in leaf block");
        }
        if (!CheckedAddU64(sum, SymbolEventCount(s), sum) || sum > lf.event_count) {
          return SetError(Verdict::kMalformedInput, error, "leaf_event_count_mismatch",
                          "leaf symbol counts exceed block event_count");
        }
        lf.root_prefix.push_back(static_cast<std::uint32_t>(sum));
      }
      if (sum != lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "leaf_event_count_mismatch",
                        "leaf symbol counts do not equal block event_count");
      }
      if (verify_merkle) {
        MerkleBuilder bm;
        std::vector<std::uint8_t> buf;
        FoldBlockSummary exp_sum;
        exp_sum.start_pos = lf.start_pos;
        exp_sum.event_count = lf.event_count;
        std::unordered_set<ActorId> actor_set;
        std::unordered_map<ActorId, ActorBoundary> actor_bounds;
        bool first_ev = true;
        bool first_vc = true;
        bool vc_homogeneous = true;
        bool vc_comparable = true;
        std::uint64_t local_idx = 0ULL;

        const Verdict ev_v = ExpandLeafRange(
            li, 0U, lf.event_count,
            [&](const CpgEvent& e, Diagnostic& /*cb_err*/) {
              EncodeCanonicalEventLeaf(e, buf);
              const Digest256 d = HashLeaf(buf);
              bm.PushLeafDigest(d);
              if (has_full_merkle) {
                all_leaf_digests.push_back(d);
              }
              const std::uint64_t global_pos = lf.start_pos + local_idx;
              ++local_idx;
              if (first_ev) {
                exp_sum.min_seq = e.seq_in_actor;
                exp_sum.max_seq = e.seq_in_actor;
                exp_sum.min_event_id = e.event_id;
                exp_sum.max_event_id = e.event_id;
                first_ev = false;
              } else {
                exp_sum.min_seq = std::min(exp_sum.min_seq, e.seq_in_actor);
                exp_sum.max_seq = std::max(exp_sum.max_seq, e.seq_in_actor);
                exp_sum.min_event_id = std::min(exp_sum.min_event_id, e.event_id);
                exp_sum.max_event_id = std::max(exp_sum.max_event_id, e.event_id);
              }
              actor_set.insert(e.actor_id);
              BloomInsert(exp_sum.actor_bloom, e.actor_id);
              auto [abit, ains] = actor_bounds.emplace(
                  e.actor_id, ActorBoundary{e.actor_id, e.seq_in_actor, e.seq_in_actor, global_pos,
                                            global_pos});
              if (!ains) {
                abit->second.last_seq = e.seq_in_actor;
                abit->second.last_pos = global_pos;
              }

              std::uint32_t fflags = 0U;
              if ((e.event_flags & kCpgFlagInputTruncated) != 0U) {
                fflags |= kFaultFlagInputTruncated;
              }
              if ((e.event_flags & kCpgFlagOutputTruncated) != 0U) {
                fflags |= kFaultFlagOutputTruncated;
              }
              if ((e.event_flags & kCpgFlagSnapshotTruncated) != 0U) {
                fflags |= kFaultFlagSnapshotTruncated;
              }
              if (e.kind == CpgEventKind::kDiscontinuityGap || e.gap.has_value()) {
                exp_sum.has_gap = true;
                ++exp_sum.gap_event_count;
                fflags |= kFaultFlagGapPresent;
                if (e.gap.has_value()) {
                  exp_sum.dropped_event_count =
                      SatAddU64(exp_sum.dropped_event_count, e.gap->dropped_count,
                                exp_sum.dropped_count_overflow);
                }
              }

              const std::uint8_t tag_byte = static_cast<std::uint8_t>(e.clock_tag);
              if (tag_byte < 8U) {
                exp_sum.clock_summary.clock_tags_present_mask =
                    static_cast<std::uint8_t>(exp_sum.clock_summary.clock_tags_present_mask |
                                              static_cast<std::uint8_t>(1U << tag_byte));
              }
              if (e.clock_tag == ClockTag::kVectorClock) {
                VectorClock vc;
                if (VectorClock::Decode(e.clock_bytes, vc, limits.cpg_limits.max_actors) ==
                    ClockStatus::kOk) {
                  const std::uint64_t vc_sum = SaturatingVcSum(vc);
                  if (first_vc) {
                    exp_sum.clock_summary.min_vc_sum = vc_sum;
                    exp_sum.clock_summary.max_vc_sum = vc_sum;
                  } else {
                    exp_sum.clock_summary.min_vc_sum =
                        std::min(exp_sum.clock_summary.min_vc_sum, vc_sum);
                    exp_sum.clock_summary.max_vc_sum =
                        std::max(exp_sum.clock_summary.max_vc_sum, vc_sum);
                  }
                  MergeVcBounds(vc, first_vc, exp_sum.clock_summary.vc_min,
                                exp_sum.clock_summary.vc_max, limits.max_summary_vc_actors,
                                vc_comparable);
                  first_vc = false;
                } else {
                  vc_homogeneous = false;
                  vc_comparable = false;
                  fflags |= kFaultFlagInvalidClock;
                }
              } else if (e.clock_tag == ClockTag::kIntervalTreeClock) {
                vc_homogeneous = false;
                vc_comparable = false;
                IntervalTreeClock itc;
                if (IntervalTreeClock::Decode(e.clock_bytes, itc, limits.cpg_limits.itc_limits) ==
                    ClockStatus::kOk) {
                  exp_sum.clock_summary.max_itc_depth =
                      std::max(exp_sum.clock_summary.max_itc_depth, itc.EventDepth());
                  exp_sum.clock_summary.max_itc_nodes =
                      std::max(exp_sum.clock_summary.max_itc_nodes, itc.EventNodeCount());
                } else {
                  fflags |= kFaultFlagInvalidClock;
                }
              } else {
                if (!e.clock_bytes.empty()) {
                  vc_homogeneous = false;
                  vc_comparable = false;
                  fflags |= kFaultFlagInvalidClock;
                } else if (e.clock_tag != ClockTag::kNone) {
                  vc_homogeneous = false;
                  vc_comparable = false;
                }
              }
              exp_sum.fault_flags |= fflags;
              return Verdict::kClean;
            },
            error);
        if (ev_v != Verdict::kClean) {
          return ev_v;
        }
        const Digest256 computed = bm.FinalizeRoot();
        if (!DigestEqual(computed, lf.summary.state_hash)) {
          return SetError(Verdict::kMalformedInput, error, "merkle_root_mismatch",
                          "leaf block Merkle root mismatch");
        }

        exp_sum.clock_summary.has_comparable_bounds =
            vc_homogeneous && vc_comparable && !first_vc &&
            exp_sum.clock_summary.clock_tags_present_mask ==
                static_cast<std::uint8_t>(1U << static_cast<std::uint8_t>(ClockTag::kVectorClock));
        if (!exp_sum.clock_summary.has_comparable_bounds) {
          exp_sum.clock_summary.vc_min = VectorClock{};
          exp_sum.clock_summary.vc_max = VectorClock{};
          exp_sum.clock_summary.min_vc_sum = 0ULL;
          exp_sum.clock_summary.max_vc_sum = 0ULL;
        }
        exp_sum.distinct_actor_count = actor_set.size();
        if (actor_set.size() <= kInlineActorLimit) {
          exp_sum.actors_inline_exact.assign(actor_set.begin(), actor_set.end());
          std::sort(exp_sum.actors_inline_exact.begin(), exp_sum.actors_inline_exact.end());
        }
        std::vector<ActorBoundary> exp_bounds;
        exp_bounds.reserve(actor_bounds.size());
        for (const auto& [aid, b] : actor_bounds) {
          (void)aid;
          exp_bounds.push_back(b);
        }
        std::sort(
            exp_bounds.begin(), exp_bounds.end(),
            [](const ActorBoundary& a, const ActorBoundary& b) { return a.actor_id < b.actor_id; });

        const FoldBlockSummary& got = lf.summary;
        const bool base_summary_ok =
            got.min_seq == exp_sum.min_seq && got.max_seq == exp_sum.max_seq &&
            got.min_event_id == exp_sum.min_event_id && got.max_event_id == exp_sum.max_event_id &&
            got.has_gap == exp_sum.has_gap && got.gap_event_count == exp_sum.gap_event_count &&
            got.dropped_event_count == exp_sum.dropped_event_count &&
            got.dropped_count_overflow == exp_sum.dropped_count_overflow &&
            (got.fault_flags & ~(kFaultCallerFlagMask | kFaultFlagDanglingDep)) ==
                exp_sum.fault_flags &&
            got.has_fault == ((got.fault_flags & ~kFaultFlagGapPresent) != 0U) &&
            got.clock_summary.clock_tags_present_mask ==
                exp_sum.clock_summary.clock_tags_present_mask &&
            got.clock_summary.has_comparable_bounds ==
                exp_sum.clock_summary.has_comparable_bounds &&
            got.clock_summary.max_itc_depth == exp_sum.clock_summary.max_itc_depth &&
            got.clock_summary.max_itc_nodes == exp_sum.clock_summary.max_itc_nodes &&
            got.actor_bloom == exp_sum.actor_bloom &&
            got.distinct_actor_count == exp_sum.distinct_actor_count &&
            got.actors_inline_exact == exp_sum.actors_inline_exact;
        if (!base_summary_ok) {
          return SetError(Verdict::kMalformedInput, error, "summary_mismatch",
                          "RFTF leaf block summary does not match unfolded events");
        }
        if (exp_sum.clock_summary.has_comparable_bounds) {
          if (got.clock_summary.min_vc_sum != exp_sum.clock_summary.min_vc_sum ||
              got.clock_summary.max_vc_sum != exp_sum.clock_summary.max_vc_sum ||
              got.clock_summary.vc_min.Encode() != exp_sum.clock_summary.vc_min.Encode() ||
              got.clock_summary.vc_max.Encode() != exp_sum.clock_summary.vc_max.Encode()) {
            return SetError(Verdict::kMalformedInput, error, "summary_mismatch",
                            "RFTF leaf block vector-clock summary mismatch");
          }
        }
        if (lf.actor_boundaries.size() != exp_bounds.size()) {
          return SetError(Verdict::kMalformedInput, error, "actor_boundaries_mismatch",
                          "RFTF leaf actor_boundaries count mismatch");
        }
        for (std::size_t bi = 0U; bi < exp_bounds.size(); ++bi) {
          const ActorBoundary& a = lf.actor_boundaries[bi];
          const ActorBoundary& b = exp_bounds[bi];
          if (a.actor_id != b.actor_id || a.first_seq != b.first_seq || a.last_seq != b.last_seq ||
              a.first_pos != b.first_pos || a.last_pos != b.last_pos) {
            return SetError(Verdict::kMalformedInput, error, "actor_boundaries_mismatch",
                            "RFTF leaf actor_boundaries entry mismatch");
          }
        }
        decoded_dangling_flag.push_back((got.fault_flags & kFaultFlagDanglingDep) != 0U ? 1U : 0U);
      }
      expected_start += lf.event_count;
    }

    if (expected_start != total_events) {
      return SetError(Verdict::kMalformedInput, error, "total_events_mismatch",
                      "sum of leaf block event counts does not match header");
    }

    BuildUpperTree();
    if (verify_merkle && !DigestEqual(root_digest, trailer_root)) {
      return SetError(Verdict::kMalformedInput, error, "merkle_root_mismatch",
                      "RFTF trailer root_state_hash does not match recomputed Merkle root");
    }
    if (has_full_merkle && verify_merkle) {
      MerkleLimits mlim;
      mlim.max_leaves = limits.max_events;
      const Verdict mv =
          MerkleTree::BuildFromLeafDigests(all_leaf_digests, full_merkle, error, mlim);
      if (mv != Verdict::kClean) {
        return mv;
      }
    }
    if (!cross_edges.empty() || !leaves.empty()) {
      const Verdict cv = BuildCrossEdgeIndexFromUnfolded(error);
      if (cv != Verdict::kClean) {
        return cv;
      }
      if (verify_merkle) {
        for (std::size_t li = 0U; li < leaves.size(); ++li) {
          const bool actual_dangling = (leaves[li].summary.dangling_dep_count > 0ULL);
          if ((decoded_dangling_flag[li] != 0U) != actual_dangling) {
            return SetError(Verdict::kMalformedInput, error, "summary_mismatch",
                            "RFTF leaf kFaultFlagDanglingDep does not match unfolded deps");
          }
        }
      }
    }
    stats.repeat_nodes = 0ULL;
    for (const RuleEntry& r : rules) {
      if (r.is_repeat) {
        ++stats.repeat_nodes;
      }
    }
    stats.original_events = total_events;
    FinalizeStats();
    return Verdict::kClean;
  }
};

std::string_view ToString(FoldMode mode) noexcept {
  switch (mode) {
    case FoldMode::kBitIdentical:
      return "bit_identical";
    case FoldMode::kObservationalEquivalence:
      return "observational_equivalence";
  }
  return "bit_identical";
}

FoldedTrace::FoldedTrace() : impl_(std::make_unique<Impl>()) {}
FoldedTrace::~FoldedTrace() = default;
FoldedTrace::FoldedTrace(FoldedTrace&&) noexcept = default;
FoldedTrace& FoldedTrace::operator=(FoldedTrace&&) noexcept = default;

Verdict FoldedTrace::FoldEvents(std::span<const CpgEvent> events, const FoldOptions& options,
                                FoldedTrace& out, Diagnostic& error) {
  if (!ValidateFoldOptions(options, error)) {
    return Verdict::kMalformedInput;
  }
  if (events.size() > options.limits.max_events) {
    return SetError(Verdict::kResourceExhaustion, error, "max_events_exceeded",
                    "event count exceeds FoldLimits::max_events");
  }

  std::vector<CpgEvent> canonical;
  std::span<const CpgEvent> source = events;
  auto impl = std::make_unique<Impl>();
  impl->mode = options.mode;
  impl->trace_id = options.trace_id;
  impl->block_events = options.limits.block_events;
  impl->limits = options.limits;
  impl->chunk_store = ChunkStore(options.limits.chunk_store_limits);
  impl->has_full_merkle = options.limits.persist_full_merkle;
  impl->stats.original_events = static_cast<std::uint64_t>(events.size());

  if (options.mode == FoldMode::kObservationalEquivalence) {
    const CpgDagValidationResult dag = ValidateCpgDag(events, options.limits.cpg_limits);
    if (dag.verdict != Verdict::kClean) {
      error = dag.error;
      return dag.verdict;
    }
    canonical = CanonicalizeObservational(events, options);
    source = canonical;
    impl->feature_flags |= kFoldFlagLossyCanonicalized;
    if (options.drop_metadata_events) {
      impl->feature_flags |= kFoldFlagDropMetadata;
    }
    if (options.drop_state_snapshots) {
      impl->feature_flags |= kFoldFlagDropSnapshots;
    }
  }

  impl->total_events = static_cast<std::uint64_t>(source.size());
  std::vector<Digest256> all_leaf_digests;
  if (impl->has_full_merkle) {
    all_leaf_digests.reserve(source.size());
  }

  std::size_t off = 0U;
  while (off < source.size()) {
    const std::size_t take = std::min(impl->block_events, source.size() - off);
    LeafBlock lf;
    const Verdict fv =
        impl->FoldLeafBlock(source.subspan(off, take), off, options.fault_predicate,
                            impl->has_full_merkle ? &all_leaf_digests : nullptr, lf, error);
    if (fv != Verdict::kClean) {
      return fv;
    }
    impl->leaves.push_back(std::move(lf));
    off += take;
  }

  const Verdict fin_v =
      impl->FinalizeFromLeaves(impl->has_full_merkle ? &all_leaf_digests : nullptr, error);
  if (fin_v != Verdict::kClean) {
    return fin_v;
  }
  out.impl_ = std::move(impl);
  return Verdict::kClean;
}

Verdict FoldedTrace::FoldFromReader(CpgStreamReader& reader, const FoldOptions& options,
                                    FoldedTrace& out, Diagnostic& error) {
  if (!ValidateFoldOptions(options, error)) {
    return Verdict::kMalformedInput;
  }
  if (options.mode == FoldMode::kObservationalEquivalence) {
    // Observational equivalence requires global DAG validation and canonical reordering.
    std::vector<CpgEvent> all;
    CpgEvent ev;
    CpgReadStatus status = CpgReadStatus::kEvent;
    while (true) {
      const Verdict nv = reader.NextEvent(ev, status, error);
      if (nv != Verdict::kClean) {
        return nv;
      }
      if (status == CpgReadStatus::kEndOfFile) {
        break;
      }
      if (all.size() >= options.limits.max_events) {
        return SetError(Verdict::kResourceExhaustion, error, "max_events_exceeded",
                        "stream event count exceeds FoldLimits::max_events");
      }
      all.push_back(std::move(ev));
    }
    if (reader.EofStatus() != CpgEofStatus::kEofComplete) {
      return SetError(Verdict::kMalformedInput, error, std::string(ToString(reader.EofStatus())),
                      "RFTB stream is incomplete or missing EOF trailer");
    }
    FoldOptions opts = options;
    if (opts.trace_id == 0ULL) {
      opts.trace_id = reader.Header().trace_id;
    }
    return FoldEvents(all, opts, out, error);
  }

  auto impl = std::make_unique<Impl>();
  impl->mode = FoldMode::kBitIdentical;
  impl->trace_id = (options.trace_id != 0ULL) ? options.trace_id : reader.Header().trace_id;
  impl->block_events = options.limits.block_events;
  impl->limits = options.limits;
  impl->chunk_store = ChunkStore(options.limits.chunk_store_limits);
  impl->has_full_merkle = options.limits.persist_full_merkle;

  std::vector<CpgEvent> block_buf;
  block_buf.reserve(impl->block_events);
  std::vector<Digest256> all_leaf_digests;

  CpgEvent ev;
  CpgReadStatus status = CpgReadStatus::kEvent;
  std::uint64_t total = 0ULL;
  while (true) {
    const Verdict nv = reader.NextEvent(ev, status, error);
    if (nv != Verdict::kClean) {
      return nv;
    }
    if (status == CpgReadStatus::kEndOfFile) {
      break;
    }
    if (total >= options.limits.max_events) {
      return SetError(Verdict::kResourceExhaustion, error, "max_events_exceeded",
                      "stream event count exceeds FoldLimits::max_events");
    }
    block_buf.push_back(std::move(ev));
    ++total;
    if (block_buf.size() == impl->block_events) {
      LeafBlock lf;
      const Verdict fv =
          impl->FoldLeafBlock(block_buf, total - block_buf.size(), options.fault_predicate,
                              impl->has_full_merkle ? &all_leaf_digests : nullptr, lf, error);
      if (fv != Verdict::kClean) {
        return fv;
      }
      impl->leaves.push_back(std::move(lf));
      block_buf.clear();
    }
  }
  if (reader.EofStatus() != CpgEofStatus::kEofComplete) {
    return SetError(Verdict::kMalformedInput, error, std::string(ToString(reader.EofStatus())),
                    "RFTB stream is incomplete or missing EOF trailer");
  }
  if (!block_buf.empty()) {
    LeafBlock lf;
    const Verdict fv =
        impl->FoldLeafBlock(block_buf, total - block_buf.size(), options.fault_predicate,
                            impl->has_full_merkle ? &all_leaf_digests : nullptr, lf, error);
    if (fv != Verdict::kClean) {
      return fv;
    }
    impl->leaves.push_back(std::move(lf));
  }
  impl->total_events = total;
  impl->stats.original_events = total;
  const Verdict fin_v =
      impl->FinalizeFromLeaves(impl->has_full_merkle ? &all_leaf_digests : nullptr, error);
  if (fin_v != Verdict::kClean) {
    return fin_v;
  }
  out.impl_ = std::move(impl);
  return Verdict::kClean;
}

Verdict FoldedTrace::Unfold(std::vector<CpgEvent>& out, Diagnostic& error) const {
  out.clear();
  out.reserve(static_cast<std::size_t>(impl_->total_events));
  return UnfoldToCallback(
      [&](const CpgEvent& ev, Diagnostic& /*cb_err*/) {
        out.push_back(ev);
        return Verdict::kClean;
      },
      error);
}

Verdict FoldedTrace::UnfoldToCallback(
    const std::function<Verdict(const CpgEvent&, Diagnostic&)>& cb, Diagnostic& error) const {
  if (!cb) {
    return SetError(Verdict::kMalformedInput, error, "null_callback", "callback must not be null");
  }
  for (std::size_t li = 0U; li < impl_->leaves.size(); ++li) {
    const Verdict v = impl_->ExpandLeafRange(li, 0U, impl_->leaves[li].event_count, cb, error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  return Verdict::kClean;
}

Verdict FoldedTrace::EventAt(std::uint64_t index, CpgEvent& out, Diagnostic& error) const {
  return impl_->EventAt(index, out, error);
}

Verdict FoldedTrace::RangeUnfold(std::uint64_t start, std::uint64_t count,
                                 std::vector<CpgEvent>& out, Diagnostic& error) const {
  out.clear();
  if (start > impl_->total_events || count > impl_->total_events - start) {
    return SetError(Verdict::kMalformedInput, error, "range_out_of_bounds",
                    "RangeUnfold [start, start + count) exceeds trace length");
  }
  if (count == 0ULL) {
    return Verdict::kClean;
  }
  out.reserve(static_cast<std::size_t>(count));
  std::uint64_t cur = start;
  std::uint64_t rem = count;
  while (rem > 0ULL) {
    const std::size_t leaf_idx = static_cast<std::size_t>(cur / impl_->block_events);
    const std::uint32_t local_start = static_cast<std::uint32_t>(cur % impl_->block_events);
    const std::uint32_t avail = impl_->leaves[leaf_idx].event_count - local_start;
    const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::uint64_t>(rem, avail));
    const Verdict v = impl_->ExpandLeafRange(
        leaf_idx, local_start, take,
        [&](const CpgEvent& ev, Diagnostic& /*cb_err*/) {
          out.push_back(ev);
          return Verdict::kClean;
        },
        error);
    if (v != Verdict::kClean) {
      return v;
    }
    cur += take;
    rem -= take;
  }
  return Verdict::kClean;
}

Verdict FoldedTrace::HasExternalCausalEdge(std::uint64_t start, std::uint64_t count,
                                           bool& out_has_external, Diagnostic& error) const {
  out_has_external = false;
  if (start > impl_->total_events || count > impl_->total_events - start) {
    return SetError(Verdict::kMalformedInput, error, "range_out_of_bounds",
                    "HasExternalCausalEdge range exceeds trace length");
  }
  if (count == 0ULL || impl_->leaves.empty()) {
    return Verdict::kClean;
  }
  if (!impl_->stats.cross_index_complete) {
    return SetError(Verdict::kResourceExhaustion, error, "cross_index_incomplete",
                    "cross-edge index is incomplete");
  }
  const std::uint64_t end = start + count;
  const std::size_t l_begin = static_cast<std::size_t>(start / impl_->block_events);
  const std::size_t l_end =
      static_cast<std::size_t>((end + impl_->block_events - 1U) / impl_->block_events);

  for (std::size_t lf = l_begin; lf < l_end; ++lf) {
    const FoldBlockSummary& s = impl_->leaves[lf].summary;
    const std::uint64_t l_start = impl_->leaves[lf].start_pos;
    const std::uint64_t l_end_pos = l_start + impl_->leaves[lf].event_count;
    const bool full_leaf = (l_start >= start && l_end_pos <= end);
    if (full_leaf && s.dangling_dep_count == 0ULL && s.inbound_cross_count == 0ULL &&
        s.outbound_cross_count == 0ULL) {
      continue;
    }
    if (full_leaf) {
      if (s.dangling_dep_count > 0ULL) {
        out_has_external = true;
        return Verdict::kClean;
      }
      if (s.min_external_src_pos != kFoldMissingPos && s.min_external_src_pos < start) {
        out_has_external = true;
        return Verdict::kClean;
      }
      if (s.max_external_src_pos != kFoldMissingPos && s.max_external_src_pos >= end) {
        out_has_external = true;
        return Verdict::kClean;
      }
      if (s.min_external_dst_pos != kFoldMissingPos && s.min_external_dst_pos < start) {
        out_has_external = true;
        return Verdict::kClean;
      }
      if (s.max_external_dst_pos != kFoldMissingPos && s.max_external_dst_pos >= end) {
        out_has_external = true;
        return Verdict::kClean;
      }
    }
    for (std::size_t ei = impl_->cross_in_offsets[lf]; ei < impl_->cross_in_offsets[lf + 1U];
         ++ei) {
      const CrossEdge& e = impl_->cross_edges[ei];
      const bool dst_in = (e.dst_pos >= start && e.dst_pos < end);
      const bool src_in = (e.src_pos != kFoldMissingPos && e.src_pos >= start && e.src_pos < end);
      if (dst_in && !src_in) {
        out_has_external = true;
        return Verdict::kClean;
      }
    }
    for (std::size_t oi = impl_->cross_out_offsets[lf]; oi < impl_->cross_out_offsets[lf + 1U];
         ++oi) {
      const CrossEdge& e = impl_->cross_edges[impl_->cross_out_idx[oi]];
      const bool src_in = (e.src_pos >= start && e.src_pos < end);
      const bool dst_in = (e.dst_pos >= start && e.dst_pos < end);
      if (src_in && !dst_in) {
        out_has_external = true;
        return Verdict::kClean;
      }
    }
    if (!full_leaf) {
      // Sub-leaf query: scan this boundary leaf for intra-leaf causal_deps crossing [start, end).
      // Skip any (dst_pos, dep_id) already resolved in the global CSR (handles duplicate event_ids
      // across leaves without emitting spurious intra-leaf edges or false positives).
      std::vector<std::pair<std::uint64_t, EventId>> csr_covered;
      csr_covered.reserve(impl_->cross_in_offsets[lf + 1U] - impl_->cross_in_offsets[lf]);
      for (std::size_t ei = impl_->cross_in_offsets[lf]; ei < impl_->cross_in_offsets[lf + 1U];
           ++ei) {
        csr_covered.emplace_back(impl_->cross_edges[ei].dst_pos,
                                 impl_->cross_edges[ei].src_event_id);
      }
      std::sort(csr_covered.begin(), csr_covered.end());

      std::unordered_map<EventId, std::uint64_t> local_ids;
      std::vector<std::pair<std::uint64_t, std::vector<EventId>>> leaf_deps;
      local_ids.reserve(impl_->leaves[lf].event_count);
      leaf_deps.reserve(impl_->leaves[lf].event_count);
      std::uint64_t local_pos = 0ULL;
      const Verdict lv = impl_->ExpandLeafRange(
          lf, 0U, impl_->leaves[lf].event_count,
          [&](const CpgEvent& e, Diagnostic& /*cb_err*/) {
            const std::uint64_t gpos = l_start + local_pos;
            ++local_pos;
            local_ids.emplace(e.event_id, gpos);
            if (!e.causal_deps.empty()) {
              leaf_deps.emplace_back(gpos, e.causal_deps);
            }
            return Verdict::kClean;
          },
          error);
      if (lv != Verdict::kClean) {
        return lv;
      }
      for (const auto& [dst_pos, deps] : leaf_deps) {
        const bool dst_in = (dst_pos >= start && dst_pos < end);
        for (const EventId dep_id : deps) {
          if (std::binary_search(csr_covered.begin(), csr_covered.end(),
                                 std::make_pair(dst_pos, dep_id))) {
            continue;
          }
          const auto it = local_ids.find(dep_id);
          if (it == local_ids.end()) {
            continue;  // Cross-leaf or dangling deps were checked via CSR above.
          }
          const std::uint64_t src_pos = it->second;
          const bool src_in = (src_pos >= start && src_pos < end);
          if (dst_in != src_in) {
            out_has_external = true;
            return Verdict::kClean;
          }
        }
      }
    }
  }
  return Verdict::kClean;
}

Verdict FoldedTrace::QueryCrossingEdges(std::uint64_t start, std::uint64_t count,
                                        bool include_program_order, std::vector<CrossEdge>& out,
                                        Diagnostic& error) const {
  out.clear();
  if (start > impl_->total_events || count > impl_->total_events - start) {
    return SetError(Verdict::kMalformedInput, error, "range_out_of_bounds",
                    "QueryCrossingEdges range exceeds trace length");
  }
  if (count == 0ULL || impl_->leaves.empty()) {
    return Verdict::kClean;
  }
  if (!impl_->stats.cross_index_complete) {
    return SetError(Verdict::kResourceExhaustion, error, "cross_index_incomplete",
                    "cross-edge index is incomplete");
  }
  const std::uint64_t end = start + count;
  const std::size_t l_begin = static_cast<std::size_t>(start / impl_->block_events);
  const std::size_t l_end =
      static_cast<std::size_t>((end + impl_->block_events - 1U) / impl_->block_events);

  for (std::size_t lf = l_begin; lf < l_end; ++lf) {
    const std::uint64_t l_start = impl_->leaves[lf].start_pos;
    const std::uint64_t l_end_pos = l_start + impl_->leaves[lf].event_count;
    const bool full_leaf = (l_start >= start && l_end_pos <= end);

    for (std::size_t ei = impl_->cross_in_offsets[lf]; ei < impl_->cross_in_offsets[lf + 1U];
         ++ei) {
      const CrossEdge& e = impl_->cross_edges[ei];
      if (e.dst_pos >= start && e.dst_pos < end && (e.src_pos < start || e.src_pos >= end)) {
        out.push_back(e);
      }
    }
    for (std::size_t oi = impl_->cross_out_offsets[lf]; oi < impl_->cross_out_offsets[lf + 1U];
         ++oi) {
      const CrossEdge& e = impl_->cross_edges[impl_->cross_out_idx[oi]];
      if (e.src_pos >= start && e.src_pos < end && (e.dst_pos < start || e.dst_pos >= end)) {
        out.push_back(e);
      }
    }
    if (!full_leaf) {
      // Sub-leaf query: collect intra-leaf causal_deps crossing [start, end), skipping any
      // (dst_pos, dep_id) already resolved in the global CSR (handles duplicate event_ids).
      std::vector<std::pair<std::uint64_t, EventId>> csr_covered;
      csr_covered.reserve(impl_->cross_in_offsets[lf + 1U] - impl_->cross_in_offsets[lf]);
      for (std::size_t ei = impl_->cross_in_offsets[lf]; ei < impl_->cross_in_offsets[lf + 1U];
           ++ei) {
        csr_covered.emplace_back(impl_->cross_edges[ei].dst_pos,
                                 impl_->cross_edges[ei].src_event_id);
      }
      std::sort(csr_covered.begin(), csr_covered.end());

      struct LocalEvInfo {
        EventId id = 0ULL;
        std::uint64_t pos = 0ULL;
      };
      std::unordered_map<EventId, LocalEvInfo> local_ids;
      struct PendingDeps {
        EventId dst_id = 0ULL;
        std::uint64_t dst_pos = 0ULL;
        std::vector<EventId> deps;
      };
      std::vector<PendingDeps> pending;
      local_ids.reserve(impl_->leaves[lf].event_count);
      std::uint64_t local_pos = 0ULL;
      const Verdict lv = impl_->ExpandLeafRange(
          lf, 0U, impl_->leaves[lf].event_count,
          [&](const CpgEvent& e, Diagnostic& /*cb_err*/) {
            const std::uint64_t gpos = l_start + local_pos;
            ++local_pos;
            local_ids.emplace(e.event_id, LocalEvInfo{e.event_id, gpos});
            if (!e.causal_deps.empty()) {
              pending.push_back(PendingDeps{e.event_id, gpos, e.causal_deps});
            }
            return Verdict::kClean;
          },
          error);
      if (lv != Verdict::kClean) {
        return lv;
      }
      for (const PendingDeps& pd : pending) {
        const bool dst_in = (pd.dst_pos >= start && pd.dst_pos < end);
        for (const EventId dep_id : pd.deps) {
          if (std::binary_search(csr_covered.begin(), csr_covered.end(),
                                 std::make_pair(pd.dst_pos, dep_id))) {
            continue;
          }
          const auto it = local_ids.find(dep_id);
          if (it == local_ids.end()) {
            continue;
          }
          const std::uint64_t src_pos = it->second.pos;
          const bool src_in = (src_pos >= start && src_pos < end);
          if (dst_in != src_in) {
            out.push_back(CrossEdge{it->second.id, src_pos, pd.dst_id, pd.dst_pos});
          }
        }
      }
    }
  }

  if (include_program_order) {
    // Synthesize exact cross-boundary intra-actor edges using actor_boundaries for full leaves
    // and direct scans on partially overlapping boundary leaves.
    std::map<ActorId, std::pair<EventId, std::uint64_t>> prev_outside;
    std::map<ActorId, std::pair<EventId, std::uint64_t>> first_inside;
    std::map<ActorId, std::pair<EventId, std::uint64_t>> last_inside;
    std::map<ActorId, std::pair<EventId, std::uint64_t>> next_outside;

    auto record_pos = [&](ActorId aid, EventId id, std::uint64_t gpos) {
      if (gpos < start) {
        prev_outside[aid] = std::make_pair(id, gpos);
      } else if (gpos < end) {
        if (first_inside.find(aid) == first_inside.end()) {
          first_inside[aid] = std::make_pair(id, gpos);
        }
        last_inside[aid] = std::make_pair(id, gpos);
      } else if (next_outside.find(aid) == next_outside.end()) {
        next_outside[aid] = std::make_pair(id, gpos);
      }
    };

    for (std::size_t lf = 0U; lf < impl_->leaves.size(); ++lf) {
      const std::uint64_t l_start = impl_->leaves[lf].start_pos;
      const std::uint64_t l_end_pos = l_start + impl_->leaves[lf].event_count;
      const bool overlaps = (l_start < end && l_end_pos > start);
      const bool full_leaf = (l_start >= start && l_end_pos <= end);

      if (overlaps && !full_leaf) {
        std::uint64_t local_pos = 0ULL;
        const Verdict lv = impl_->ExpandLeafRange(
            lf, 0U, impl_->leaves[lf].event_count,
            [&](const CpgEvent& e, Diagnostic& /*cb_err*/) {
              record_pos(e.actor_id, e.event_id, l_start + local_pos);
              ++local_pos;
              return Verdict::kClean;
            },
            error);
        if (lv != Verdict::kClean) {
          return lv;
        }
      } else if (l_end_pos <= start) {
        for (const ActorBoundary& ab : impl_->leaves[lf].actor_boundaries) {
          const EventId id =
              LookupStrideRun(impl_->leaves[lf].id_runs,
                              static_cast<std::uint32_t>(ab.last_pos % impl_->block_events));
          prev_outside[ab.actor_id] = std::make_pair(id, ab.last_pos);
        }
      } else if (full_leaf) {
        for (const ActorBoundary& ab : impl_->leaves[lf].actor_boundaries) {
          if (first_inside.find(ab.actor_id) == first_inside.end()) {
            const EventId fid =
                LookupStrideRun(impl_->leaves[lf].id_runs,
                                static_cast<std::uint32_t>(ab.first_pos % impl_->block_events));
            first_inside[ab.actor_id] = std::make_pair(fid, ab.first_pos);
          }
          const EventId lid =
              LookupStrideRun(impl_->leaves[lf].id_runs,
                              static_cast<std::uint32_t>(ab.last_pos % impl_->block_events));
          last_inside[ab.actor_id] = std::make_pair(lid, ab.last_pos);
        }
      } else {
        for (const ActorBoundary& ab : impl_->leaves[lf].actor_boundaries) {
          if (next_outside.find(ab.actor_id) == next_outside.end()) {
            const EventId fid =
                LookupStrideRun(impl_->leaves[lf].id_runs,
                                static_cast<std::uint32_t>(ab.first_pos % impl_->block_events));
            next_outside[ab.actor_id] = std::make_pair(fid, ab.first_pos);
          }
        }
      }
    }

    for (const auto& [aid, inside] : first_inside) {
      const auto pit = prev_outside.find(aid);
      if (pit != prev_outside.end()) {
        out.push_back(
            CrossEdge{pit->second.first, pit->second.second, inside.first, inside.second});
      }
    }
    for (const auto& [aid, inside] : last_inside) {
      const auto nit = next_outside.find(aid);
      if (nit != next_outside.end()) {
        out.push_back(
            CrossEdge{inside.first, inside.second, nit->second.first, nit->second.second});
      }
    }
  }

  std::sort(out.begin(), out.end(), [](const CrossEdge& a, const CrossEdge& b) {
    if (a.src_pos != b.src_pos) {
      return a.src_pos < b.src_pos;
    }
    if (a.dst_pos != b.dst_pos) {
      return a.dst_pos < b.dst_pos;
    }
    if (a.src_event_id != b.src_event_id) {
      return a.src_event_id < b.src_event_id;
    }
    return a.dst_event_id < b.dst_event_id;
  });
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return Verdict::kClean;
}

std::uint64_t FoldedTrace::EventCount() const noexcept {
  return impl_->total_events;
}

std::size_t FoldedTrace::BlockEvents() const noexcept {
  return impl_->block_events;
}

std::size_t FoldedTrace::LeafCount() const noexcept {
  return impl_->leaves.size();
}

std::size_t FoldedTrace::NodeCount() const noexcept {
  return impl_->nodes.size();
}

const FoldBlockSummary& FoldedTrace::RootSummary() const {
  if (impl_->nodes.empty()) {
    return impl_->empty_summary;
  }
  return impl_->nodes[impl_->root_node_index].summary;
}

const FoldBlockSummary& FoldedTrace::LeafSummary(std::size_t leaf_index) const {
  return impl_->leaves.at(leaf_index).summary;
}

const FoldBlockSummary& FoldedTrace::NodeSummary(std::size_t node_index) const {
  return impl_->nodes.at(node_index).summary;
}

const Digest256& FoldedTrace::MerkleRoot() const noexcept {
  return impl_->root_digest;
}

const FoldStats& FoldedTrace::Stats() const noexcept {
  return impl_->stats;
}

FoldMode FoldedTrace::Mode() const noexcept {
  return impl_->mode;
}

std::uint64_t FoldedTrace::TraceId() const noexcept {
  return impl_->trace_id;
}

std::uint32_t FoldedTrace::FeatureFlags() const noexcept {
  return impl_->feature_flags;
}

bool FoldedTrace::IsEmpty() const noexcept {
  return impl_->total_events == 0ULL;
}

Verdict FoldedTrace::BuildEventMerkleProof(std::uint64_t index, MerkleInclusionProof& out,
                                           Diagnostic& error) const {
  if (index >= impl_->total_events) {
    return SetError(Verdict::kMalformedInput, error, "event_index_oob",
                    "event index out of bounds for Merkle proof");
  }
  if (impl_->has_full_merkle && impl_->full_merkle.LeafCount() == impl_->total_events) {
    return impl_->full_merkle.BuildInclusionProof(index, out, error);
  }
  // Recompute only the single owning leaf block + upper tree siblings.
  const std::size_t leaf_idx = static_cast<std::size_t>(index / impl_->block_events);
  const std::uint32_t local_pos = static_cast<std::uint32_t>(index % impl_->block_events);
  const LeafBlock& lf = impl_->leaves[leaf_idx];
  std::vector<Digest256> block_digests;
  block_digests.reserve(lf.event_count);
  std::vector<std::uint8_t> buf;
  const Verdict ev_v = impl_->ExpandLeafRange(
      leaf_idx, 0U, lf.event_count,
      [&](const CpgEvent& e, Diagnostic& /*cb_err*/) {
        EncodeCanonicalEventLeaf(e, buf);
        block_digests.push_back(HashLeaf(buf));
        return Verdict::kClean;
      },
      error);
  if (ev_v != Verdict::kClean) {
    return ev_v;
  }
  MerkleTree leaf_tree;
  const Verdict lv = MerkleTree::BuildFromLeafDigests(block_digests, leaf_tree, error);
  if (lv != Verdict::kClean) {
    return lv;
  }
  MerkleInclusionProof local_proof;
  const Verdict pv = leaf_tree.BuildInclusionProof(local_pos, local_proof, error);
  if (pv != Verdict::kClean) {
    return pv;
  }
  // Build upper tree over leaf roots (size == leaves.size()).
  std::vector<Digest256> leaf_roots;
  leaf_roots.reserve(impl_->leaves.size());
  for (const LeafBlock& l : impl_->leaves) {
    leaf_roots.push_back(l.summary.state_hash);
  }
  MerkleTree upper_tree;
  const Verdict uv = MerkleTree::BuildFromLeafDigests(leaf_roots, upper_tree, error);
  if (uv != Verdict::kClean) {
    return uv;
  }
  MerkleInclusionProof upper_proof;
  const Verdict upv = upper_tree.BuildInclusionProof(leaf_idx, upper_proof, error);
  if (upv != Verdict::kClean) {
    return upv;
  }

  out = MerkleInclusionProof{};
  out.leaf_index = index;
  out.leaf_count = impl_->total_events;
  out.siblings = std::move(local_proof.siblings);
  // Power-of-2 block_events ensures local and upper RFC 6962 proof levels concatenate directly.
  out.siblings.insert(out.siblings.end(), upper_proof.siblings.begin(), upper_proof.siblings.end());
  return Verdict::kClean;
}

Verdict FoldedTrace::Diff(const FoldedTrace& baseline, const FoldedTrace& candidate,
                          const MerkleDiffOptions& options, MerkleDiffResult& out,
                          Diagnostic& error) {
  out = MerkleDiffResult{};
  if (baseline.EventCount() == 0ULL && candidate.EventCount() == 0ULL) {
    out.identical = true;
    out.node_comparisons = 1ULL;
    return Verdict::kClean;
  }
  if (DigestEqual(baseline.MerkleRoot(), candidate.MerkleRoot()) &&
      baseline.EventCount() == candidate.EventCount()) {
    out.identical = true;
    out.node_comparisons = 1ULL;
    out.subtrees_pruned = 1ULL;
    return Verdict::kClean;
  }

  if (options.max_diff_ranges == 0U) {
    out.identical = false;
    out.truncated = true;
    return Verdict::kClean;
  }

  bool stop_truncated = false;
  auto push_range = [&](std::uint64_t start, std::uint64_t count) {
    if (count == 0ULL) {
      return;
    }
    if (!out.ranges.empty() && out.ranges.back().start + out.ranges.back().count == start) {
      out.ranges.back().count += count;
      return;
    }
    if (out.ranges.size() >= options.max_diff_ranges) {
      out.truncated = true;
      stop_truncated = true;
      return;
    }
    out.ranges.push_back(LeafDiffRange{start, count});
  };

  if (baseline.BlockEvents() == candidate.BlockEvents() && !baseline.impl_->leaves.empty() &&
      !candidate.impl_->leaves.empty()) {
    std::vector<Digest256> roots_a;
    std::vector<Digest256> roots_b;
    roots_a.reserve(baseline.LeafCount());
    roots_b.reserve(candidate.LeafCount());
    for (const LeafBlock& lf : baseline.impl_->leaves) {
      roots_a.push_back(lf.summary.state_hash);
    }
    for (const LeafBlock& lf : candidate.impl_->leaves) {
      roots_b.push_back(lf.summary.state_hash);
    }
    MerkleTree upper_a;
    MerkleTree upper_b;
    Verdict v = MerkleTree::BuildFromLeafDigests(roots_a, upper_a, error);
    if (v != Verdict::kClean) {
      return v;
    }
    v = MerkleTree::BuildFromLeafDigests(roots_b, upper_b, error);
    if (v != Verdict::kClean) {
      return v;
    }
    const MerkleDiffResult upper_diff = MerkleTree::Diff(upper_a, upper_b, options);
    out.node_comparisons += upper_diff.node_comparisons;
    out.subtrees_pruned += upper_diff.subtrees_pruned;
    if (upper_diff.truncated) {
      out.truncated = true;
    }

    const std::size_t be = baseline.BlockEvents();
    const std::size_t min_leaves = std::min(baseline.LeafCount(), candidate.LeafCount());
    for (const LeafDiffRange& br : upper_diff.ranges) {
      if (stop_truncated) {
        break;
      }
      for (std::uint64_t li = br.start; li < br.start + br.count; ++li) {
        if (stop_truncated) {
          break;
        }
        if (li >= min_leaves) {
          if (li < baseline.LeafCount()) {
            push_range(li * be, baseline.impl_->leaves[static_cast<std::size_t>(li)].event_count);
          } else {
            push_range(li * be, candidate.impl_->leaves[static_cast<std::size_t>(li)].event_count);
          }
          continue;
        }
        const LeafBlock& la = baseline.impl_->leaves[static_cast<std::size_t>(li)];
        const LeafBlock& lb = candidate.impl_->leaves[static_cast<std::size_t>(li)];
        std::vector<Digest256> da;
        std::vector<Digest256> db;
        std::vector<std::uint8_t> buf;
        v = baseline.impl_->ExpandLeafRange(
            static_cast<std::size_t>(li), 0U, la.event_count,
            [&](const CpgEvent& e, Diagnostic& /*cb_err*/) {
              EncodeCanonicalEventLeaf(e, buf);
              da.push_back(HashLeaf(buf));
              return Verdict::kClean;
            },
            error);
        if (v != Verdict::kClean) {
          return v;
        }
        v = candidate.impl_->ExpandLeafRange(
            static_cast<std::size_t>(li), 0U, lb.event_count,
            [&](const CpgEvent& e, Diagnostic& /*cb_err*/) {
              EncodeCanonicalEventLeaf(e, buf);
              db.push_back(HashLeaf(buf));
              return Verdict::kClean;
            },
            error);
        if (v != Verdict::kClean) {
          return v;
        }
        MerkleTree ta;
        MerkleTree tb;
        v = MerkleTree::BuildFromLeafDigests(da, ta, error);
        if (v != Verdict::kClean) {
          return v;
        }
        v = MerkleTree::BuildFromLeafDigests(db, tb, error);
        if (v != Verdict::kClean) {
          return v;
        }
        const MerkleDiffResult ld = MerkleTree::Diff(ta, tb, options);
        out.node_comparisons += ld.node_comparisons;
        out.subtrees_pruned += ld.subtrees_pruned;
        if (ld.truncated) {
          out.truncated = true;
          stop_truncated = true;
        }
        for (const LeafDiffRange& lr : ld.ranges) {
          push_range(la.start_pos + lr.start, lr.count);
          if (stop_truncated) {
            break;
          }
        }
      }
    }
    out.identical =
        (baseline.EventCount() == candidate.EventCount() && out.ranges.empty() && !out.truncated);
    return Verdict::kClean;
  }

  // Fallback: different block sizes -> full event MerkleTree diff.
  std::vector<CpgEvent> ea;
  std::vector<CpgEvent> eb;
  Verdict v = baseline.Unfold(ea, error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = candidate.Unfold(eb, error);
  if (v != Verdict::kClean) {
    return v;
  }
  MerkleTree ta;
  MerkleTree tb;
  v = MerkleTree::BuildFromEvents(ea, ta, error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = MerkleTree::BuildFromEvents(eb, tb, error);
  if (v != Verdict::kClean) {
    return v;
  }
  out = MerkleTree::Diff(ta, tb, options);
  return Verdict::kClean;
}

Verdict FoldedTrace::EncodeBytes(std::vector<std::uint8_t>& out, Diagnostic& error) const {
  (void)error;
  out.clear();

  // 64-byte header.
  std::uint8_t hdr[kRftfHeaderBytes]{};
  std::memcpy(hdr + 0U, kRftfMagic.data(), kRftfMagic.size());
  WriteLe16(hdr + 4U, kRftfFormatMajor);
  WriteLe16(hdr + 6U, kRftfFormatMinor);
  WriteLe16(hdr + 8U, kRftfSchemaMajor);
  WriteLe16(hdr + 10U, kRftfSchemaMinor);
  WriteLe16(hdr + 12U, static_cast<std::uint16_t>(kRftfHeaderBytes));
  hdr[14] = static_cast<std::uint8_t>(impl_->mode);
  hdr[15] = static_cast<std::uint8_t>(kRftfHashSha256);
  WriteLe16(hdr + 16U, kRftbChecksumCrc32c);
  WriteLe16(hdr + 18U, 0U);
  WriteLe32(hdr + 20U, impl_->feature_flags);
  WriteLe64(hdr + 24U, impl_->total_events);
  WriteLe32(hdr + 32U, static_cast<std::uint32_t>(impl_->block_events));
  WriteLe64(hdr + 36U, impl_->trace_id);
  // [44..60) zero reserved.
  const std::uint32_t hcrc = CpgComputeCrc32c({hdr, 60U});
  WriteLe32(hdr + 60U, hcrc);
  out.insert(out.end(), hdr, hdr + kRftfHeaderBytes);

  std::uint64_t total_chunks = 0ULL;

  // Chunk 0x0101: ChunkStore (deterministic sorted digests).
  {
    const auto digests = impl_->chunk_store.SortedDigests();
    std::vector<std::uint8_t> payload;
    Diagnostic get_err;
    for (const Digest256& d : digests) {
      std::span<const std::uint8_t> view;
      const Verdict gv = impl_->chunk_store.GetView(d, view, get_err, /*verify_integrity=*/true);
      if (gv != Verdict::kClean) {
        error = get_err;
        return gv;
      }
      payload.insert(payload.end(), d.begin(), d.end());
      AppendBytesPrefixed(payload, view);
    }
    WriteChunkFrame(static_cast<std::uint16_t>(RftfChunkType::kChunkStore), 0U,
                    static_cast<std::uint32_t>(digests.size()), payload, out);
    ++total_chunks;
  }

  // Chunk 0x0102: op_dict + templates.
  {
    std::vector<std::uint8_t> payload;
    AppendLe32(payload, static_cast<std::uint32_t>(impl_->op_dict.size()));
    for (const std::string& op : impl_->op_dict) {
      AppendStringPrefixed(payload, op);
    }
    AppendLe32(payload, static_cast<std::uint32_t>(impl_->templates.size()));
    auto write_ref = [&](const PayloadRef& r) {
      payload.push_back(static_cast<std::uint8_t>(r.mode));
      if (r.mode == PayloadMode::kChunkDigest) {
        payload.insert(payload.end(), r.digest.begin(), r.digest.end());
      } else if (r.mode == PayloadMode::kInline) {
        AppendBytesPrefixed(payload, r.inline_bytes);
      }
    };
    for (const EventTemplate& t : impl_->templates) {
      AppendLe64(payload, t.actor_id);
      payload.push_back(t.raw_kind);
      payload.push_back(t.event_flags);
      payload.push_back(t.raw_clock_tag);
      AppendLe32(payload, t.op_id);
      payload.push_back(static_cast<std::uint8_t>(t.dep_mode));
      if (t.dep_mode == DepMode::kTemplateDeltas) {
        AppendLe32(payload, static_cast<std::uint32_t>(t.dep_deltas.size()));
        for (const std::uint64_t d : t.dep_deltas) {
          AppendZigZag(payload, d);
        }
      }
      payload.push_back(static_cast<std::uint8_t>(t.clock_mode));
      write_ref(t.input);
      write_ref(t.output);
      write_ref(t.snapshot);
    }
    WriteChunkFrame(static_cast<std::uint16_t>(RftfChunkType::kTemplates), 0U,
                    static_cast<std::uint32_t>(impl_->templates.size()), payload, out);
    ++total_chunks;
  }

  // Chunk 0x0103: Grammar rules (pair & repeat nodes).
  {
    std::vector<std::uint8_t> payload;
    for (const RuleEntry& r : impl_->rules) {
      payload.push_back(r.is_repeat ? 1U : 0U);
      AppendLe32(payload, r.a);
      AppendLe32(payload, r.b_or_count);
    }
    WriteChunkFrame(static_cast<std::uint16_t>(RftfChunkType::kRules), 0U,
                    static_cast<std::uint32_t>(impl_->rules.size()), payload, out);
    ++total_chunks;
  }

  // Chunks 0x0104: One chunk per leaf block.
  for (const LeafBlock& lf : impl_->leaves) {
    std::vector<std::uint8_t> payload;
    AppendLe32(payload, lf.event_count);
    payload.insert(payload.end(), lf.summary.state_hash.begin(), lf.summary.state_hash.end());
    AppendLe64(payload, lf.summary.min_seq);
    AppendLe64(payload, lf.summary.max_seq);
    AppendLe64(payload, lf.summary.min_event_id);
    AppendLe64(payload, lf.summary.max_event_id);
    payload.push_back(lf.summary.has_gap ? 1U : 0U);
    AppendLe64(payload, lf.summary.gap_event_count);
    AppendLe64(payload, lf.summary.dropped_event_count);
    payload.push_back(lf.summary.dropped_count_overflow ? 1U : 0U);
    payload.push_back(lf.summary.has_fault ? 1U : 0U);
    AppendLe32(payload, lf.summary.fault_flags);
    payload.push_back(lf.summary.clock_summary.clock_tags_present_mask);
    payload.push_back(lf.summary.clock_summary.has_comparable_bounds ? 1U : 0U);
    if (lf.summary.clock_summary.has_comparable_bounds) {
      const auto minb = lf.summary.clock_summary.vc_min.Encode();
      const auto maxb = lf.summary.clock_summary.vc_max.Encode();
      AppendBytesPrefixed(payload, minb);
      AppendBytesPrefixed(payload, maxb);
      AppendLe64(payload, lf.summary.clock_summary.min_vc_sum);
      AppendLe64(payload, lf.summary.clock_summary.max_vc_sum);
    }
    AppendLe64(payload, static_cast<std::uint64_t>(lf.summary.clock_summary.max_itc_depth));
    AppendLe64(payload, static_cast<std::uint64_t>(lf.summary.clock_summary.max_itc_nodes));
    AppendLe64(payload, lf.summary.actor_bloom[0]);
    AppendLe64(payload, lf.summary.actor_bloom[1]);
    AppendLe64(payload, static_cast<std::uint64_t>(lf.summary.distinct_actor_count));
    AppendLe32(payload, static_cast<std::uint32_t>(lf.summary.actors_inline_exact.size()));
    for (const ActorId aid : lf.summary.actors_inline_exact) {
      AppendLe64(payload, aid);
    }

    AppendLe32(payload, static_cast<std::uint32_t>(lf.root_syms.size()));
    for (const std::uint32_t s : lf.root_syms) {
      AppendLe32(payload, s);
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.literals.size()));
    for (const CpgEvent& lit : lf.literals) {
      EncodeRawEvent(lit, payload);
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.id_runs.size()));
    for (const StrideRun& r : lf.id_runs) {
      AppendUleb128(payload, r.count);
      AppendZigZag(payload, r.base);
      AppendZigZag(payload, r.stride);
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.seq_runs.size()));
    for (const StrideRun& r : lf.seq_runs) {
      AppendUleb128(payload, r.count);
      AppendZigZag(payload, r.base);
      AppendZigZag(payload, r.stride);
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.vc_checkpoints.size()));
    for (const VectorClock& vc : lf.vc_checkpoints) {
      const auto enc = vc.Encode();
      AppendBytesPrefixed(payload, enc);
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.vc_ref_runs.size()));
    for (const VcRefRun& vr : lf.vc_ref_runs) {
      AppendUleb128(payload, vr.start_local);
      AppendUleb128(payload, vr.count);
      AppendUleb128(payload, vr.cp_idx);
      AppendUleb128(payload, vr.base_offset);
      AppendUleb128(payload, vr.stride);
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.gaps.size()));
    for (const SparseGap& g : lf.gaps) {
      AppendUleb128(payload, g.local_pos);
      AppendLe64(payload, g.gap.dropped_count);
      AppendLe64(payload, g.gap.first_dropped_seq);
      AppendLe64(payload, g.gap.last_dropped_seq);
      payload.push_back(static_cast<std::uint8_t>(g.gap.drop_reason));
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.dep_literals.size()));
    for (const SparseDeps& sd : lf.dep_literals) {
      AppendUleb128(payload, sd.local_pos);
      AppendLe32(payload, static_cast<std::uint32_t>(sd.deps.size()));
      for (const EventId d : sd.deps) {
        AppendLe64(payload, d);
      }
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.clock_literals.size()));
    for (const SparseClock& sc : lf.clock_literals) {
      AppendUleb128(payload, sc.local_pos);
      payload.push_back(static_cast<std::uint8_t>(sc.ref.mode));
      if (sc.ref.mode == PayloadMode::kChunkDigest) {
        payload.insert(payload.end(), sc.ref.digest.begin(), sc.ref.digest.end());
      } else if (sc.ref.mode == PayloadMode::kInline) {
        AppendBytesPrefixed(payload, sc.ref.inline_bytes);
      }
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.payload_literals.size()));
    for (const SparsePayloadTriple& tp : lf.payload_literals) {
      AppendUleb128(payload, tp.local_pos);
      payload.push_back(tp.mask);
      if ((tp.mask & 1U) != 0U) {
        AppendBytesPrefixed(payload, tp.in_bytes);
      }
      if ((tp.mask & 2U) != 0U) {
        AppendBytesPrefixed(payload, tp.out_bytes);
      }
      if ((tp.mask & 4U) != 0U) {
        AppendBytesPrefixed(payload, tp.snap_bytes);
      }
    }
    AppendLe32(payload, static_cast<std::uint32_t>(lf.actor_boundaries.size()));
    for (const ActorBoundary& ab : lf.actor_boundaries) {
      AppendLe64(payload, ab.actor_id);
      AppendLe64(payload, ab.first_seq);
      AppendLe64(payload, ab.last_seq);
      AppendLe64(payload, ab.first_pos);
      AppendLe64(payload, ab.last_pos);
    }

    WriteChunkFrame(static_cast<std::uint16_t>(RftfChunkType::kBlocks), 0U, 1U, payload, out);
    ++total_chunks;
  }

  // Optional chunk 0x0106: CrossEdges index.
  if (impl_->stats.cross_index_complete && !impl_->cross_edges.empty()) {
    std::vector<std::uint8_t> payload;
    payload.reserve(impl_->cross_edges.size() * 32U);
    for (const CrossEdge& e : impl_->cross_edges) {
      AppendLe64(payload, e.src_event_id);
      AppendLe64(payload, e.src_pos);
      AppendLe64(payload, e.dst_event_id);
      AppendLe64(payload, e.dst_pos);
    }
    WriteChunkFrame(static_cast<std::uint16_t>(RftfChunkType::kCrossEdges), kRftbChunkFlagOptional,
                    static_cast<std::uint32_t>(impl_->cross_edges.size()), payload, out);
    ++total_chunks;
  }

  // Mandatory 96-byte EOF Trailer (payload 76 bytes).
  const std::uint64_t trailer_offset = static_cast<std::uint64_t>(out.size());
  std::uint8_t tp[kRftfTrailerPayloadBytes]{};
  WriteLe64(tp + 0U, impl_->total_events);
  WriteLe64(tp + 8U, static_cast<std::uint64_t>(impl_->leaves.size()));
  WriteLe64(tp + 16U, total_chunks);
  std::memcpy(tp + 24U, impl_->root_digest.data(), 32U);
  WriteLe64(tp + 56U, trailer_offset);
  std::memcpy(tp + 64U, kRftfEofMagic.data(), 4U);
  // [68..76) zero reserved.
  WriteChunkFrame(static_cast<std::uint16_t>(RftfChunkType::kEofTrailer), 0U, 0U, tp, out);
  return Verdict::kClean;
}

Verdict FoldedTrace::DecodeBytes(std::span<const std::uint8_t> bytes, const FoldLimits& limits,
                                 bool verify_merkle, FoldedTrace& out, Diagnostic& error) {
  if (bytes.size() > kMaxRftfFileBytes) {
    return SetError(Verdict::kResourceExhaustion, error, "rftf_file_too_large",
                    "RFTF input exceeds size limit");
  }
  if (bytes.size() < kRftfHeaderBytes) {
    return SetError(Verdict::kMalformedInput, error, "truncated_rftf_header",
                    "RFTF input shorter than 64-byte header");
  }
  if (std::memcmp(bytes.data(), kRftfMagic.data(), kRftfMagic.size()) != 0) {
    return SetError(Verdict::kMalformedInput, error, "invalid_rftf_magic",
                    "missing RFTF magic header");
  }
  const std::uint16_t format_major = ReadLe16(bytes.data() + 4U);
  const std::uint16_t format_minor = ReadLe16(bytes.data() + 6U);
  const std::uint16_t schema_major = ReadLe16(bytes.data() + 8U);
  const std::uint16_t header_len = ReadLe16(bytes.data() + 12U);
  const std::uint8_t raw_mode = bytes[14];
  const std::uint8_t hash_algo = bytes[15];
  const std::uint16_t checksum_algo = ReadLe16(bytes.data() + 16U);
  const std::uint16_t reserved0 = ReadLe16(bytes.data() + 18U);
  const std::uint32_t feature_flags = ReadLe32(bytes.data() + 20U);
  const std::uint64_t original_events = ReadLe64(bytes.data() + 24U);
  const std::uint32_t block_events = ReadLe32(bytes.data() + 32U);
  const std::uint64_t trace_id = ReadLe64(bytes.data() + 36U);

  if (format_major != kRftfFormatMajor) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_rftf_format",
                    "unsupported RFTF format_major");
  }
  if (schema_major != kRftfSchemaMajor) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_rftf_schema",
                    "unsupported RFTF schema_major");
  }
  if (format_minor == 0U && header_len != kRftfHeaderBytes) {
    return SetError(Verdict::kMalformedInput, error, "invalid_rftf_header_len",
                    "RFTF v1.0 requires header_len == 64");
  }
  if (header_len < kRftfHeaderBytes || header_len > bytes.size()) {
    return SetError(Verdict::kMalformedInput, error, "invalid_rftf_header_len",
                    "RFTF header_len out of bounds");
  }
  if (format_minor == 0U) {
    if (reserved0 != 0U) {
      return SetError(Verdict::kMalformedInput, error, "nonzero_rftf_reserved",
                      "RFTF v1.0 reserved0 must be 0");
    }
    for (std::size_t i = 44U; i < 60U; ++i) {
      if (bytes[i] != 0U) {
        return SetError(Verdict::kMalformedInput, error, "nonzero_rftf_reserved",
                        "RFTF v1.0 reserved bytes must be 0");
      }
    }
  }
  if (hash_algo != kRftfHashSha256 || checksum_algo != kRftbChecksumCrc32c) {
    return SetError(Verdict::kMalformedInput, error, "unsupported_rftf_algo",
                    "unsupported RFTF hash or checksum algorithm");
  }
  if ((feature_flags & kRftfMandatoryFeatureMask & ~kRftfKnownMandatoryFeatures) != 0U) {
    return SetError(Verdict::kMalformedInput, error, "unknown_mandatory_feature",
                    "RFTF contains unknown mandatory feature flags");
  }
  if (raw_mode > 1U) {
    return SetError(Verdict::kMalformedInput, error, "invalid_fold_mode", "invalid RFTF fold_mode");
  }
  const bool has_lossy_flag = (feature_flags & kFoldFlagLossyCanonicalized) != 0U;
  if (has_lossy_flag !=
      (raw_mode == static_cast<std::uint8_t>(FoldMode::kObservationalEquivalence))) {
    return SetError(Verdict::kMalformedInput, error, "inconsistent_lossy_flag",
                    "kFoldFlagLossyCanonicalized must match fold_mode");
  }
  if (raw_mode == static_cast<std::uint8_t>(FoldMode::kBitIdentical) &&
      (feature_flags & (kFoldFlagDropMetadata | kFoldFlagDropSnapshots)) != 0U) {
    return SetError(Verdict::kMalformedInput, error, "inconsistent_lossy_flag",
                    "drop flags are forbidden in FoldMode::kBitIdentical");
  }
  if (!IsPowerOfTwo(block_events) || block_events < kMinBlockEvents ||
      block_events > kMaxBlockEvents) {
    return SetError(Verdict::kMalformedInput, error, "invalid_block_events",
                    "RFTF block_events must be a power of 2 in [64, 65536]");
  }
  if (original_events > limits.max_events) {
    return SetError(Verdict::kResourceExhaustion, error, "max_events_exceeded",
                    "RFTF event count exceeds limits.max_events");
  }
  const std::uint32_t expected_hcrc = ReadLe32(bytes.data() + (header_len - 4U));
  const std::uint32_t actual_hcrc = CpgComputeCrc32c(bytes.subspan(0U, header_len - 4U));
  if (expected_hcrc != actual_hcrc) {
    return SetError(Verdict::kMalformedInput, error, "rftf_header_crc_mismatch",
                    "RFTF header CRC32C verification failed");
  }

  auto impl = std::make_unique<Impl>();
  impl->mode = static_cast<FoldMode>(raw_mode);
  impl->trace_id = trace_id;
  impl->feature_flags = feature_flags;
  impl->block_events = block_events;
  impl->total_events = original_events;
  impl->limits = limits;
  impl->chunk_store = ChunkStore(limits.chunk_store_limits);
  impl->has_full_merkle = (feature_flags & kRftfOptHasFullMerkle) != 0U;

  std::size_t pos = header_len;
  std::uint64_t chunks_seen = 0ULL;
  bool seen_chunk_store = false;
  bool seen_templates = false;
  bool seen_rules = false;
  bool seen_cross_edges = false;
  bool seen_trailer = false;
  Digest256 trailer_root{};

  auto read_ref = [](ByteReader& br, PayloadRef& ref, std::size_t max_bytes,
                     bool allow_residual = true) -> bool {
    std::uint8_t m = 0U;
    if (!br.ReadU8(m) || m > (allow_residual ? 3U : 2U)) {
      return false;
    }
    ref.mode = static_cast<PayloadMode>(m);
    if (ref.mode == PayloadMode::kChunkDigest) {
      return br.ReadFixed(ref.digest.data(), 32U);
    }
    if (ref.mode == PayloadMode::kInline) {
      std::uint32_t len = 0U;
      if (!br.ReadU32(len) || len > max_bytes) {
        return false;
      }
      return br.ReadBytes(len, ref.inline_bytes);
    }
    return true;
  };

  while (pos < bytes.size()) {
    const std::uint64_t chunk_offset = static_cast<std::uint64_t>(pos);
    if (bytes.size() - pos < kRftbChunkHeaderBytes + kRftbChunkCrcBytes) {
      return SetError(Verdict::kMalformedInput, error, "truncated_rftf_chunk",
                      "RFTF ended inside chunk framing");
    }
    const std::uint16_t ctype = ReadLe16(bytes.data() + pos + 0U);
    const std::uint16_t cflags = ReadLe16(bytes.data() + pos + 2U);
    const std::uint32_t plen = ReadLe32(bytes.data() + pos + 4U);
    const std::uint32_t rcount = ReadLe32(bytes.data() + pos + 8U);
    const std::uint32_t cres = ReadLe32(bytes.data() + pos + 12U);
    if (plen > kMaxRftfChunkPayloadBytes ||
        bytes.size() - pos - kRftbChunkHeaderBytes - kRftbChunkCrcBytes < plen) {
      return SetError(Verdict::kMalformedInput, error, "truncated_rftf_payload",
                      "RFTF chunk payload truncated or exceeds limit");
    }
    const std::span<const std::uint8_t> ch_and_pay =
        bytes.subspan(pos, kRftbChunkHeaderBytes + plen);
    const std::uint32_t expected_crc = ReadLe32(bytes.data() + pos + kRftbChunkHeaderBytes + plen);
    if (CpgComputeCrc32c(ch_and_pay) != expected_crc) {
      return SetError(Verdict::kMalformedInput, error, "rftf_chunk_crc_mismatch",
                      "RFTF chunk CRC32C verification failed");
    }
    const std::span<const std::uint8_t> payload = bytes.subspan(pos + kRftbChunkHeaderBytes, plen);
    pos += kRftbChunkHeaderBytes + plen + kRftbChunkCrcBytes;

    if (ctype == static_cast<std::uint16_t>(RftfChunkType::kEofTrailer)) {
      if (cflags != 0U || plen != kRftfTrailerPayloadBytes || rcount != 0U || cres != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_trailer",
                        "invalid RFTF EOF trailer framing");
      }
      const std::uint64_t t_events = ReadLe64(payload.data() + 0U);
      const std::uint64_t t_blocks = ReadLe64(payload.data() + 8U);
      const std::uint64_t t_chunks = ReadLe64(payload.data() + 16U);
      std::memcpy(trailer_root.data(), payload.data() + 24U, 32U);
      const std::uint64_t t_off = ReadLe64(payload.data() + 56U);
      if (std::memcmp(payload.data() + 64U, kRftfEofMagic.data(), 4U) != 0) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_eof_magic",
                        "missing RFTE magic in trailer");
      }
      for (std::size_t i = 68U; i < 76U; ++i) {
        if (payload[i] != 0U) {
          return SetError(Verdict::kMalformedInput, error, "nonzero_rftf_trailer_reserved",
                          "RFTF trailer reserved bytes must be 0");
        }
      }
      if (t_events != original_events || t_blocks != impl->leaves.size() ||
          t_chunks != chunks_seen || t_off != chunk_offset) {
        return SetError(Verdict::kMalformedInput, error, "rftf_trailer_mismatch",
                        "RFTF trailer counters or offset do not match stream");
      }
      seen_trailer = true;
      if (pos != bytes.size()) {
        return SetError(Verdict::kMalformedInput, error, "trailing_bytes_after_rftf_trailer",
                        "unexpected trailing bytes after RFTF EOF trailer");
      }
      break;
    }

    if (ctype == static_cast<std::uint16_t>(RftfChunkType::kChunkStore)) {
      if (seen_chunk_store) {
        return SetError(Verdict::kMalformedInput, error, "duplicate_rftf_chunk",
                        "duplicate kChunkStore chunk");
      }
      seen_chunk_store = true;
      if (cflags != 0U || cres != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_chunk_header",
                        "kChunkStore flags and reserved must be 0");
      }
      ByteReader br(payload);
      for (std::uint32_t i = 0U; i < rcount; ++i) {
        Digest256 expected_d{};
        std::uint32_t blen = 0U;
        std::vector<std::uint8_t> blob;
        if (!br.ReadFixed(expected_d.data(), 32U) || !br.ReadU32(blen) ||
            blen > limits.chunk_store_limits.max_chunk_bytes || !br.ReadBytes(blen, blob)) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_chunk_store",
                          "corrupt kChunkStore entry");
        }
        Digest256 got_d{};
        const Verdict pv = impl->chunk_store.Put(blob, got_d, error);
        if (pv != Verdict::kClean) {
          return pv;
        }
        if (!DigestEqual(got_d, expected_d)) {
          return SetError(Verdict::kMalformedInput, error, "chunk_digest_mismatch",
                          "RFTF chunk store entry failed SHA-256 verification");
        }
      }
      if (br.Remaining() != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_chunk_store",
                        "trailing bytes inside kChunkStore chunk");
      }
    } else if (ctype == static_cast<std::uint16_t>(RftfChunkType::kTemplates)) {
      if (seen_templates) {
        return SetError(Verdict::kMalformedInput, error, "duplicate_rftf_chunk",
                        "duplicate kTemplates chunk");
      }
      seen_templates = true;
      if (cflags != 0U || cres != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_chunk_header",
                        "kTemplates flags and reserved must be 0");
      }
      ByteReader br(payload);
      std::uint32_t op_cnt = 0U;
      const std::size_t max_op_cnt =
          (limits.max_templates <= std::numeric_limits<std::size_t>::max() - 1024U)
              ? (limits.max_templates + 1024U)
              : std::numeric_limits<std::size_t>::max();
      if (!br.ReadU32(op_cnt) || op_cnt > max_op_cnt) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                        "invalid op_dict count");
      }
      impl->op_dict.resize(op_cnt);
      for (std::uint32_t i = 0U; i < op_cnt; ++i) {
        std::uint32_t len = 0U;
        if (!br.ReadU32(len) || len > limits.cpg_limits.max_op_bytes ||
            !br.ReadString(len, impl->op_dict[i])) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                          "invalid op_dict entry");
        }
      }
      std::uint32_t t_cnt = 0U;
      if (!br.ReadU32(t_cnt) || t_cnt != rcount || t_cnt > limits.max_templates) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                        "invalid template count");
      }
      impl->templates.resize(t_cnt);
      for (std::uint32_t i = 0U; i < t_cnt; ++i) {
        EventTemplate& t = impl->templates[i];
        std::uint8_t dm = 0U;
        std::uint8_t cm = 0U;
        if (!br.ReadU64(t.actor_id) || !br.ReadU8(t.raw_kind) || !br.ReadU8(t.event_flags) ||
            !br.ReadU8(t.raw_clock_tag) || !br.ReadU32(t.op_id) || t.op_id >= op_cnt ||
            !br.ReadU8(dm) || dm > 2U) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                          "corrupt template entry");
        }
        t.dep_mode = static_cast<DepMode>(dm);
        if (t.dep_mode == DepMode::kTemplateDeltas) {
          std::uint32_t dc = 0U;
          if (!br.ReadU32(dc) || dc > limits.cpg_limits.max_deps) {
            return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                            "invalid template dep_count");
          }
          t.dep_deltas.resize(dc);
          for (std::uint32_t k = 0U; k < dc; ++k) {
            if (!br.ReadZigZag(t.dep_deltas[k])) {
              return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                              "invalid template dep delta");
            }
          }
        }
        if (!br.ReadU8(cm) || cm > 2U) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                          "invalid template clock_mode");
        }
        t.clock_mode = static_cast<ClockMode>(cm);
        if (!read_ref(br, t.input, limits.cpg_limits.max_input_bytes) ||
            !read_ref(br, t.output, limits.cpg_limits.max_output_bytes) ||
            !read_ref(br, t.snapshot, limits.cpg_limits.max_snapshot_bytes)) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                          "invalid template payload ref");
        }
      }
      if (br.Remaining() != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_templates",
                        "trailing bytes inside kTemplates chunk");
      }
    } else if (ctype == static_cast<std::uint16_t>(RftfChunkType::kRules)) {
      if (seen_rules) {
        return SetError(Verdict::kMalformedInput, error, "duplicate_rftf_chunk",
                        "duplicate kRules chunk");
      }
      seen_rules = true;
      if (cflags != 0U || cres != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_chunk_header",
                        "kRules flags and reserved must be 0");
      }
      if (rcount > limits.max_rules) {
        return SetError(Verdict::kResourceExhaustion, error, "max_rules_exceeded",
                        "RFTF rule count exceeds limits.max_rules");
      }
      if (payload.size() != static_cast<std::size_t>(rcount) * 9U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_rules",
                        "kRules payload size mismatch");
      }
      impl->rules.resize(rcount);
      for (std::uint32_t i = 0U; i < rcount; ++i) {
        const std::uint8_t* rp = payload.data() + static_cast<std::size_t>(i) * 9U;
        if (rp[0] > 1U) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_rules",
                          "invalid rule tag");
        }
        const bool is_rep = (rp[0] == 1U);
        const std::uint32_t a = ReadLe32(rp + 1U);
        const std::uint32_t b = ReadLe32(rp + 5U);
        auto check_sym = [&](std::uint32_t s) -> bool {
          const std::uint32_t k = s & kSymKindMask;
          const std::uint32_t idx = s & kSymIndexMask;
          if (k == kSymRuleTag) {
            return idx < i;  // strict acyclicity!
          }
          if (k == kSymTemplateTag) {
            return idx < impl->templates.size();
          }
          return k == kSymLiteralTag;
        };
        if (!check_sym(a)) {
          return SetError(Verdict::kMalformedInput, error, "cyclic_or_invalid_rule",
                          "rule references forward or invalid symbol");
        }
        std::uint32_t d = 0U;
        std::uint64_t ec = 0ULL;
        if (is_rep) {
          if (b < 2U) {
            return SetError(Verdict::kMalformedInput, error, "invalid_repeat_count",
                            "repeat rule count must be >= 2");
          }
          const std::uint32_t bd =
              ((a & kSymKindMask) == kSymRuleTag) ? impl->rules[a & kSymIndexMask].depth : 0U;
          const std::uint64_t bl = ((a & kSymKindMask) == kSymRuleTag)
                                       ? impl->rules[a & kSymIndexMask].event_count
                                       : 1ULL;
          d = bd + 1U;
          if (bl == 0ULL || b > std::numeric_limits<std::uint64_t>::max() / bl) {
            return SetError(Verdict::kMalformedInput, error, "rule_event_count_overflow",
                            "repeat rule event count overflow");
          }
          ec = bl * static_cast<std::uint64_t>(b);
        } else {
          if (!check_sym(b)) {
            return SetError(Verdict::kMalformedInput, error, "cyclic_or_invalid_rule",
                            "pair rule rhs references forward or invalid symbol");
          }
          const std::uint32_t ld =
              ((a & kSymKindMask) == kSymRuleTag) ? impl->rules[a & kSymIndexMask].depth : 0U;
          const std::uint32_t rd =
              ((b & kSymKindMask) == kSymRuleTag) ? impl->rules[b & kSymIndexMask].depth : 0U;
          const std::uint64_t ll = ((a & kSymKindMask) == kSymRuleTag)
                                       ? impl->rules[a & kSymIndexMask].event_count
                                       : 1ULL;
          const std::uint64_t rl = ((b & kSymKindMask) == kSymRuleTag)
                                       ? impl->rules[b & kSymIndexMask].event_count
                                       : 1ULL;
          d = std::max(ld, rd) + 1U;
          if (!CheckedAddU64(ll, rl, ec)) {
            return SetError(Verdict::kMalformedInput, error, "rule_event_count_overflow",
                            "pair rule event count overflow");
          }
        }
        if (d > limits.max_rule_depth) {
          return SetError(Verdict::kResourceExhaustion, error, "max_rule_depth_exceeded",
                          "RFTF rule depth exceeds limits.max_rule_depth");
        }
        impl->rules[i] = RuleEntry{is_rep, a, b, d, ec};
      }
    } else if (ctype == static_cast<std::uint16_t>(RftfChunkType::kBlocks)) {
      if (cflags != 0U || cres != 0U || rcount != 1U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid kBlocks chunk header");
      }
      ByteReader br(payload);
      LeafBlock lf;
      std::uint8_t has_gap = 0U;
      std::uint8_t drop_ov = 0U;
      std::uint8_t has_fault = 0U;
      std::uint8_t has_cmp = 0U;
      std::uint64_t itc_d = 0ULL;
      std::uint64_t itc_n = 0ULL;
      std::uint64_t dist_actors = 0ULL;
      std::uint32_t inline_actor_cnt = 0U;
      if (!br.ReadU32(lf.event_count) || lf.event_count == 0U || lf.event_count > block_events ||
          !br.ReadFixed(lf.summary.state_hash.data(), 32U) || !br.ReadU64(lf.summary.min_seq) ||
          !br.ReadU64(lf.summary.max_seq) || !br.ReadU64(lf.summary.min_event_id) ||
          !br.ReadU64(lf.summary.max_event_id) || !br.ReadU8(has_gap) || has_gap > 1U ||
          !br.ReadU64(lf.summary.gap_event_count) || !br.ReadU64(lf.summary.dropped_event_count) ||
          !br.ReadU8(drop_ov) || drop_ov > 1U || !br.ReadU8(has_fault) || has_fault > 1U ||
          !br.ReadU32(lf.summary.fault_flags) ||
          !br.ReadU8(lf.summary.clock_summary.clock_tags_present_mask) || !br.ReadU8(has_cmp) ||
          has_cmp > 1U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "corrupt block summary header");
      }
      lf.summary.event_count = lf.event_count;
      lf.summary.has_gap = (has_gap == 1U);
      lf.summary.dropped_count_overflow = (drop_ov == 1U);
      lf.summary.has_fault = (has_fault == 1U);
      lf.summary.clock_summary.has_comparable_bounds = (has_cmp == 1U);
      if (has_cmp == 1U) {
        std::uint32_t ml1 = 0U;
        std::uint32_t ml2 = 0U;
        std::vector<std::uint8_t> b1;
        std::vector<std::uint8_t> b2;
        if (!br.ReadU32(ml1) || !br.ReadBytes(ml1, b1) || !br.ReadU32(ml2) ||
            !br.ReadBytes(ml2, b2) || !br.ReadU64(lf.summary.clock_summary.min_vc_sum) ||
            !br.ReadU64(lf.summary.clock_summary.max_vc_sum) ||
            VectorClock::Decode(b1, lf.summary.clock_summary.vc_min,
                                limits.max_summary_vc_actors) != ClockStatus::kOk ||
            VectorClock::Decode(b2, lf.summary.clock_summary.vc_max,
                                limits.max_summary_vc_actors) != ClockStatus::kOk) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt block VC summary");
        }
      }
      if (!br.ReadU64(itc_d) || !br.ReadU64(itc_n) || !br.ReadU64(lf.summary.actor_bloom[0]) ||
          !br.ReadU64(lf.summary.actor_bloom[1]) || !br.ReadU64(dist_actors) ||
          !br.ReadU32(inline_actor_cnt) || inline_actor_cnt > kInlineActorLimit) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "corrupt block actor summary");
      }
      if (itc_d > std::numeric_limits<std::size_t>::max() ||
          itc_n > std::numeric_limits<std::size_t>::max() ||
          dist_actors > std::numeric_limits<std::size_t>::max()) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "block actor or ITC summary count overflows size_t");
      }
      lf.summary.clock_summary.max_itc_depth = static_cast<std::size_t>(itc_d);
      lf.summary.clock_summary.max_itc_nodes = static_cast<std::size_t>(itc_n);
      lf.summary.distinct_actor_count = static_cast<std::size_t>(dist_actors);
      lf.summary.actors_inline_exact.resize(inline_actor_cnt);
      for (std::uint32_t i = 0U; i < inline_actor_cnt; ++i) {
        if (!br.ReadU64(lf.summary.actors_inline_exact[i])) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt inline actor list");
        }
      }

      std::uint32_t cnt = 0U;
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid root_syms count");
      }
      lf.root_syms.resize(cnt);
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        if (!br.ReadU32(lf.root_syms[i])) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "truncated root_syms");
        }
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid literals count");
      }
      lf.literals.resize(cnt);
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        if (!DecodeRawEvent(br, limits.cpg_limits, lf.literals[i])) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt literal event");
        }
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid id_runs count");
      }
      lf.id_runs.resize(cnt);
      std::uint32_t cur_pos = 0U;
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        std::uint64_t rc = 0ULL;
        if (!br.ReadUleb128(rc) || rc == 0ULL || rc > lf.event_count - cur_pos ||
            !br.ReadZigZag(lf.id_runs[i].base) || !br.ReadZigZag(lf.id_runs[i].stride)) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block", "corrupt id_runs");
        }
        lf.id_runs[i].start_local = cur_pos;
        lf.id_runs[i].count = static_cast<std::uint32_t>(rc);
        cur_pos += lf.id_runs[i].count;
      }
      if (cur_pos != lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "incomplete_id_runs",
                        "id_runs do not cover every event in leaf block");
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid seq_runs count");
      }
      lf.seq_runs.resize(cnt);
      cur_pos = 0U;
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        std::uint64_t rc = 0ULL;
        if (!br.ReadUleb128(rc) || rc == 0ULL || rc > lf.event_count - cur_pos ||
            !br.ReadZigZag(lf.seq_runs[i].base) || !br.ReadZigZag(lf.seq_runs[i].stride)) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt seq_runs");
        }
        lf.seq_runs[i].start_local = cur_pos;
        lf.seq_runs[i].count = static_cast<std::uint32_t>(rc);
        cur_pos += lf.seq_runs[i].count;
      }
      if (cur_pos != lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "incomplete_seq_runs",
                        "seq_runs do not cover every event in leaf block");
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid vc_checkpoints count");
      }
      lf.vc_checkpoints.resize(cnt);
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        std::uint32_t blen = 0U;
        std::vector<std::uint8_t> vb;
        if (!br.ReadU32(blen) || blen > limits.cpg_limits.max_clock_bytes ||
            !br.ReadBytes(blen, vb) ||
            VectorClock::Decode(vb, lf.vc_checkpoints[i], limits.cpg_limits.max_actors) !=
                ClockStatus::kOk) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt vc_checkpoint");
        }
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid vc_ref_runs count");
      }
      lf.vc_ref_runs.resize(cnt);
      std::uint64_t prev_vc_end = 0ULL;
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        std::uint64_t a = 0ULL;
        std::uint64_t b = 0ULL;
        std::uint64_t c = 0ULL;
        std::uint64_t d = 0ULL;
        std::uint64_t e = 0ULL;
        constexpr std::uint64_t kMaxU32 = std::numeric_limits<std::uint32_t>::max();
        if (!br.ReadUleb128(a) || !br.ReadUleb128(b) || !br.ReadUleb128(c) || !br.ReadUleb128(d) ||
            !br.ReadUleb128(e) || a > kMaxU32 || b > kMaxU32 || c > kMaxU32 || d > kMaxU32 ||
            e > kMaxU32 || a < prev_vc_end || a >= lf.event_count || b == 0ULL ||
            b > lf.event_count - a || c >= lf.vc_checkpoints.size()) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt vc_ref_run");
        }
        prev_vc_end = a + b;
        lf.vc_ref_runs[i] = VcRefRun{static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b),
                                     static_cast<std::uint32_t>(c), static_cast<std::uint32_t>(d),
                                     static_cast<std::uint32_t>(e)};
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid gaps count");
      }
      lf.gaps.resize(cnt);
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        std::uint64_t lp = 0ULL;
        std::uint8_t reason = 0U;
        if (!br.ReadUleb128(lp) || lp >= lf.event_count ||
            (i > 0U && lp <= lf.gaps[i - 1U].local_pos) ||
            !br.ReadU64(lf.gaps[i].gap.dropped_count) ||
            !br.ReadU64(lf.gaps[i].gap.first_dropped_seq) ||
            !br.ReadU64(lf.gaps[i].gap.last_dropped_seq) || !br.ReadU8(reason)) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt sparse gap");
        }
        lf.gaps[i].local_pos = static_cast<std::uint32_t>(lp);
        lf.gaps[i].gap.drop_reason = static_cast<DropReason>(reason);
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid dep_literals count");
      }
      lf.dep_literals.resize(cnt);
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        std::uint64_t lp = 0ULL;
        std::uint32_t dc = 0U;
        if (!br.ReadUleb128(lp) || lp >= lf.event_count ||
            (i > 0U && lp <= lf.dep_literals[i - 1U].local_pos) || !br.ReadU32(dc) ||
            dc > limits.cpg_limits.max_deps) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt dep_literals");
        }
        lf.dep_literals[i].local_pos = static_cast<std::uint32_t>(lp);
        lf.dep_literals[i].deps.resize(dc);
        for (std::uint32_t k = 0U; k < dc; ++k) {
          if (!br.ReadU64(lf.dep_literals[i].deps[k])) {
            return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                            "truncated dep_literals");
          }
        }
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid clock_literals count");
      }
      lf.clock_literals.resize(cnt);
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        std::uint64_t lp = 0ULL;
        if (!br.ReadUleb128(lp) || lp >= lf.event_count ||
            (i > 0U && lp <= lf.clock_literals[i - 1U].local_pos) ||
            !read_ref(br, lf.clock_literals[i].ref, limits.cpg_limits.max_clock_bytes, false)) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt clock_literals");
        }
        lf.clock_literals[i].local_pos = static_cast<std::uint32_t>(lp);
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid payload_literals count");
      }
      lf.payload_literals.resize(cnt);
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        std::uint64_t lp = 0ULL;
        std::uint8_t mask = 0U;
        if (!br.ReadUleb128(lp) || lp >= lf.event_count ||
            (i > 0U && lp <= lf.payload_literals[i - 1U].local_pos) || !br.ReadU8(mask) ||
            mask == 0U || (mask & ~7U) != 0U) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt payload_literals");
        }
        lf.payload_literals[i].local_pos = static_cast<std::uint32_t>(lp);
        lf.payload_literals[i].mask = mask;
        std::uint32_t blen = 0U;
        if ((mask & 1U) != 0U) {
          if (!br.ReadU32(blen) || blen > limits.cpg_limits.max_input_bytes ||
              !br.ReadBytes(blen, lf.payload_literals[i].in_bytes)) {
            return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                            "corrupt input residual");
          }
        }
        if ((mask & 2U) != 0U) {
          if (!br.ReadU32(blen) || blen > limits.cpg_limits.max_output_bytes ||
              !br.ReadBytes(blen, lf.payload_literals[i].out_bytes)) {
            return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                            "corrupt output residual");
          }
        }
        if ((mask & 4U) != 0U) {
          if (!br.ReadU32(blen) || blen > limits.cpg_limits.max_snapshot_bytes ||
              !br.ReadBytes(blen, lf.payload_literals[i].snap_bytes)) {
            return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                            "corrupt snapshot residual");
          }
        }
      }
      if (!br.ReadU32(cnt) || cnt > lf.event_count) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "invalid actor_boundaries count");
      }
      lf.actor_boundaries.resize(cnt);
      for (std::uint32_t i = 0U; i < cnt; ++i) {
        if (!br.ReadU64(lf.actor_boundaries[i].actor_id) ||
            !br.ReadU64(lf.actor_boundaries[i].first_seq) ||
            !br.ReadU64(lf.actor_boundaries[i].last_seq) ||
            !br.ReadU64(lf.actor_boundaries[i].first_pos) ||
            !br.ReadU64(lf.actor_boundaries[i].last_pos) ||
            lf.actor_boundaries[i].first_pos > lf.actor_boundaries[i].last_pos ||
            (i > 0U && lf.actor_boundaries[i].actor_id <= lf.actor_boundaries[i - 1U].actor_id)) {
          return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                          "corrupt actor_boundaries");
        }
      }
      if (br.Remaining() != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_block",
                        "trailing bytes inside kBlocks chunk");
      }
      impl->leaves.push_back(std::move(lf));
    } else if (ctype == static_cast<std::uint16_t>(RftfChunkType::kCrossEdges)) {
      if (seen_cross_edges) {
        return SetError(Verdict::kMalformedInput, error, "duplicate_rftf_chunk",
                        "duplicate kCrossEdges chunk");
      }
      seen_cross_edges = true;
      if ((cflags & ~kRftbChunkFlagOptional) != 0U || cres != 0U) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_cross_edges_header",
                        "kCrossEdges has unknown flags or nonzero reserved field");
      }
      if (rcount > limits.max_indexed_cross_edges ||
          static_cast<std::uint64_t>(rcount) * 32ULL !=
              static_cast<std::uint64_t>(payload.size())) {
        return SetError(Verdict::kMalformedInput, error, "invalid_rftf_cross_edges",
                        "invalid kCrossEdges chunk size");
      }
      // Validated and rebuilt cleanly in VerifyAndRebuildAfterDecode.
    } else if ((cflags & kRftbChunkFlagOptional) == 0U) {
      return SetError(Verdict::kMalformedInput, error, "unknown_mandatory_chunk",
                      "unknown mandatory RFTF chunk type");
    }
    ++chunks_seen;
  }

  if (!seen_trailer) {
    return SetError(Verdict::kMalformedInput, error, "missing_rftf_trailer",
                    "RFTF input ended without verified EOF trailer");
  }

  const Verdict rv = impl->VerifyAndRebuildAfterDecode(verify_merkle, trailer_root, error);
  if (rv != Verdict::kClean) {
    return rv;
  }
  out.impl_ = std::move(impl);
  return Verdict::kClean;
}

Verdict FoldedTrace::WriteFile(const std::filesystem::path& path, bool force_overwrite,
                               Diagnostic& error) const {
  std::vector<std::uint8_t> bytes;
  const Verdict ev = EncodeBytes(bytes, error);
  if (ev != Verdict::kClean) {
    return ev;
  }
  return WriteFileSafe(path, bytes, force_overwrite, error);
}

Verdict FoldedTrace::ReadFile(const std::filesystem::path& path, const FoldLimits& limits,
                              bool verify_merkle, FoldedTrace& out, Diagnostic& error) {
  std::error_code ec;
  const std::filesystem::file_status st = std::filesystem::symlink_status(path, ec);
  if (ec || st.type() == std::filesystem::file_type::not_found) {
    return SetError(Verdict::kMalformedInput, error, "file_not_found",
                    "RFTF file not found: " + PathToUtf8(path));
  }
  if (std::filesystem::is_symlink(st)) {
    return SetError(Verdict::kMalformedInput, error, "symlink_rejected",
                    "refusing to read symlink: " + PathToUtf8(path));
  }
#ifdef _WIN32
  const DWORD attrs = GetFileAttributesW(path.c_str());
  if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
    return SetError(Verdict::kMalformedInput, error, "reparse_point_rejected",
                    "refusing to read Windows reparse point: " + PathToUtf8(path));
  }
#endif
  if (std::filesystem::is_directory(st)) {
    return SetError(Verdict::kMalformedInput, error, "input_is_directory",
                    "RFTF path is a directory: " + PathToUtf8(path));
  }
  if (!std::filesystem::is_regular_file(st)) {
    return SetError(Verdict::kMalformedInput, error, "not_regular_file",
                    "RFTF path is not a regular file: " + PathToUtf8(path));
  }
  const std::uint64_t fsize = std::filesystem::file_size(path, ec);
  if (ec) {
    return SetError(Verdict::kInternalError, error, "file_stat_failed",
                    "failed to query RFTF file size: " + PathToUtf8(path));
  }
  if (fsize > kMaxRftfFileBytes) {
    return SetError(Verdict::kResourceExhaustion, error, "rftf_file_too_large",
                    "RFTF file exceeds size limit");
  }
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return SetError(Verdict::kInternalError, error, "file_open_failed",
                    "failed to open RFTF file: " + PathToUtf8(path));
  }
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(fsize));
  if (fsize > 0ULL) {
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(fsize));
    if (static_cast<std::uint64_t>(in.gcount()) != fsize) {
      return SetError(Verdict::kInternalError, error, "file_read_failed",
                      "short read on RFTF file: " + PathToUtf8(path));
    }
  }
  return DecodeBytes(bytes, limits, verify_merkle, out, error);
}

}  // namespace replayfold
