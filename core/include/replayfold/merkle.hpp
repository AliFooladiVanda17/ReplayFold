/**
 * @file merkle.hpp
 * @brief Zero-dependency FIPS 180-4 SHA-256, domain-separated RFC 6962 Merkle trees, and
 * `ChunkStore`.
 *
 * Pure hash helpers are stateless and thread-safe. Mutable containers (`Sha256Hasher`, `HashChain`,
 * `MerkleBuilder`, `ChunkStore`) require external synchronization for concurrent mutation.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace replayfold {

using Digest256 = std::array<std::uint8_t, 32>;

inline constexpr std::uint8_t kDomainLeaf = 0x00U;
inline constexpr std::uint8_t kDomainNode = 0x01U;
inline constexpr std::uint8_t kDomainChainInit = 0x02U;
inline constexpr std::uint8_t kDomainChainStep = 0x03U;
inline constexpr std::uint8_t kDomainEmptyRoot = 0x04U;
inline constexpr std::uint8_t kDomainChunk = 0x05U;
inline constexpr std::uint8_t kDomainCandidateSet = 0x06U;

inline constexpr std::uint16_t kRftfHashSha256 = 1U;

// Pure portable FIPS 180-4 SHA-256 (zero external dependencies).
class Sha256Hasher {
public:
  Sha256Hasher() noexcept;

  void Reset() noexcept;
  void Update(std::span<const std::uint8_t> data) noexcept;
  void UpdateByte(std::uint8_t byte) noexcept;
  Digest256 Finalize() noexcept;

private:
  std::array<std::uint32_t, 8> state_{};
  std::array<std::uint8_t, 64> block_{};
  std::size_t block_len_ = 0U;
  std::uint64_t total_bytes_ = 0ULL;
};

Digest256 Sha256(std::span<const std::uint8_t> data) noexcept;
bool DigestEqual(const Digest256& a, const Digest256& b) noexcept;
std::string DigestToHex(const Digest256& digest);
bool HexToDigest(std::string_view hex, Digest256& out) noexcept;

// Domain-separated RFC 6962 / commitment hash functions.
Digest256 HashEmptyRoot() noexcept;
Digest256 HashLeaf(std::span<const std::uint8_t> canonical_leaf_bytes) noexcept;
Digest256 HashNode(const Digest256& left, const Digest256& right) noexcept;
Digest256 HashChunk(std::span<const std::uint8_t> payload) noexcept;
Digest256 HashCandidateSet(std::span<const std::size_t> sorted_indices) noexcept;

// Injective canonical little-endian serialization preserving every CpgEvent field
// verbatim (including raw invalid values).
void EncodeCanonicalEventLeaf(const CpgEvent& event, std::vector<std::uint8_t>& out);
Digest256 ComputeEventDigest(const CpgEvent& event);

// Sequential tamper-evident hash chain over leaf digests.
class HashChain {
public:
  HashChain(std::string_view domain, std::span<const std::uint8_t> init_bytes = {});

  void AppendLeafBytes(std::span<const std::uint8_t> canonical_leaf_bytes) noexcept;
  void AppendLeafDigest(const Digest256& leaf_digest) noexcept;
  void AppendEvent(const CpgEvent& event);

  const Digest256& Current() const noexcept {
    return current_;
  }
  std::uint64_t Count() const noexcept {
    return count_;
  }

private:
  Digest256 current_{};
  std::uint64_t count_ = 0ULL;
};

// Streaming O(log N)-memory RFC 6962 Merkle root builder (odd-node promotion,
// never duplicates unpaired leaves). Produces the exact same root as MerkleTree.
class MerkleBuilder {
public:
  MerkleBuilder() = default;

  void Reset() noexcept;
  void PushLeafBytes(std::span<const std::uint8_t> canonical_leaf_bytes);
  void PushLeafDigest(const Digest256& leaf_digest);
  void PushEvent(const CpgEvent& event);

  Digest256 FinalizeRoot() const noexcept;
  std::uint64_t LeafCount() const noexcept {
    return leaf_count_;
  }

private:
  struct Entry {
    Digest256 digest{};
    std::uint32_t level = 0U;
  };
  std::vector<Entry> stack_;
  std::uint64_t leaf_count_ = 0ULL;
};

struct MerkleLimits {
  std::size_t max_leaves = 1000000U;
};

struct MerkleInclusionProof {
  std::uint64_t leaf_index = 0ULL;
  std::uint64_t leaf_count = 0ULL;
  std::vector<Digest256> siblings;
};

struct LeafDiffRange {
  std::uint64_t start = 0ULL;
  std::uint64_t count = 0ULL;

  bool operator==(const LeafDiffRange&) const noexcept = default;
};

struct MerkleDiffOptions {
  std::size_t max_diff_ranges = 65536U;
};

struct MerkleDiffResult {
  std::vector<LeafDiffRange> ranges;
  std::uint64_t node_comparisons = 0ULL;
  std::uint64_t subtrees_pruned = 0ULL;
  bool identical = true;
  bool truncated = false;
};

// Persisted flat-level RFC 6962 Merkle tree supporting O(log N) inclusion proofs
// and O(k log N) subtree-pruning diffs against another MerkleTree.
class MerkleTree {
public:
  MerkleTree() = default;

  static Verdict BuildFromLeafDigests(std::span<const Digest256> leaf_digests, MerkleTree& out,
                                      Diagnostic& error, const MerkleLimits& limits = {});
  static Verdict BuildFromEvents(std::span<const CpgEvent> events, MerkleTree& out,
                                 Diagnostic& error, const MerkleLimits& limits = {});

  const Digest256& Root() const noexcept {
    return root_;
  }
  std::uint64_t LeafCount() const noexcept {
    return leaf_count_;
  }
  std::size_t LevelCount() const noexcept {
    return levels_.size();
  }
  std::size_t LevelSize(std::size_t level) const noexcept;
  const Digest256& NodeAt(std::size_t level, std::size_t index) const;
  const Digest256& LeafDigest(std::uint64_t index) const;

  Verdict BuildInclusionProof(std::uint64_t leaf_index, MerkleInclusionProof& out,
                              Diagnostic& error) const;

  // Note: RFC 6962 MTH roots do not commit leaf_count. Callers verifying untrusted proofs MUST
  // externally enforce proof.leaf_count == expected_leaf_count.
  static bool VerifyInclusionProof(const Digest256& expected_root,
                                   std::span<const std::uint8_t> canonical_leaf_bytes,
                                   const MerkleInclusionProof& proof) noexcept;
  static bool VerifyInclusionProofDigest(const Digest256& expected_root,
                                         const Digest256& leaf_digest,
                                         const MerkleInclusionProof& proof) noexcept;

  static MerkleDiffResult Diff(const MerkleTree& baseline, const MerkleTree& candidate,
                               const MerkleDiffOptions& options = {});

private:
  Digest256 root_{};
  std::uint64_t leaf_count_ = 0ULL;
  std::vector<std::vector<Digest256>> levels_;
};

struct ChunkStoreLimits {
  std::size_t max_chunks = 262144U;
  std::size_t max_total_bytes = 256ULL * 1024ULL * 1024ULL;
  std::size_t max_chunk_bytes = 16ULL * 1024ULL * 1024ULL;
};

struct ChunkStoreStats {
  std::uint64_t unique_chunks = 0ULL;
  std::uint64_t unique_bytes = 0ULL;
  std::uint64_t total_refs = 0ULL;
  std::uint64_t logical_bytes = 0ULL;
};

/**
 * @brief Bounded content-addressed chunk deduplication store keyed by domain-0x05 SHA-256.
 *
 * `GetView` borrows internal storage and is invalidated by mutating calls (`Put`, `Release`,
 * `Clear`).
 */
