#include "replayfold/merkle.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replayfold {
namespace {

constexpr std::uint8_t kCanonicalEventLeafVersion = 1U;

constexpr std::array<std::uint32_t, 8> kSha256InitialState = {
    0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
    0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
};

constexpr std::array<std::uint32_t, 64> kSha256RoundConstants = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
    0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
    0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
    0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
    0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
    0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
    0xc67178f2U,
};

constexpr std::uint32_t RotR(std::uint32_t value, unsigned int bits) noexcept {
  return (value >> bits) | (value << (32U - bits));
}

constexpr std::uint32_t Ch(std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept {
  return (x & y) ^ ((~x) & z);
}

constexpr std::uint32_t Maj(std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept {
  return (x & y) ^ (x & z) ^ (y & z);
}

constexpr std::uint32_t BigSigma0(std::uint32_t x) noexcept {
  return RotR(x, 2U) ^ RotR(x, 13U) ^ RotR(x, 22U);
}

constexpr std::uint32_t BigSigma1(std::uint32_t x) noexcept {
  return RotR(x, 6U) ^ RotR(x, 11U) ^ RotR(x, 25U);
}

constexpr std::uint32_t SmallSigma0(std::uint32_t x) noexcept {
  return RotR(x, 7U) ^ RotR(x, 18U) ^ (x >> 3U);
}

constexpr std::uint32_t SmallSigma1(std::uint32_t x) noexcept {
  return RotR(x, 17U) ^ RotR(x, 19U) ^ (x >> 10U);
}

std::uint32_t ReadBe32(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24U) | (static_cast<std::uint32_t>(p[1]) << 16U) |
         (static_cast<std::uint32_t>(p[2]) << 8U) | static_cast<std::uint32_t>(p[3]);
}

void WriteBe32(std::uint8_t* p, std::uint32_t value) noexcept {
  p[0] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
  p[1] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>(value & 0xFFU);
}

void WriteBe64(std::uint8_t* p, std::uint64_t value) noexcept {
  p[0] = static_cast<std::uint8_t>((value >> 56U) & 0xFFULL);
  p[1] = static_cast<std::uint8_t>((value >> 48U) & 0xFFULL);
  p[2] = static_cast<std::uint8_t>((value >> 40U) & 0xFFULL);
  p[3] = static_cast<std::uint8_t>((value >> 32U) & 0xFFULL);
  p[4] = static_cast<std::uint8_t>((value >> 24U) & 0xFFULL);
  p[5] = static_cast<std::uint8_t>((value >> 16U) & 0xFFULL);
  p[6] = static_cast<std::uint8_t>((value >> 8U) & 0xFFULL);
  p[7] = static_cast<std::uint8_t>(value & 0xFFULL);
}

void WriteLe32(std::uint8_t* p, std::uint32_t value) noexcept {
  p[0] = static_cast<std::uint8_t>(value & 0xFFU);
  p[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

void WriteLe64(std::uint8_t* p, std::uint64_t value) noexcept {
  p[0] = static_cast<std::uint8_t>(value & 0xFFULL);
  p[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFULL);
  p[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFULL);
  p[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFULL);
  p[4] = static_cast<std::uint8_t>((value >> 32U) & 0xFFULL);
  p[5] = static_cast<std::uint8_t>((value >> 40U) & 0xFFULL);
  p[6] = static_cast<std::uint8_t>((value >> 48U) & 0xFFULL);
  p[7] = static_cast<std::uint8_t>((value >> 56U) & 0xFFULL);
}

void AppendLeU8(std::vector<std::uint8_t>& out, std::uint8_t value) {
  out.push_back(value);
}

void AppendLeU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  std::array<std::uint8_t, 4> buf{};
  WriteLe32(buf.data(), value);
  out.insert(out.end(), buf.begin(), buf.end());
}

void AppendLeU64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  std::array<std::uint8_t, 8> buf{};
  WriteLe64(buf.data(), value);
  out.insert(out.end(), buf.begin(), buf.end());
}

std::uint32_t ToU32Length(std::size_t length) {
  if (length > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
    throw std::length_error("length exceeds uint32 encoding limit");
  }
  return static_cast<std::uint32_t>(length);
}

bool CheckedAddSize(std::size_t a, std::size_t b, std::size_t& out) noexcept {
  if (a > std::numeric_limits<std::size_t>::max() - b) {
    return false;
  }
  out = a + b;
  return true;
}

bool CheckedMulSize(std::size_t a, std::size_t b, std::size_t& out) noexcept {
  if (a == 0U || b == 0U) {
    out = 0U;
    return true;
  }
  if (a > std::numeric_limits<std::size_t>::max() / b) {
    return false;
  }
  out = a * b;
  return true;
}

bool ParseLowerHexNibble(char ch, std::uint8_t& out) noexcept {
  if (ch >= '0' && ch <= '9') {
    out = static_cast<std::uint8_t>(ch - '0');
    return true;
  }
  if (ch >= 'a' && ch <= 'f') {
    out = static_cast<std::uint8_t>(10 + (ch - 'a'));
    return true;
  }
  return false;
}

Verdict SetError(Verdict verdict, Diagnostic& error, std::string_view code,
                 std::string_view message) {
  error.code = std::string(code);
  error.message = std::string(message);
  error.line = 0U;
  error.col = 0U;
  error.event_id = 0ULL;
  return verdict;
}

void Sha256Compress(std::array<std::uint32_t, 8>& state, const std::uint8_t* block) noexcept {
  std::array<std::uint32_t, 64> w{};
  for (std::size_t i = 0U; i < 16U; ++i) {
    w[i] = ReadBe32(block + (i * 4U));
  }
  for (std::size_t i = 16U; i < 64U; ++i) {
    w[i] = SmallSigma1(w[i - 2U]) + w[i - 7U] + SmallSigma0(w[i - 15U]) + w[i - 16U];
  }

  std::uint32_t a = state[0];
  std::uint32_t b = state[1];
  std::uint32_t c = state[2];
  std::uint32_t d = state[3];
  std::uint32_t e = state[4];
  std::uint32_t f = state[5];
  std::uint32_t g = state[6];
  std::uint32_t h = state[7];

  for (std::size_t i = 0U; i < 64U; ++i) {
    const std::uint32_t t1 = h + BigSigma1(e) + Ch(e, f, g) + kSha256RoundConstants[i] + w[i];
    const std::uint32_t t2 = BigSigma0(a) + Maj(a, b, c);
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }

  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

void AppendLengthPrefixedBytes(std::vector<std::uint8_t>& out,
                               std::span<const std::uint8_t> bytes) {
  AppendLeU32(out, ToU32Length(bytes.size()));
  out.insert(out.end(), bytes.begin(), bytes.end());
}

void AppendLengthPrefixedString(std::vector<std::uint8_t>& out, std::string_view text) {
  AppendLeU32(out, ToU32Length(text.size()));
  for (const char ch : text) {
    out.push_back(static_cast<std::uint8_t>(ch));
  }
}

void HashLeU32(Sha256Hasher& hasher, std::uint32_t value) noexcept {
  std::array<std::uint8_t, 4> buf{};
  WriteLe32(buf.data(), value);
  hasher.Update(buf);
}

void HashLeU64(Sha256Hasher& hasher, std::uint64_t value) noexcept {
  std::array<std::uint8_t, 8> buf{};
  WriteLe64(buf.data(), value);
  hasher.Update(buf);
}

}  // namespace

Sha256Hasher::Sha256Hasher() noexcept {
  Reset();
}

void Sha256Hasher::Reset() noexcept {
  state_ = kSha256InitialState;
  block_.fill(0U);
  block_len_ = 0U;
  total_bytes_ = 0ULL;
}

void Sha256Hasher::Update(std::span<const std::uint8_t> data) noexcept {
  if (data.empty()) {
    return;
  }
  total_bytes_ += static_cast<std::uint64_t>(data.size());

  std::size_t offset = 0U;
  if (block_len_ > 0U) {
    const std::size_t space = 64U - block_len_;
    const std::size_t to_copy = std::min(space, data.size());
    std::memcpy(block_.data() + block_len_, data.data(), to_copy);
    block_len_ += to_copy;
    offset += to_copy;
    if (block_len_ == 64U) {
      Sha256Compress(state_, block_.data());
      block_len_ = 0U;
    }
  }

  while (data.size() - offset >= 64U) {
    Sha256Compress(state_, data.data() + offset);
    offset += 64U;
  }

  const std::size_t remaining = data.size() - offset;
  if (remaining > 0U) {
    std::memcpy(block_.data(), data.data() + offset, remaining);
    block_len_ = remaining;
  }
}

void Sha256Hasher::UpdateByte(std::uint8_t byte) noexcept {
  total_bytes_ += 1ULL;
  block_[block_len_++] = byte;
  if (block_len_ == 64U) {
    Sha256Compress(state_, block_.data());
    block_len_ = 0U;
  }
}

Digest256 Sha256Hasher::Finalize() noexcept {
  // FIPS 180-4 bit length modulo 2^64; unsigned shift is well-defined for all total_bytes_.
  const std::uint64_t bit_len = total_bytes_ << 3U;

  block_[block_len_++] = 0x80U;
  if (block_len_ > 56U) {
    std::fill(block_.begin() + static_cast<std::ptrdiff_t>(block_len_), block_.end(),
              static_cast<std::uint8_t>(0U));
    Sha256Compress(state_, block_.data());
    block_len_ = 0U;
  }
  std::fill(block_.begin() + static_cast<std::ptrdiff_t>(block_len_), block_.begin() + 56,
            static_cast<std::uint8_t>(0U));
  WriteBe64(block_.data() + 56U, bit_len);
  Sha256Compress(state_, block_.data());

  Digest256 out{};
  for (std::size_t i = 0U; i < 8U; ++i) {
    WriteBe32(out.data() + (i * 4U), state_[i]);
  }
  Reset();
  return out;
}

Digest256 Sha256(std::span<const std::uint8_t> data) noexcept {
  Sha256Hasher hasher;
  hasher.Update(data);
  return hasher.Finalize();
}

bool DigestEqual(const Digest256& a, const Digest256& b) noexcept {
  std::uint8_t diff = 0U;
  for (std::size_t i = 0U; i < a.size(); ++i) {
    diff = static_cast<std::uint8_t>(diff | static_cast<std::uint8_t>(a[i] ^ b[i]));
  }
  return diff == 0U;
}

std::string DigestToHex(const Digest256& digest) {
  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(64U);
  for (const std::uint8_t byte : digest) {
    out.push_back(kHexDigits[(byte >> 4U) & 0x0FU]);
    out.push_back(kHexDigits[byte & 0x0FU]);
  }
  return out;
}

bool HexToDigest(std::string_view hex, Digest256& out) noexcept {
  if (hex.size() != 64U) {
    return false;
  }
  Digest256 parsed{};
  for (std::size_t i = 0U; i < 32U; ++i) {
    std::uint8_t hi = 0U;
    std::uint8_t lo = 0U;
    if (!ParseLowerHexNibble(hex[i * 2U], hi) || !ParseLowerHexNibble(hex[(i * 2U) + 1U], lo)) {
      return false;
    }
    parsed[i] = static_cast<std::uint8_t>((hi << 4U) | lo);
  }
  out = parsed;
  return true;
}

Digest256 HashEmptyRoot() noexcept {
  Sha256Hasher hasher;
  hasher.UpdateByte(kDomainEmptyRoot);
  return hasher.Finalize();
}

Digest256 HashLeaf(std::span<const std::uint8_t> canonical_leaf_bytes) noexcept {
  Sha256Hasher hasher;
  hasher.UpdateByte(kDomainLeaf);
  hasher.Update(canonical_leaf_bytes);
  return hasher.Finalize();
}

Digest256 HashNode(const Digest256& left, const Digest256& right) noexcept {
  Sha256Hasher hasher;
  hasher.UpdateByte(kDomainNode);
  hasher.Update(left);
  hasher.Update(right);
  return hasher.Finalize();
}

Digest256 HashChunk(std::span<const std::uint8_t> payload) noexcept {
  Sha256Hasher hasher;
  hasher.UpdateByte(kDomainChunk);
  hasher.Update(payload);
  return hasher.Finalize();
}

Digest256 HashCandidateSet(std::span<const std::size_t> sorted_indices) noexcept {
  Sha256Hasher hasher;
  hasher.UpdateByte(kDomainCandidateSet);
  HashLeU64(hasher, static_cast<std::uint64_t>(sorted_indices.size()));
  for (const std::size_t idx : sorted_indices) {
    HashLeU64(hasher, static_cast<std::uint64_t>(idx));
  }
  return hasher.Finalize();
}

void EncodeCanonicalEventLeaf(const CpgEvent& event, std::vector<std::uint8_t>& out) {
  const std::uint32_t dep_count = ToU32Length(event.causal_deps.size());
  const std::uint32_t clock_len = ToU32Length(event.clock_bytes.size());
  const std::uint32_t op_len = ToU32Length(event.op_descriptor.size());
  const std::uint32_t input_len = ToU32Length(event.input_bytes.size());
  const std::uint32_t output_len = ToU32Length(event.output_bytes.size());
  const std::uint32_t snapshot_len = ToU32Length(event.state_snapshot_bytes.size());

  std::size_t deps_bytes = 0U;
  std::size_t total_bytes = 29U + 24U;  // fixed header + 6 uint32 length prefixes
  if (event.gap.has_value()) {
    if (!CheckedAddSize(total_bytes, 25U, total_bytes)) {
      throw std::length_error("canonical event leaf size overflow");
    }
  }
  if (!CheckedMulSize(event.causal_deps.size(), 8U, deps_bytes) ||
      !CheckedAddSize(total_bytes, deps_bytes, total_bytes) ||
      !CheckedAddSize(total_bytes, static_cast<std::size_t>(clock_len), total_bytes) ||
      !CheckedAddSize(total_bytes, static_cast<std::size_t>(op_len), total_bytes) ||
      !CheckedAddSize(total_bytes, static_cast<std::size_t>(input_len), total_bytes) ||
      !CheckedAddSize(total_bytes, static_cast<std::size_t>(output_len), total_bytes) ||
      !CheckedAddSize(total_bytes, static_cast<std::size_t>(snapshot_len), total_bytes)) {
    throw std::length_error("canonical event leaf size overflow");
  }

  out.clear();
  out.reserve(total_bytes);

  AppendLeU8(out, kCanonicalEventLeafVersion);
  AppendLeU64(out, event.event_id);
  AppendLeU64(out, event.actor_id);
  AppendLeU64(out, event.seq_in_actor);
  AppendLeU8(out, static_cast<std::uint8_t>(event.kind));
  AppendLeU8(out, event.event_flags);
  AppendLeU8(out, static_cast<std::uint8_t>(event.clock_tag));
  AppendLeU8(out, event.gap.has_value() ? 1U : 0U);
  if (event.gap.has_value()) {
    AppendLeU64(out, event.gap->dropped_count);
    AppendLeU64(out, event.gap->first_dropped_seq);
    AppendLeU64(out, event.gap->last_dropped_seq);
    AppendLeU8(out, static_cast<std::uint8_t>(event.gap->drop_reason));
  }
  AppendLeU32(out, dep_count);
  for (const EventId dep_id : event.causal_deps) {
    AppendLeU64(out, dep_id);
  }
  AppendLengthPrefixedBytes(out, event.clock_bytes);
  AppendLengthPrefixedString(out, event.op_descriptor);
  AppendLengthPrefixedBytes(out, event.input_bytes);
  AppendLengthPrefixedBytes(out, event.output_bytes);
  AppendLengthPrefixedBytes(out, event.state_snapshot_bytes);
}

Digest256 ComputeEventDigest(const CpgEvent& event) {
  std::vector<std::uint8_t> encoded;
  EncodeCanonicalEventLeaf(event, encoded);
  return HashLeaf(encoded);
}

HashChain::HashChain(std::string_view domain, std::span<const std::uint8_t> init_bytes) {
  const std::uint32_t domain_len = ToU32Length(domain.size());
  const std::uint32_t init_len = ToU32Length(init_bytes.size());

  Sha256Hasher hasher;
  hasher.UpdateByte(kDomainChainInit);
  HashLeU32(hasher, domain_len);
  for (const char ch : domain) {
    hasher.UpdateByte(static_cast<std::uint8_t>(ch));
  }
  HashLeU32(hasher, init_len);
  hasher.Update(init_bytes);
  current_ = hasher.Finalize();
  count_ = 0ULL;
}

void HashChain::AppendLeafBytes(std::span<const std::uint8_t> canonical_leaf_bytes) noexcept {
  AppendLeafDigest(HashLeaf(canonical_leaf_bytes));
}

void HashChain::AppendLeafDigest(const Digest256& leaf_digest) noexcept {
  Sha256Hasher hasher;
  hasher.UpdateByte(kDomainChainStep);
  hasher.Update(current_);
  hasher.Update(leaf_digest);
  current_ = hasher.Finalize();
  ++count_;
}

void HashChain::AppendEvent(const CpgEvent& event) {
  AppendLeafDigest(ComputeEventDigest(event));
}

void MerkleBuilder::Reset() noexcept {
  stack_.clear();
  leaf_count_ = 0ULL;
}

void MerkleBuilder::PushLeafBytes(std::span<const std::uint8_t> canonical_leaf_bytes) {
  PushLeafDigest(HashLeaf(canonical_leaf_bytes));
}

void MerkleBuilder::PushLeafDigest(const Digest256& leaf_digest) {
  stack_.push_back(Entry{leaf_digest, 0U});
  while (stack_.size() >= 2U) {
    const std::size_t n = stack_.size();
    if (stack_[n - 2U].level != stack_[n - 1U].level) {
      break;
    }
    const Digest256 merged = HashNode(stack_[n - 2U].digest, stack_[n - 1U].digest);
    const std::uint32_t next_level = stack_[n - 2U].level + 1U;
    stack_.pop_back();
    stack_.back() = Entry{merged, next_level};
  }
  ++leaf_count_;
}

void MerkleBuilder::PushEvent(const CpgEvent& event) {
  PushLeafDigest(ComputeEventDigest(event));
}

Digest256 MerkleBuilder::FinalizeRoot() const noexcept {
  if (stack_.empty()) {
    return HashEmptyRoot();
  }
  Digest256 acc = stack_.back().digest;
  for (std::size_t i = stack_.size() - 1U; i > 0U; --i) {
    acc = HashNode(stack_[i - 1U].digest, acc);
  }
  return acc;
}

Verdict MerkleTree::BuildFromLeafDigests(std::span<const Digest256> leaf_digests, MerkleTree& out,
                                         Diagnostic& error, const MerkleLimits& limits) {
  if (leaf_digests.size() > limits.max_leaves) {
    return SetError(Verdict::kResourceExhaustion, error, "max_leaves_exceeded",
                    "leaf digest count exceeds limits.max_leaves");
  }

  MerkleTree built;
  if (leaf_digests.empty()) {
    built.root_ = HashEmptyRoot();
    built.leaf_count_ = 0ULL;
    out = std::move(built);
    return Verdict::kClean;
  }

  built.levels_.emplace_back(leaf_digests.begin(), leaf_digests.end());
  while (built.levels_.back().size() > 1U) {
    const std::vector<Digest256>& prev = built.levels_.back();
    std::vector<Digest256> next;
    next.reserve((prev.size() / 2U) + (prev.size() & 1U));
    for (std::size_t i = 0U; i < prev.size(); i += 2U) {
      if (i + 1U < prev.size()) {
        next.push_back(HashNode(prev[i], prev[i + 1U]));
      } else {
        // RFC 6962 odd-node promotion: never duplicate an unpaired node.
        next.push_back(prev[i]);
      }
    }
    built.levels_.push_back(std::move(next));
  }

  built.root_ = built.levels_.back()[0];
  built.leaf_count_ = static_cast<std::uint64_t>(leaf_digests.size());
  out = std::move(built);
  return Verdict::kClean;
}

Verdict MerkleTree::BuildFromEvents(std::span<const CpgEvent> events, MerkleTree& out,
                                    Diagnostic& error, const MerkleLimits& limits) {
  if (events.size() > limits.max_leaves) {
    return SetError(Verdict::kResourceExhaustion, error, "max_leaves_exceeded",
                    "event count exceeds limits.max_leaves");
  }

  std::vector<Digest256> leaves;
  leaves.reserve(events.size());
  std::vector<std::uint8_t> scratch;
  for (const CpgEvent& event : events) {
    EncodeCanonicalEventLeaf(event, scratch);
    leaves.push_back(HashLeaf(scratch));
  }
  return BuildFromLeafDigests(leaves, out, error, limits);
}

std::size_t MerkleTree::LevelSize(std::size_t level) const noexcept {
  if (level >= levels_.size()) {
    return 0U;
  }
  return levels_[level].size();
}

const Digest256& MerkleTree::NodeAt(std::size_t level, std::size_t index) const {
  if (level >= levels_.size() || index >= levels_[level].size()) {
    throw std::out_of_range("MerkleTree::NodeAt index out of range");
  }
  return levels_[level][index];
}

const Digest256& MerkleTree::LeafDigest(std::uint64_t index) const {
  if (levels_.empty() || index >= leaf_count_) {
    throw std::out_of_range("MerkleTree::LeafDigest index out of range");
  }
  return levels_[0][static_cast<std::size_t>(index)];
}

Verdict MerkleTree::BuildInclusionProof(std::uint64_t leaf_index, MerkleInclusionProof& out,
                                        Diagnostic& error) const {
  if (leaf_count_ == 0ULL) {
    return SetError(Verdict::kInvalidHistory, error, "empty_merkle_tree",
                    "cannot build inclusion proof for an empty tree");
  }
  if (leaf_index >= leaf_count_) {
    return SetError(Verdict::kInvalidHistory, error, "leaf_index_out_of_range",
                    "leaf_index exceeds tree leaf_count");
  }

  MerkleInclusionProof proof;
  proof.leaf_index = leaf_index;
  proof.leaf_count = leaf_count_;
  proof.siblings.reserve(levels_.size() > 0U ? (levels_.size() - 1U) : 0U);

  std::size_t idx = static_cast<std::size_t>(leaf_index);
  for (std::size_t level = 0U; level + 1U < levels_.size(); ++level) {
    const std::vector<Digest256>& row = levels_[level];
    const std::size_t sz = row.size();
    if ((idx & 1U) == 1U) {
      proof.siblings.push_back(row[idx - 1U]);
    } else if (idx + 1U < sz) {
      proof.siblings.push_back(row[idx + 1U]);
    }
    idx >>= 1U;
  }

  out = std::move(proof);
  return Verdict::kClean;
}

bool MerkleTree::VerifyInclusionProof(const Digest256& expected_root,
                                      std::span<const std::uint8_t> canonical_leaf_bytes,
                                      const MerkleInclusionProof& proof) noexcept {
  return VerifyInclusionProofDigest(expected_root, HashLeaf(canonical_leaf_bytes), proof);
}

bool MerkleTree::VerifyInclusionProofDigest(const Digest256& expected_root,
                                            const Digest256& leaf_digest,
                                            const MerkleInclusionProof& proof) noexcept {
  if (proof.leaf_count == 0ULL || proof.leaf_index >= proof.leaf_count) {
    return false;
  }

  std::uint64_t idx = proof.leaf_index;
  std::uint64_t sz = proof.leaf_count;
  std::size_t sib_pos = 0U;
  Digest256 acc = leaf_digest;

  while (sz > 1ULL) {
    if ((idx & 1ULL) == 1ULL) {
      if (sib_pos >= proof.siblings.size()) {
        return false;
      }
      acc = HashNode(proof.siblings[sib_pos++], acc);
    } else if (idx + 1ULL < sz) {
      if (sib_pos >= proof.siblings.size()) {
        return false;
      }
      acc = HashNode(acc, proof.siblings[sib_pos++]);
    }
    idx >>= 1ULL;
    sz = (sz >> 1ULL) + (sz & 1ULL);
  }

  if (sib_pos != proof.siblings.size()) {
    return false;
  }
  return DigestEqual(acc, expected_root);
}

MerkleDiffResult MerkleTree::Diff(const MerkleTree& baseline, const MerkleTree& candidate,
                                  const MerkleDiffOptions& options) {
  struct DiffFrame {
    std::size_t level = 0U;
    std::size_t index = 0U;
  };

  MerkleDiffResult result;
  const std::uint64_t n1 = baseline.LeafCount();
  const std::uint64_t n2 = candidate.LeafCount();
  const std::uint64_t aligned = std::min(n1, n2);
  const std::uint64_t max_n = std::max(n1, n2);

  if (n1 == n2 && n1 > 0ULL) {
    ++result.node_comparisons;
    if (DigestEqual(baseline.root_, candidate.root_)) {
      ++result.subtrees_pruned;
      result.identical = true;
      return result;
    }
  }

  bool any_diff = false;
  auto append_range = [&](std::uint64_t start, std::uint64_t count) -> bool {
    if (count == 0ULL) {
      return true;
    }
    any_diff = true;
    if (!result.ranges.empty()) {
      LeafDiffRange& last = result.ranges.back();
      if (last.start + last.count == start) {
        last.count += count;
        return true;
      }
    }
    if (result.ranges.size() >= options.max_diff_ranges) {
      result.truncated = true;
      return false;
    }
    result.ranges.push_back(LeafDiffRange{start, count});
    return true;
  };

  // Decompose [0, aligned) into <= popcount(aligned) maximal aligned power-of-2 subtrees.
  std::vector<DiffFrame> roots;
  std::uint64_t pos = 0ULL;
  while (pos < aligned) {
    const std::uint64_t rem = aligned - pos;
    const std::size_t rem_max_level = static_cast<std::size_t>(std::bit_width(rem) - 1);
    const std::size_t align_max_level =
        (pos == 0ULL) ? rem_max_level : static_cast<std::size_t>(std::countr_zero(pos));
    const std::size_t level = std::min(rem_max_level, align_max_level);
    const std::uint64_t span = 1ULL << level;
    const std::size_t index = static_cast<std::size_t>(pos >> level);
    roots.push_back(DiffFrame{level, index});
    pos += span;
  }

  // Push in reverse order so DFS pops ascending leaf intervals first.
  std::vector<DiffFrame> stack(roots.rbegin(), roots.rend());
  while (!stack.empty()) {
    const DiffFrame frame = stack.back();
    stack.pop_back();

    ++result.node_comparisons;
    if (DigestEqual(baseline.levels_[frame.level][frame.index],
                    candidate.levels_[frame.level][frame.index])) {
      ++result.subtrees_pruned;
      continue;
    }
    if (frame.level == 0U) {
      if (!append_range(static_cast<std::uint64_t>(frame.index), 1ULL)) {
        break;
      }
      continue;
    }
    const std::size_t child_level = frame.level - 1U;
    const std::size_t left_child = frame.index * 2U;
    const std::size_t right_child = left_child + 1U;
    stack.push_back(DiffFrame{child_level, right_child});
    stack.push_back(DiffFrame{child_level, left_child});
  }

  if (n1 != n2) {
    any_diff = true;
    if (!result.truncated) {
      append_range(aligned, max_n - aligned);
    }
  }

  result.identical = (n1 == n2 && !any_diff && !result.truncated);
  return result;
}

std::size_t ChunkStore::DigestHash::operator()(const Digest256& d) const noexcept {
  std::uint64_t h = 0ULL;
  std::memcpy(&h, d.data(), sizeof(h));
  return static_cast<std::size_t>(h);
}

ChunkStore::ChunkStore(const ChunkStoreLimits& limits) : limits_(limits) {}

Verdict ChunkStore::Put(std::span<const std::uint8_t> bytes, Digest256& out_digest,
                        Diagnostic& error) {
  if (bytes.size() > limits_.max_chunk_bytes) {
    return SetError(Verdict::kResourceExhaustion, error, "max_chunk_bytes_exceeded",
                    "chunk size exceeds limits.max_chunk_bytes");
  }

  const Digest256 digest = HashChunk(bytes);
  const std::uint64_t byte_len = static_cast<std::uint64_t>(bytes.size());

  auto it = entries_.find(digest);
  if (it != entries_.end()) {
    const std::vector<std::uint8_t>& existing = it->second.data;
    const bool equal =
        existing.size() == bytes.size() &&
        (bytes.empty() || std::memcmp(existing.data(), bytes.data(), bytes.size()) == 0);
    if (!equal) {
      return SetError(Verdict::kInternalError, error, "sha256_collision_detected",
                      "SHA-256 digest collision detected with differing chunk bytes");
    }
    if (it->second.ref_count == std::numeric_limits<std::uint64_t>::max() ||
        total_refs_ == std::numeric_limits<std::uint64_t>::max() ||
        logical_bytes_ > std::numeric_limits<std::uint64_t>::max() - byte_len) {
      return SetError(Verdict::kResourceExhaustion, error, "chunk_store_counter_overflow",
                      "chunk store reference or byte counter overflow");
    }
    ++it->second.ref_count;
    ++total_refs_;
    logical_bytes_ += byte_len;
    out_digest = digest;
    return Verdict::kClean;
  }

  if (entries_.size() >= limits_.max_chunks) {
    return SetError(Verdict::kResourceExhaustion, error, "max_chunks_exceeded",
                    "unique chunk count exceeds limits.max_chunks");
  }
  const std::uint64_t max_total = static_cast<std::uint64_t>(limits_.max_total_bytes);
  if (byte_len > max_total || unique_bytes_ > max_total - byte_len) {
    return SetError(Verdict::kResourceExhaustion, error, "max_total_bytes_exceeded",
                    "unique chunk bytes exceed limits.max_total_bytes");
  }
  if (total_refs_ == std::numeric_limits<std::uint64_t>::max() ||
      logical_bytes_ > std::numeric_limits<std::uint64_t>::max() - byte_len) {
    return SetError(Verdict::kResourceExhaustion, error, "chunk_store_counter_overflow",
                    "chunk store reference or byte counter overflow");
  }

  Entry entry;
  entry.data.assign(bytes.begin(), bytes.end());
  entry.ref_count = 1ULL;
  entries_.emplace(digest, std::move(entry));
  unique_bytes_ += byte_len;
  ++total_refs_;
  logical_bytes_ += byte_len;
  out_digest = digest;
  return Verdict::kClean;
}

Verdict ChunkStore::Get(const Digest256& digest, std::vector<std::uint8_t>& out_bytes,
                        Diagnostic& error, bool verify_integrity) const {
  std::span<const std::uint8_t> view;
  const Verdict v = GetView(digest, view, error, verify_integrity);
  if (v != Verdict::kClean) {
    return v;
  }
  out_bytes.assign(view.begin(), view.end());
  return Verdict::kClean;
}

Verdict ChunkStore::GetView(const Digest256& digest, std::span<const std::uint8_t>& out_view,
                            Diagnostic& error, bool verify_integrity) const {
  auto it = entries_.find(digest);
  if (it == entries_.end()) {
    return SetError(Verdict::kMalformedInput, error, "chunk_not_found",
                    "requested chunk digest is not present in ChunkStore");
  }
  const std::span<const std::uint8_t> view(it->second.data);
  if (verify_integrity && !DigestEqual(HashChunk(view), digest)) {
    return SetError(Verdict::kMalformedInput, error, "chunk_digest_mismatch",
                    "chunk payload failed domain-0x05 SHA-256 verification");
  }
  out_view = view;
  return Verdict::kClean;
}

bool ChunkStore::Release(const Digest256& digest) noexcept {
  auto it = entries_.find(digest);
  if (it == entries_.end()) {
    return false;
  }
  const std::uint64_t byte_len = static_cast<std::uint64_t>(it->second.data.size());
  if (total_refs_ > 0ULL) {
    --total_refs_;
  }
  logical_bytes_ -= std::min(logical_bytes_, byte_len);

  if (it->second.ref_count > 1ULL) {
    --it->second.ref_count;
  } else {
    unique_bytes_ -= std::min(unique_bytes_, byte_len);
    entries_.erase(it);
  }
  return true;
}

bool ChunkStore::Contains(const Digest256& digest) const noexcept {
  return entries_.find(digest) != entries_.end();
}

void ChunkStore::Clear() noexcept {
  entries_.clear();
  unique_bytes_ = 0ULL;
  total_refs_ = 0ULL;
  logical_bytes_ = 0ULL;
}

std::vector<Digest256> ChunkStore::SortedDigests() const {
  std::vector<Digest256> out;
  out.reserve(entries_.size());
  for (const auto& [digest, entry] : entries_) {
    (void)entry;
    out.push_back(digest);
  }
  std::sort(out.begin(), out.end());
  return out;
}

ChunkStoreStats ChunkStore::Stats() const noexcept {
  ChunkStoreStats stats;
  stats.unique_chunks = static_cast<std::uint64_t>(entries_.size());
  stats.unique_bytes = unique_bytes_;
  stats.total_refs = total_refs_;
  stats.logical_bytes = logical_bytes_;
  return stats;
}

}  // namespace replayfold