class ChunkStore {
public:
  explicit ChunkStore(const ChunkStoreLimits& limits = {});

  Verdict Put(std::span<const std::uint8_t> bytes, Digest256& out_digest, Diagnostic& error);
  Verdict Get(const Digest256& digest, std::vector<std::uint8_t>& out_bytes, Diagnostic& error,
              bool verify_integrity = true) const;
  Verdict GetView(const Digest256& digest, std::span<const std::uint8_t>& out_view,
                  Diagnostic& error, bool verify_integrity = true) const;
  bool Release(const Digest256& digest) noexcept;
  bool Contains(const Digest256& digest) const noexcept;
  void Clear() noexcept;

  /** @brief Returns all stored chunk digests in ascending lexicographic order for deterministic
   * RFTF export. */
  std::vector<Digest256> SortedDigests() const;
  ChunkStoreStats Stats() const noexcept;
  const ChunkStoreLimits& Limits() const noexcept {
    return limits_;
  }

private:
  struct DigestHash {
    std::size_t operator()(const Digest256& d) const noexcept;
  };
  struct Entry {
    std::vector<std::uint8_t> data;
    std::uint64_t ref_count = 0ULL;
  };

  ChunkStoreLimits limits_{};
  std::unordered_map<Digest256, Entry, DigestHash> entries_;
  std::uint64_t unique_bytes_ = 0ULL;
  std::uint64_t total_refs_ = 0ULL;
  std::uint64_t logical_bytes_ = 0ULL;
};

}  // namespace replayfold
