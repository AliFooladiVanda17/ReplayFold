#include "test_harness.hpp"

#include "replayfold/causal_clock.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/merkle.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::ChunkStore;
using replayfold::ChunkStoreLimits;
using replayfold::ChunkStoreStats;
using replayfold::ClockTag;
using replayfold::ComputeEventDigest;
using replayfold::CpgEvent;
using replayfold::CpgEventKind;
using replayfold::CpgGapMetadata;
using replayfold::Diagnostic;
using replayfold::Digest256;
using replayfold::DigestEqual;
using replayfold::DigestToHex;
using replayfold::DropReason;
using replayfold::EncodeCanonicalEventLeaf;
using replayfold::HashCandidateSet;
using replayfold::HashChain;
using replayfold::HashChunk;
using replayfold::HashEmptyRoot;
using replayfold::HashLeaf;
using replayfold::HashNode;
using replayfold::HexToDigest;
using replayfold::kDomainCandidateSet;
using replayfold::kDomainChainInit;
using replayfold::kDomainChainStep;
using replayfold::kDomainChunk;
using replayfold::kDomainEmptyRoot;
using replayfold::kDomainLeaf;
using replayfold::kDomainNode;
using replayfold::LeafDiffRange;
using replayfold::MerkleBuilder;
using replayfold::MerkleDiffOptions;
using replayfold::MerkleDiffResult;
using replayfold::MerkleInclusionProof;
using replayfold::MerkleLimits;
using replayfold::MerkleTree;
using replayfold::Sha256;
using replayfold::Sha256Hasher;
using replayfold::ToString;
using replayfold::Verdict;

void CheckVerdictEq(Verdict actual, Verdict expected, const char* file, int line,
                    const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_VERDICT_EQ failed", detail.str());
}

#define CHECK_VERDICT_EQ(actual, expected) \
  CheckVerdictEq((actual), (expected), __FILE__, __LINE__, #actual)

std::vector<std::uint8_t> ToBytes(std::string_view text) {
  std::vector<std::uint8_t> out;
  out.reserve(text.size());
  for (char c : text) {
    out.push_back(static_cast<std::uint8_t>(c));
  }
  return out;
}

void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
  out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
}

void AppendLe64(std::vector<std::uint8_t>& out, std::uint64_t v) {
  for (unsigned shift = 0U; shift < 64U; shift += 8U) {
    out.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFU));
  }
}

[[maybe_unused]] Digest256 MustHex(std::string_view hex) {
  Digest256 d{};
  CHECK_TRUE(HexToDigest(hex, d));
  return d;
}

CpgEvent MakeBaseEvent(std::uint64_t event_id, std::uint64_t actor_id, std::uint64_t seq) {
  CpgEvent ev;
  ev.event_id = event_id;
  ev.actor_id = actor_id;
  ev.seq_in_actor = seq;
  ev.kind = CpgEventKind::kOp;
  ev.event_flags = 0U;
  ev.clock_tag = ClockTag::kNone;
  ev.op_descriptor = "op";
  return ev;
}

CpgGapMetadata MakeGap(std::uint64_t dropped, std::uint64_t first_seq, std::uint64_t last_seq,
                       DropReason reason) {
  CpgGapMetadata g;
  g.dropped_count = dropped;
  g.first_dropped_seq = first_seq;
  g.last_dropped_seq = last_seq;
  g.drop_reason = reason;
  return g;
}

MerkleDiffOptions MakeDiffOptions(std::size_t max_ranges) {
  MerkleDiffOptions opts;
  opts.max_diff_ranges = max_ranges;
  return opts;
}

MerkleLimits MakeMerkleLimits(std::size_t max_leaves) {
  MerkleLimits limits;
  limits.max_leaves = max_leaves;
  return limits;
}

ChunkStoreLimits MakeChunkLimits(std::size_t max_chunks, std::size_t max_total_bytes,
                                 std::size_t max_chunk_bytes) {
  ChunkStoreLimits limits;
  limits.max_chunks = max_chunks;
  limits.max_total_bytes = max_total_bytes;
  limits.max_chunk_bytes = max_chunk_bytes;
  return limits;
}

// Independent recursive RFC 6962 MTH over pre-hashed leaf digests.
std::size_t LargestPowerOfTwoLessThan(std::size_t n) {
  std::size_t k = 1U;
  while ((k << 1U) < n) {
    k <<= 1U;
  }
  return k;
}

Digest256 OracleRfc6962Root(std::span<const Digest256> leaf_digests) {
  if (leaf_digests.empty()) {
    return HashEmptyRoot();
  }
  if (leaf_digests.size() == 1U) {
    return leaf_digests[0];
  }
  const std::size_t k = LargestPowerOfTwoLessThan(leaf_digests.size());
  const Digest256 left = OracleRfc6962Root(leaf_digests.subspan(0U, k));
  const Digest256 right = OracleRfc6962Root(leaf_digests.subspan(k));
  return HashNode(left, right);
}

std::vector<Digest256> MakeSyntheticLeafDigests(std::size_t count) {
  std::vector<Digest256> leaves;
  leaves.reserve(count);
  for (std::size_t i = 0U; i < count; ++i) {
    std::vector<std::uint8_t> payload;
    AppendLe64(payload, static_cast<std::uint64_t>(i));
    payload.push_back(static_cast<std::uint8_t>(i * 37U + 11U));
    leaves.push_back(HashLeaf(payload));
  }
  return leaves;
}

// Independent canonical leaf encoding strictly from docs/FOLDING.md section 1.2.
std::vector<std::uint8_t> OracleEncodeCanonicalEventLeaf(const CpgEvent& ev) {
  std::vector<std::uint8_t> out;
  out.push_back(1U);  // version = 1
  AppendLe64(out, ev.event_id);
  AppendLe64(out, ev.actor_id);
  AppendLe64(out, ev.seq_in_actor);
  out.push_back(static_cast<std::uint8_t>(ev.kind));
  out.push_back(ev.event_flags);
  out.push_back(static_cast<std::uint8_t>(ev.clock_tag));
  if (ev.gap.has_value()) {
    out.push_back(1U);
    AppendLe64(out, ev.gap->dropped_count);
    AppendLe64(out, ev.gap->first_dropped_seq);
    AppendLe64(out, ev.gap->last_dropped_seq);
    out.push_back(static_cast<std::uint8_t>(ev.gap->drop_reason));
  } else {
    out.push_back(0U);
  }
  AppendLe32(out, static_cast<std::uint32_t>(ev.causal_deps.size()));
  for (std::uint64_t dep : ev.causal_deps) {
    AppendLe64(out, dep);
  }
  AppendLe32(out, static_cast<std::uint32_t>(ev.clock_bytes.size()));
  out.insert(out.end(), ev.clock_bytes.begin(), ev.clock_bytes.end());
  AppendLe32(out, static_cast<std::uint32_t>(ev.op_descriptor.size()));
  for (char c : ev.op_descriptor) {
    out.push_back(static_cast<std::uint8_t>(c));
  }
  AppendLe32(out, static_cast<std::uint32_t>(ev.input_bytes.size()));
  out.insert(out.end(), ev.input_bytes.begin(), ev.input_bytes.end());
  AppendLe32(out, static_cast<std::uint32_t>(ev.output_bytes.size()));
  out.insert(out.end(), ev.output_bytes.begin(), ev.output_bytes.end());
  AppendLe32(out, static_cast<std::uint32_t>(ev.state_snapshot_bytes.size()));
  out.insert(out.end(), ev.state_snapshot_bytes.begin(), ev.state_snapshot_bytes.end());
  return out;
}

void TestSha256FipsVectorsAndStreaming() {
  struct Vector {
    std::string_view label;
    std::vector<std::uint8_t> data;
    std::string_view expected_hex;
  };
  const std::vector<Vector> vectors = {
      {"empty", {}, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
      {"abc", ToBytes("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
      {"55a", std::vector<std::uint8_t>(55U, 'a'),
       "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318"},
      {"56a", std::vector<std::uint8_t>(56U, 'a'),
       "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a"},
      {"64a", std::vector<std::uint8_t>(64U, 'a'),
       "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb"},
      {"65a", std::vector<std::uint8_t>(65U, 'a'),
       "635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0"},
      {"448bit", ToBytes("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
       "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
  };

  for (const auto& vec : vectors) {
    const Digest256 digest = Sha256(vec.data);
    CHECK_EQ(DigestToHex(digest), std::string(vec.expected_hex));
  }

  // 1,000,000 x 'a' vector (FIPS 180-4 / SHA-256 long message test).
  {
    std::vector<std::uint8_t> chunk(1000U, 'a');
    Sha256Hasher hasher;
    for (int i = 0; i < 1000; ++i) {
      hasher.Update(chunk);
    }
    CHECK_EQ(DigestToHex(hasher.Finalize()),
             std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
  }

  // Incremental chunk-split invariance across odd chunk sizes + UpdateByte + Reset.
  std::vector<std::uint8_t> msg(321U, 0U);
  for (std::size_t i = 0U; i < msg.size(); ++i) {
    msg[i] = static_cast<std::uint8_t>((i * 53U + 17U) & 0xFFU);
  }
  const Digest256 one_shot = Sha256(msg);
  Sha256Hasher reused;
  const std::array<std::size_t, 10> step_sizes = {1U, 2U, 3U, 7U, 13U, 31U, 63U, 64U, 65U, 127U};
  for (std::size_t step : step_sizes) {
    reused.Reset();
    std::size_t offset = 0U;
    while (offset < msg.size()) {
      const std::size_t len = std::min(step, msg.size() - offset);
      reused.Update(std::span<const std::uint8_t>(msg.data() + offset, len));
      offset += len;
    }
    CHECK_TRUE(DigestEqual(reused.Finalize(), one_shot));
  }

  reused.Reset();
  for (std::uint8_t b : msg) {
    reused.UpdateByte(b);
  }
  CHECK_TRUE(DigestEqual(reused.Finalize(), one_shot));
}

void TestDigestHelpersAndStrictHex() {
  const Digest256 a = Sha256(ToBytes("replayfold"));
  Digest256 b = a;
  CHECK_TRUE(DigestEqual(a, b));
  for (std::size_t pos : {std::size_t{0}, std::size_t{15}, std::size_t{31}}) {
    b = a;
    b[pos] ^= 0x01U;
    CHECK_FALSE(DigestEqual(a, b));
  }

  const std::string hex = DigestToHex(a);
  CHECK_EQ(hex.size(), std::size_t{64});
  Digest256 parsed{};
  CHECK_TRUE(HexToDigest(hex, parsed));
  CHECK_TRUE(DigestEqual(parsed, a));

  const std::string valid_lower =
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  CHECK_TRUE(HexToDigest(valid_lower, parsed));
  CHECK_EQ(DigestToHex(parsed), valid_lower);

  const std::vector<std::string> invalid_inputs = {
      "",
      valid_lower.substr(0U, 63U),
      valid_lower + "0",
      "0x" + valid_lower.substr(0U, 62U),
      " " + valid_lower,
      valid_lower + " ",
      "0123456789abcdeF0123456789abcdef0123456789abcdef0123456789abcdef",
      "ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef0123456789",
      "g123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
      "/123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
      ":123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
      "`123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
      "G123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  };
  for (const auto& bad : invalid_inputs) {
    CHECK_FALSE(HexToDigest(bad, parsed));
  }
}

void TestDomainSeparationAndSecondPreimage() {
  const std::vector<std::uint8_t> empty;
  const Digest256 empty_root = HashEmptyRoot();
  const Digest256 leaf_empty = HashLeaf(empty);
  const Digest256 chunk_empty = HashChunk(empty);
  const Digest256 cand_empty = HashCandidateSet({});
  HashChain chain("d", empty);
  const Digest256 chain_init = chain.Current();
  chain.AppendLeafDigest(empty_root);
  const Digest256 chain_step = chain.Current();

  // Verify exact domain-tagged SHA-256 definitions from docs/FOLDING.md section 1.1.
  CHECK_TRUE(DigestEqual(empty_root, Sha256(std::array<std::uint8_t, 1>{kDomainEmptyRoot})));
  CHECK_TRUE(DigestEqual(leaf_empty, Sha256(std::array<std::uint8_t, 1>{kDomainLeaf})));
  CHECK_TRUE(DigestEqual(chunk_empty, Sha256(std::array<std::uint8_t, 1>{kDomainChunk})));

  std::vector<std::uint8_t> expected_init_input;
  expected_init_input.push_back(kDomainChainInit);
  AppendLe32(expected_init_input, 1U);
  expected_init_input.push_back('d');
  AppendLe32(expected_init_input, 0U);
  CHECK_TRUE(DigestEqual(chain_init, Sha256(expected_init_input)));

  std::vector<std::uint8_t> expected_step_input;
  expected_step_input.push_back(kDomainChainStep);
  expected_step_input.insert(expected_step_input.end(), chain_init.begin(), chain_init.end());
  expected_step_input.insert(expected_step_input.end(), empty_root.begin(), empty_root.end());
  CHECK_TRUE(DigestEqual(chain_step, Sha256(expected_step_input)));

  std::vector<std::uint8_t> expected_cand_empty;
  expected_cand_empty.push_back(kDomainCandidateSet);
  AppendLe64(expected_cand_empty, 0U);
  CHECK_TRUE(DigestEqual(cand_empty, Sha256(expected_cand_empty)));

  // Colliding 64-byte input: HashLeaf(L0||L1) vs HashNode(L0, L1) vs HashChunk(L0||L1).
  const Digest256 l0 = HashLeaf(ToBytes("left-leaf"));
  const Digest256 l1 = HashLeaf(ToBytes("right-leaf"));
  std::vector<std::uint8_t> concat;
  concat.insert(concat.end(), l0.begin(), l0.end());
  concat.insert(concat.end(), l1.begin(), l1.end());

  const Digest256 node_01 = HashNode(l0, l1);
  const Digest256 node_10 = HashNode(l1, l0);
  const Digest256 leaf_concat = HashLeaf(concat);
  const Digest256 chunk_concat = HashChunk(concat);

  std::vector<std::uint8_t> expected_node_01;
  expected_node_01.push_back(kDomainNode);
  expected_node_01.insert(expected_node_01.end(), l0.begin(), l0.end());
  expected_node_01.insert(expected_node_01.end(), l1.begin(), l1.end());
  CHECK_TRUE(DigestEqual(node_01, Sha256(expected_node_01)));

  // All domain-separated outputs must be pairwise distinct.
  const std::vector<Digest256> all_digests = {
      empty_root, leaf_empty, chunk_empty, cand_empty,  chain_init,
      chain_step, node_01,    node_10,     leaf_concat, chunk_concat,
  };
  for (std::size_t i = 0U; i < all_digests.size(); ++i) {
    for (std::size_t j = i + 1U; j < all_digests.size(); ++j) {
      CHECK_FALSE(DigestEqual(all_digests[i], all_digests[j]));
    }
  }

  // Second-preimage resistance on full trees: Root([L0 || L1]) != Root([L0, L1]).
  MerkleTree tree_single;
  MerkleTree tree_pair;
  Diagnostic err;
  const std::array<Digest256, 1> single_leaf = {leaf_concat};
  const std::array<Digest256, 2> pair_leaves = {l0, l1};
  CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(single_leaf, tree_single, err),
                   Verdict::kClean);
  CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(pair_leaves, tree_pair, err), Verdict::kClean);
  CHECK_FALSE(DigestEqual(tree_single.Root(), tree_pair.Root()));

  // HashChain consistency across AppendLeafBytes / AppendLeafDigest / AppendEvent and domain tag.
  const CpgEvent ev = MakeBaseEvent(7U, 1U, 1U);
  std::vector<std::uint8_t> leaf_bytes;
  EncodeCanonicalEventLeaf(ev, leaf_bytes);
  HashChain c1("domA", ToBytes("seed"));
  HashChain c2("domA", ToBytes("seed"));
  HashChain c3("domA", ToBytes("seed"));
  HashChain c_other("domB", ToBytes("seed"));
  c1.AppendLeafBytes(leaf_bytes);
  c2.AppendLeafDigest(ComputeEventDigest(ev));
  c3.AppendEvent(ev);
  c_other.AppendEvent(ev);
  CHECK_TRUE(DigestEqual(c1.Current(), c2.Current()));
  CHECK_TRUE(DigestEqual(c1.Current(), c3.Current()));
  CHECK_FALSE(DigestEqual(c1.Current(), c_other.Current()));
  CHECK_EQ(c1.Count(), std::uint64_t{1});

  // CandidateSet order and length sensitivity.
  const std::array<std::size_t, 2> idx_a = {1U, 2U};
  const std::array<std::size_t, 2> idx_b = {2U, 1U};
  const std::array<std::size_t, 1> idx_c = {1U};
  CHECK_FALSE(DigestEqual(HashCandidateSet(idx_a), HashCandidateSet(idx_b)));
  CHECK_FALSE(DigestEqual(HashCandidateSet(idx_a), HashCandidateSet(idx_c)));
}

void TestCanonicalEventLeafInjectivity() {
  // Exact wire layout check against docs/FOLDING.md section 1.2.
  CpgEvent full = MakeBaseEvent(42U, 3U, 9U);
  full.kind = CpgEventKind::kDiscontinuityGap;
  full.event_flags = 0x05U;
  full.clock_tag = ClockTag::kVectorClock;
  full.gap = MakeGap(12U, 4U, 15U, DropReason::kRingFull);
  full.causal_deps = {10U, 20U};
  full.clock_bytes = {1U, 2U, 3U};
  full.op_descriptor = "write";
  full.input_bytes = {0xAAU, 0xBBU};
  full.output_bytes = {0xCCU};
  full.state_snapshot_bytes = {0xDDU, 0xEEU, 0xFFU};

  std::vector<std::uint8_t> encoded;
  EncodeCanonicalEventLeaf(full, encoded);
  CHECK_EQ(encoded, OracleEncodeCanonicalEventLeaf(full));
  CHECK_TRUE(DigestEqual(ComputeEventDigest(full), HashLeaf(encoded)));

  // Field-boundary injectivity: op="ab", input="c" vs op="a", input="bc".
  CpgEvent e1 = MakeBaseEvent(1U, 1U, 1U);
  e1.op_descriptor = "ab";
  e1.input_bytes = ToBytes("c");
  CpgEvent e2 = e1;
  e2.op_descriptor = "a";
  e2.input_bytes = ToBytes("bc");
  std::vector<std::uint8_t> b1;
  std::vector<std::uint8_t> b2;
  EncodeCanonicalEventLeaf(e1, b1);
  EncodeCanonicalEventLeaf(e2, b2);
  CHECK_NE(b1, b2);
  CHECK_FALSE(DigestEqual(ComputeEventDigest(e1), ComputeEventDigest(e2)));

  // Additional field boundaries: input/output, output/snapshot, clock/op.
  CpgEvent e3 = MakeBaseEvent(1U, 1U, 1U);
  e3.input_bytes = ToBytes("xy");
  e3.output_bytes = ToBytes("z");
  CpgEvent e4 = e3;
  e4.input_bytes = ToBytes("x");
  e4.output_bytes = ToBytes("yz");
  CHECK_FALSE(DigestEqual(ComputeEventDigest(e3), ComputeEventDigest(e4)));

  CpgEvent e5 = MakeBaseEvent(1U, 1U, 1U);
  e5.output_bytes = ToBytes("pq");
  e5.state_snapshot_bytes = ToBytes("r");
  CpgEvent e6 = e5;
  e6.output_bytes = ToBytes("p");
  e6.state_snapshot_bytes = ToBytes("qr");
  CHECK_FALSE(DigestEqual(ComputeEventDigest(e5), ComputeEventDigest(e6)));

  CpgEvent e7 = MakeBaseEvent(1U, 1U, 1U);
  e7.clock_bytes = ToBytes("mn");
  e7.op_descriptor = "o";
  CpgEvent e8 = e7;
  e8.clock_bytes = ToBytes("m");
  e8.op_descriptor = "no";
  CHECK_FALSE(DigestEqual(ComputeEventDigest(e7), ComputeEventDigest(e8)));

  // Gap presence and each individual gap field alters digest.
  CpgEvent no_gap = MakeBaseEvent(5U, 1U, 1U);
  CpgEvent zero_gap = no_gap;
  zero_gap.gap = MakeGap(0U, 0U, 0U, DropReason::kNone);
  CHECK_FALSE(DigestEqual(ComputeEventDigest(no_gap), ComputeEventDigest(zero_gap)));

  CpgEvent g_drop = zero_gap;
  g_drop.gap->dropped_count = 1U;
  CHECK_FALSE(DigestEqual(ComputeEventDigest(zero_gap), ComputeEventDigest(g_drop)));

  CpgEvent g_first = zero_gap;
  g_first.gap->first_dropped_seq = 1U;
  CHECK_FALSE(DigestEqual(ComputeEventDigest(zero_gap), ComputeEventDigest(g_first)));

  CpgEvent g_last = zero_gap;
  g_last.gap->last_dropped_seq = 1U;
  CHECK_FALSE(DigestEqual(ComputeEventDigest(zero_gap), ComputeEventDigest(g_last)));

  CpgEvent g_reason = zero_gap;
  g_reason.gap->drop_reason = static_cast<DropReason>(200U);
  CHECK_FALSE(DigestEqual(ComputeEventDigest(zero_gap), ComputeEventDigest(g_reason)));

  // Raw invalid enum/flag values are preserved injectively.
  CpgEvent raw_a = MakeBaseEvent(9U, 2U, 3U);
  raw_a.kind = static_cast<CpgEventKind>(0xFFU);
  raw_a.clock_tag = static_cast<ClockTag>(99U);
  raw_a.event_flags = 0xF0U;
  CpgEvent raw_kind = raw_a;
  raw_kind.kind = static_cast<CpgEventKind>(0xFEU);
  CpgEvent raw_clock = raw_a;
  raw_clock.clock_tag = static_cast<ClockTag>(98U);
  CpgEvent raw_flags = raw_a;
  raw_flags.event_flags = 0xE0U;
  CHECK_FALSE(DigestEqual(ComputeEventDigest(raw_a), ComputeEventDigest(raw_kind)));
  CHECK_FALSE(DigestEqual(ComputeEventDigest(raw_a), ComputeEventDigest(raw_clock)));
  CHECK_FALSE(DigestEqual(ComputeEventDigest(raw_a), ComputeEventDigest(raw_flags)));
}

void TestBuilderMatchesTreeAndOracle() {
  std::vector<std::size_t> sizes;
  for (std::size_t n = 0U; n <= 65U; ++n) {
    sizes.push_back(n);
  }
  for (std::size_t extra : {std::size_t{127}, std::size_t{128}, std::size_t{129}, std::size_t{4095},
                            std::size_t{4096}, std::size_t{4097}}) {
    sizes.push_back(extra);
  }

  const std::vector<Digest256> all_leaves = MakeSyntheticLeafDigests(4097U);
  for (std::size_t n : sizes) {
    const std::span<const Digest256> slice(all_leaves.data(), n);
    MerkleTree tree;
    Diagnostic err;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(slice, tree, err), Verdict::kClean);
    CHECK_EQ(tree.LeafCount(), static_cast<std::uint64_t>(n));

    MerkleBuilder builder;
    for (const Digest256& d : slice) {
      builder.PushLeafDigest(d);
    }
    CHECK_EQ(builder.LeafCount(), static_cast<std::uint64_t>(n));
    CHECK_TRUE(DigestEqual(builder.FinalizeRoot(), tree.Root()));

    if (n == 0U) {
      CHECK_TRUE(DigestEqual(tree.Root(), HashEmptyRoot()));
    }
    if (n <= 65U || n == 127U || n == 128U || n == 129U) {
      CHECK_TRUE(DigestEqual(tree.Root(), OracleRfc6962Root(slice)));
    }
  }

  // Event-based BuildFromEvents and MerkleBuilder::PushEvent/PushLeafBytes agree.
  std::vector<CpgEvent> events;
  events.reserve(19U);
  for (std::size_t i = 0U; i < 19U; ++i) {
    CpgEvent ev = MakeBaseEvent(i + 1U, (i % 3U) + 1U, i + 1U);
    ev.input_bytes = {static_cast<std::uint8_t>(i)};
    events.push_back(ev);
  }
  MerkleTree ev_tree;
  Diagnostic err;
  CHECK_VERDICT_EQ(MerkleTree::BuildFromEvents(events, ev_tree, err), Verdict::kClean);
  MerkleBuilder b_ev;
  MerkleBuilder b_bytes;
  for (const auto& ev : events) {
    b_ev.PushEvent(ev);
    std::vector<std::uint8_t> leaf;
    EncodeCanonicalEventLeaf(ev, leaf);
    b_bytes.PushLeafBytes(leaf);
  }
  CHECK_TRUE(DigestEqual(ev_tree.Root(), b_ev.FinalizeRoot()));
  CHECK_TRUE(DigestEqual(ev_tree.Root(), b_bytes.FinalizeRoot()));
  b_ev.Reset();
  CHECK_EQ(b_ev.LeafCount(), std::uint64_t{0});
  CHECK_TRUE(DigestEqual(b_ev.FinalizeRoot(), HashEmptyRoot()));

  // Enforce MerkleLimits::max_leaves.
  MerkleTree limited;
  CHECK_NE(MerkleTree::BuildFromEvents(events, limited, err, MakeMerkleLimits(18U)),
           Verdict::kClean);
}

void TestCve20122459Protection() {
  const Digest256 a = HashLeaf(ToBytes("A"));
  const Digest256 b = HashLeaf(ToBytes("B"));
  const Digest256 c = HashLeaf(ToBytes("C"));

  const std::array<Digest256, 3> three = {a, b, c};
  const std::array<Digest256, 4> four_dup = {a, b, c, c};
  const std::array<Digest256, 1> one = {a};
  const std::array<Digest256, 2> two_dup = {a, a};

  MerkleTree t3;
  MerkleTree t4;
  MerkleTree t1;
  MerkleTree t2;
  Diagnostic err;
  CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(three, t3, err), Verdict::kClean);
  CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(four_dup, t4, err), Verdict::kClean);
  CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(one, t1, err), Verdict::kClean);
  CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(two_dup, t2, err), Verdict::kClean);

  CHECK_FALSE(DigestEqual(t3.Root(), t4.Root()));
  CHECK_FALSE(DigestEqual(t1.Root(), t2.Root()));
  CHECK_TRUE(DigestEqual(t3.Root(), HashNode(HashNode(a, b), c)));
  CHECK_TRUE(DigestEqual(t4.Root(), HashNode(HashNode(a, b), HashNode(c, c))));
}

void TestInclusionProofsAndRejections() {
  // Empty tree proof must fail.
  {
    MerkleTree empty_tree;
    Diagnostic err;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromEvents({}, empty_tree, err), Verdict::kClean);
    MerkleInclusionProof proof;
    CHECK_NE(empty_tree.BuildInclusionProof(0U, proof, err), Verdict::kClean);
  }

  for (std::size_t n : {std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{5},
                        std::size_t{8}, std::size_t{9}, std::size_t{17}}) {
    std::vector<std::vector<std::uint8_t>> raw_leaves;
    std::vector<Digest256> digests;
    raw_leaves.reserve(n);
    digests.reserve(n);
    for (std::size_t i = 0U; i < n; ++i) {
      std::vector<std::uint8_t> raw;
      AppendLe64(raw, static_cast<std::uint64_t>(n * 100U + i));
      raw.push_back(static_cast<std::uint8_t>(i));
      raw_leaves.push_back(raw);
      digests.push_back(HashLeaf(raw));
    }

    MerkleTree tree;
    Diagnostic err;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(digests, tree, err), Verdict::kClean);

    // Out-of-bounds leaf index rejected.
    MerkleInclusionProof oob;
    CHECK_NE(tree.BuildInclusionProof(static_cast<std::uint64_t>(n), oob, err), Verdict::kClean);

    for (std::size_t i = 0U; i < n; ++i) {
      MerkleInclusionProof proof;
      CHECK_VERDICT_EQ(tree.BuildInclusionProof(static_cast<std::uint64_t>(i), proof, err),
                       Verdict::kClean);
      CHECK_EQ(proof.leaf_index, static_cast<std::uint64_t>(i));
      CHECK_EQ(proof.leaf_count, static_cast<std::uint64_t>(n));
      CHECK_TRUE(MerkleTree::VerifyInclusionProof(tree.Root(), raw_leaves[i], proof));
      CHECK_TRUE(MerkleTree::VerifyInclusionProofDigest(tree.Root(), digests[i], proof));

      // Tampered leaf byte.
      std::vector<std::uint8_t> bad_leaf = raw_leaves[i];
      bad_leaf[0] ^= 0x01U;
      CHECK_FALSE(MerkleTree::VerifyInclusionProof(tree.Root(), bad_leaf, proof));

      // Flipped sibling byte.
      for (std::size_t s = 0U; s < proof.siblings.size(); ++s) {
        MerkleInclusionProof bad_sib = proof;
        bad_sib.siblings[s][0] ^= 0x80U;
        CHECK_FALSE(MerkleTree::VerifyInclusionProof(tree.Root(), raw_leaves[i], bad_sib));
      }

      // Extra sibling.
      MerkleInclusionProof extra_sib = proof;
      extra_sib.siblings.push_back(HashEmptyRoot());
      CHECK_FALSE(MerkleTree::VerifyInclusionProof(tree.Root(), raw_leaves[i], extra_sib));

      // Missing sibling.
      if (!proof.siblings.empty()) {
        MerkleInclusionProof missing_sib = proof;
        missing_sib.siblings.pop_back();
        CHECK_FALSE(MerkleTree::VerifyInclusionProof(tree.Root(), raw_leaves[i], missing_sib));
      }

      // Wrong leaf_index.
      MerkleInclusionProof bad_idx = proof;
      bad_idx.leaf_index = static_cast<std::uint64_t>((i + 1U) % n);
      if (n > 1U) {
        CHECK_FALSE(MerkleTree::VerifyInclusionProof(tree.Root(), raw_leaves[i], bad_idx));
      }
      bad_idx.leaf_index = static_cast<std::uint64_t>(n);
      CHECK_FALSE(MerkleTree::VerifyInclusionProof(tree.Root(), raw_leaves[i], bad_idx));

      // Wrong leaf_count: RFC 6962 tree hashes commit leaf order/pairing without embedding
      // leaf_count in the root hash, so verify rejection for 0, UINT64_MAX, and any count whose
      // pairing path differs from (leaf_index, leaf_count).
      auto path_shape = [](std::uint64_t idx, std::uint64_t sz) -> std::vector<bool> {
        std::vector<bool> is_left;
        while (sz > 1ULL) {
          if ((idx & 1ULL) == 1ULL) {
            is_left.push_back(false);
          } else if (idx + 1ULL < sz) {
            is_left.push_back(true);
          }
          idx >>= 1ULL;
          sz = (sz >> 1ULL) + (sz & 1ULL);
        }
        return is_left;
      };
      const std::vector<bool> expected_shape =
          path_shape(static_cast<std::uint64_t>(i), static_cast<std::uint64_t>(n));
      for (std::uint64_t wrong_count :
           {std::uint64_t{0}, static_cast<std::uint64_t>(n - 1U),
            static_cast<std::uint64_t>(n + 1U), std::numeric_limits<std::uint64_t>::max()}) {
        MerkleInclusionProof bad_cnt = proof;
        bad_cnt.leaf_count = wrong_count;
        if (wrong_count == 0ULL || wrong_count <= static_cast<std::uint64_t>(i) ||
            path_shape(static_cast<std::uint64_t>(i), wrong_count) != expected_shape) {
          CHECK_FALSE(MerkleTree::VerifyInclusionProof(tree.Root(), raw_leaves[i], bad_cnt));
        }
      }

      // Wrong root.
      Digest256 bad_root = tree.Root();
      bad_root[31] ^= 0x01U;
      CHECK_FALSE(MerkleTree::VerifyInclusionProof(bad_root, raw_leaves[i], proof));
    }
  }
}

void TestMerkleDiffSublinearAndEdgeCases() {
  constexpr std::size_t kBigN = 65536U;
  std::vector<Digest256> base_leaves = MakeSyntheticLeafDigests(kBigN);
  MerkleTree base_tree;
  Diagnostic err;
  CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(base_leaves, base_tree, err), Verdict::kClean);

  // Identical big tree.
  {
    const MerkleDiffResult diff = MerkleTree::Diff(base_tree, base_tree);
    CHECK_TRUE(diff.identical);
    CHECK_FALSE(diff.truncated);
    CHECK_TRUE(diff.ranges.empty());
    CHECK_TRUE(diff.node_comparisons <= 2U);
  }

  // Single-leaf flip at multiple positions must be O(log N): <= 40 comparisons.
  for (std::size_t pos : {std::size_t{0}, std::size_t{32767}, std::size_t{32768},
                          std::size_t{50000}, std::size_t{65535}}) {
    std::vector<Digest256> cand_leaves = base_leaves;
    cand_leaves[pos] = HashLeaf(ToBytes("flipped"));
    MerkleTree cand_tree;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(cand_leaves, cand_tree, err),
                     Verdict::kClean);

    const MerkleDiffResult diff = MerkleTree::Diff(base_tree, cand_tree);
    CHECK_FALSE(diff.identical);
    CHECK_FALSE(diff.truncated);
    CHECK_EQ(diff.ranges.size(), std::size_t{1});
    if (diff.ranges.size() == 1U) {
      CHECK_EQ(diff.ranges[0].start, static_cast<std::uint64_t>(pos));
      CHECK_EQ(diff.ranges[0].count, std::uint64_t{1});
    }
    CHECK_TRUE(diff.node_comparisons <= 40U);
    CHECK_TRUE(diff.subtrees_pruned > 0U);
  }

  // Five scattered flips.
  {
    const std::array<std::size_t, 5> flips = {17U, 1024U, 20001U, 45678U, 65500U};
    std::vector<Digest256> cand_leaves = base_leaves;
    for (std::size_t pos : flips) {
      cand_leaves[pos] = HashLeaf(ToBytes("scattered-" + std::to_string(pos)));
    }
    MerkleTree cand_tree;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(cand_leaves, cand_tree, err),
                     Verdict::kClean);

    const MerkleDiffResult diff = MerkleTree::Diff(base_tree, cand_tree);
    CHECK_FALSE(diff.identical);
    CHECK_FALSE(diff.truncated);
    CHECK_EQ(diff.ranges.size(), flips.size());
    for (std::size_t i = 0U; i < std::min(diff.ranges.size(), flips.size()); ++i) {
      CHECK_EQ(diff.ranges[i].start, static_cast<std::uint64_t>(flips[i]));
      CHECK_EQ(diff.ranges[i].count, std::uint64_t{1});
    }
    CHECK_TRUE(diff.subtrees_pruned > 0U);
    CHECK_TRUE(diff.node_comparisons <= 256U);
  }

  // Identical non-power-of-2 and empty trees.
  for (std::size_t n : {std::size_t{0}, std::size_t{1}, std::size_t{17}}) {
    const std::span<const Digest256> s(base_leaves.data(), n);
    MerkleTree t;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(s, t, err), Verdict::kClean);
    const MerkleDiffResult diff = MerkleTree::Diff(t, t);
    CHECK_TRUE(diff.identical);
    CHECK_TRUE(diff.ranges.empty());
    CHECK_TRUE(diff.node_comparisons <= 2U);
  }

  // Unequal leaf counts: 10 vs 7, 0 vs 5, 5 vs 0.
  {
    MerkleTree t0;
    MerkleTree t5;
    MerkleTree t7;
    MerkleTree t10;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests({}, t0, err), Verdict::kClean);
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(
                         std::span<const Digest256>(base_leaves.data(), 5U), t5, err),
                     Verdict::kClean);
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(
                         std::span<const Digest256>(base_leaves.data(), 7U), t7, err),
                     Verdict::kClean);
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(
                         std::span<const Digest256>(base_leaves.data(), 10U), t10, err),
                     Verdict::kClean);

    const MerkleDiffResult d10_7 = MerkleTree::Diff(t10, t7);
    CHECK_FALSE(d10_7.identical);
    CHECK_EQ(d10_7.ranges.size(), std::size_t{1});
    if (d10_7.ranges.size() == 1U) {
      CHECK_EQ(d10_7.ranges[0].start, std::uint64_t{7});
      CHECK_EQ(d10_7.ranges[0].count, std::uint64_t{3});
    }

    const MerkleDiffResult d0_5 = MerkleTree::Diff(t0, t5);
    CHECK_FALSE(d0_5.identical);
    CHECK_EQ(d0_5.ranges.size(), std::size_t{1});
    if (d0_5.ranges.size() == 1U) {
      CHECK_EQ(d0_5.ranges[0].start, std::uint64_t{0});
      CHECK_EQ(d0_5.ranges[0].count, std::uint64_t{5});
    }

    const MerkleDiffResult d5_0 = MerkleTree::Diff(t5, t0);
    CHECK_FALSE(d5_0.identical);
    CHECK_EQ(d5_0.ranges.size(), std::size_t{1});
    if (d5_0.ranges.size() == 1U) {
      CHECK_EQ(d5_0.ranges[0].start, std::uint64_t{0});
      CHECK_EQ(d5_0.ranges[0].count, std::uint64_t{5});
    }
  }

  // max_diff_ranges truncation.
  {
    std::vector<Digest256> a = MakeSyntheticLeafDigests(32U);
    std::vector<Digest256> b = a;
    for (std::size_t i = 0U; i < 20U; i += 2U) {
      b[i] = HashLeaf(ToBytes("alt-" + std::to_string(i)));
    }
    MerkleTree ta;
    MerkleTree tb;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(a, ta, err), Verdict::kClean);
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(b, tb, err), Verdict::kClean);

    const MerkleDiffResult truncated = MerkleTree::Diff(ta, tb, MakeDiffOptions(3U));
    CHECK_FALSE(truncated.identical);
    CHECK_TRUE(truncated.truncated);
    CHECK_EQ(truncated.ranges.size(), std::size_t{3});

    const MerkleDiffResult zero_cap = MerkleTree::Diff(ta, tb, MakeDiffOptions(0U));
    CHECK_FALSE(zero_cap.identical);
    CHECK_TRUE(zero_cap.truncated);
    CHECK_TRUE(zero_cap.ranges.empty());
  }
}

void TestChunkStoreAccountingIntegrityAndLimits() {
  ChunkStore store;
  Diagnostic err;

  const std::vector<std::uint8_t> p_hello = ToBytes("hello");
  const std::vector<std::uint8_t> p_empty;
  Digest256 d_hello1{};
  Digest256 d_hello2{};
  Digest256 d_empty{};

  CHECK_VERDICT_EQ(store.Put(p_hello, d_hello1, err), Verdict::kClean);
  CHECK_TRUE(DigestEqual(d_hello1, HashChunk(p_hello)));
  CHECK_VERDICT_EQ(store.Put(p_hello, d_hello2, err), Verdict::kClean);
  CHECK_TRUE(DigestEqual(d_hello1, d_hello2));

  ChunkStoreStats st = store.Stats();
  CHECK_EQ(st.unique_chunks, std::uint64_t{1});
  CHECK_EQ(st.unique_bytes, std::uint64_t{5});
  CHECK_EQ(st.total_refs, std::uint64_t{2});
  CHECK_EQ(st.logical_bytes, std::uint64_t{10});

  CHECK_VERDICT_EQ(store.Put(p_empty, d_empty, err), Verdict::kClean);
  CHECK_TRUE(DigestEqual(d_empty, HashChunk(p_empty)));
  CHECK_TRUE(store.Contains(d_hello1));
  CHECK_TRUE(store.Contains(d_empty));

  std::vector<std::uint8_t> got;
  CHECK_VERDICT_EQ(store.Get(d_hello1, got, err, true), Verdict::kClean);
  CHECK_EQ(got, p_hello);
  std::span<const std::uint8_t> view;
  CHECK_VERDICT_EQ(store.GetView(d_hello1, view, err, true), Verdict::kClean);
  CHECK_EQ(view.size(), p_hello.size());
  CHECK_TRUE(std::equal(view.begin(), view.end(), p_hello.begin()));

  // Missing digest rejected.
  const Digest256 missing = HashChunk(ToBytes("not-stored"));
  CHECK_FALSE(store.Contains(missing));
  CHECK_NE(store.Get(missing, got, err, true), Verdict::kClean);
  CHECK_FALSE(store.Release(missing));

  // Release decrements ref_count and erases at 0.
  CHECK_TRUE(store.Release(d_hello1));
  CHECK_TRUE(store.Contains(d_hello1));
  st = store.Stats();
  CHECK_EQ(st.unique_chunks, std::uint64_t{2});
  CHECK_EQ(st.total_refs, std::uint64_t{2});

  CHECK_TRUE(store.Release(d_hello1));
  CHECK_FALSE(store.Contains(d_hello1));
  CHECK_FALSE(store.Release(d_hello1));
  CHECK_NE(store.Get(d_hello1, got, err, true), Verdict::kClean);
  st = store.Stats();
  CHECK_EQ(st.unique_chunks, std::uint64_t{1});
  CHECK_EQ(st.unique_bytes, std::uint64_t{0});
  CHECK_EQ(st.total_refs, std::uint64_t{1});

  // Deterministic SortedDigests regardless of insertion order.
  store.Clear();
  st = store.Stats();
  CHECK_EQ(st.unique_chunks, std::uint64_t{0});
  CHECK_EQ(st.total_refs, std::uint64_t{0});
  std::vector<Digest256> inserted;
  for (std::uint8_t i = 0U; i < 16U; ++i) {
    const std::vector<std::uint8_t> data = {static_cast<std::uint8_t>(i * 19U), i};
    Digest256 d{};
    CHECK_VERDICT_EQ(store.Put(data, d, err), Verdict::kClean);
    inserted.push_back(d);
  }
  std::sort(inserted.begin(), inserted.end());
  const std::vector<Digest256> sorted = store.SortedDigests();
  CHECK_EQ(sorted, inserted);

  // Limit rejections: max_chunks, max_chunk_bytes, max_total_bytes.
  {
    ChunkStore s_chunks(MakeChunkLimits(2U, 1024U, 1024U));
    Digest256 d1{};
    Digest256 d2{};
    Digest256 d3{};
    CHECK_VERDICT_EQ(s_chunks.Put(ToBytes("aa"), d1, err), Verdict::kClean);
    CHECK_VERDICT_EQ(s_chunks.Put(ToBytes("bb"), d2, err), Verdict::kClean);
    CHECK_VERDICT_EQ(s_chunks.Put(ToBytes("aa"), d3, err), Verdict::kClean);  // dedup allowed
    CHECK_NE(s_chunks.Put(ToBytes("cc"), d3, err), Verdict::kClean);
  }
  {
    ChunkStore s_bytes(MakeChunkLimits(10U, 1024U, 4U));
    Digest256 d{};
    CHECK_VERDICT_EQ(s_bytes.Put(ToBytes("1234"), d, err), Verdict::kClean);
    CHECK_NE(s_bytes.Put(ToBytes("12345"), d, err), Verdict::kClean);
  }
  {
    ChunkStore s_total(MakeChunkLimits(10U, 6U, 10U));
    Digest256 d{};
    CHECK_VERDICT_EQ(s_total.Put(ToBytes("1234"), d, err), Verdict::kClean);
    CHECK_NE(s_total.Put(ToBytes("567"), d, err), Verdict::kClean);
    CHECK_VERDICT_EQ(s_total.Put(ToBytes("56"), d, err), Verdict::kClean);
  }
}

void TestMerkleDiffRandomizedBruteOracle() {
  Diagnostic err;
  std::uint64_t rng = 0xD1FF00CAFE123456ULL;
  auto next_u64 = [&]() noexcept {
    rng += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = rng;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  };

  for (int trial = 0; trial < 40; ++trial) {
    const std::size_t n1 = static_cast<std::size_t>(next_u64() % 141U);
    const std::size_t n2 = (trial % 4 == 0) ? n1 : static_cast<std::size_t>(next_u64() % 141U);
    std::vector<Digest256> a(n1);
    for (std::size_t i = 0U; i < n1; ++i) {
      a[i] = HashLeaf(ToBytes("base-" + std::to_string(trial) + "-" + std::to_string(i)));
    }
    std::vector<Digest256> b(n2);
    const std::size_t shared = std::min(n1, n2);
    for (std::size_t i = 0U; i < shared; ++i) {
      const bool mutate = ((next_u64() % 10U) == 0U);
      b[i] = mutate ? HashLeaf(ToBytes("mut-" + std::to_string(trial) + "-" + std::to_string(i)))
                    : a[i];
    }
    for (std::size_t i = shared; i < n2; ++i) {
      b[i] = HashLeaf(ToBytes("tail-" + std::to_string(trial) + "-" + std::to_string(i)));
    }

    MerkleTree ta;
    MerkleTree tb;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(a, ta, err), Verdict::kClean);
    CHECK_VERDICT_EQ(MerkleTree::BuildFromLeafDigests(b, tb, err), Verdict::kClean);

    const MerkleDiffResult diff = MerkleTree::Diff(ta, tb, MakeDiffOptions(1024U));
    CHECK_FALSE(diff.truncated);

    std::vector<std::uint64_t> actual;
    for (const auto& r : diff.ranges) {
      for (std::uint64_t off = 0ULL; off < r.count; ++off) {
        actual.push_back(r.start + off);
      }
    }
    std::vector<std::uint64_t> expected;
    const std::size_t max_n = std::max(n1, n2);
    for (std::size_t i = 0U; i < max_n; ++i) {
      if (i >= n1 || i >= n2 || !DigestEqual(a[i], b[i])) {
        expected.push_back(static_cast<std::uint64_t>(i));
      }
    }
    CHECK_EQ(actual, expected);
    CHECK_EQ(diff.identical, expected.empty());
  }
}

void TestChunkStoreDirectCorruptionAndBoundaries() {
  // Note: ChunkStore does not expose mutable internal entry buffers; raw wire-level
  // kChunkStore header/length/payload/CRC/framing corruptions are exercised in
  // test_fold::chunk_store_wire_corruption.
  Diagnostic err;
  ChunkStore store(MakeChunkLimits(8U, 200000U, 65536U));
  const std::array<std::size_t, 5> sizes = {0U, 1U, 4095U, 4096U, 65536U};
  std::vector<Digest256> digests;
  digests.reserve(sizes.size());

  for (std::size_t sz : sizes) {
    std::vector<std::uint8_t> payload(sz);
    for (std::size_t i = 0U; i < sz; ++i) {
      payload[i] = static_cast<std::uint8_t>((i * 37U + sz) & 0xFFU);
    }
    Digest256 d{};
    CHECK_VERDICT_EQ(store.Put(payload, d, err), Verdict::kClean);
    digests.push_back(d);

    // Every single bit-flip in digest bytes must fail lookup cleanly (no silent acceptance).
    for (std::size_t bi = 0U; bi < 32U; ++bi) {
      Digest256 bad = d;
      bad[bi] ^= 0x80U;
      CHECK_FALSE(store.Contains(bad));
      std::vector<std::uint8_t> out;
      std::span<const std::uint8_t> view;
      CHECK_VERDICT_EQ(store.Get(bad, out, err, true), Verdict::kMalformedInput);
      CHECK_FALSE(err.code.empty());
      CHECK_VERDICT_EQ(store.GetView(bad, view, err, false), Verdict::kMalformedInput);
      CHECK_FALSE(store.Release(bad));
    }
  }

  // Exact max_chunk_bytes + 1 rejected without mutating accounting.
  const ChunkStoreStats before = store.Stats();
  std::vector<std::uint8_t> too_big(65537U, 0x5AU);
  Digest256 d_big{};
  CHECK_VERDICT_EQ(store.Put(too_big, d_big, err), Verdict::kResourceExhaustion);
  CHECK_EQ(store.Stats().unique_chunks, before.unique_chunks);
  CHECK_EQ(store.Stats().unique_bytes, before.unique_bytes);
  CHECK_EQ(store.Stats().total_refs, before.total_refs);
  CHECK_EQ(store.Stats().logical_bytes, before.logical_bytes);

  // Verify every valid chunk remains intact with verify_integrity=true and false.
  for (std::size_t idx = 0U; idx < sizes.size(); ++idx) {
    std::vector<std::uint8_t> out;
    CHECK_VERDICT_EQ(store.Get(digests[idx], out, err, true), Verdict::kClean);
    CHECK_EQ(out.size(), sizes[idx]);
    CHECK_VERDICT_EQ(store.Get(digests[idx], out, err, false), Verdict::kClean);
    CHECK_EQ(out.size(), sizes[idx]);
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("sha256_fips_vectors_and_streaming", TestSha256FipsVectorsAndStreaming);
  RunTest("digest_helpers_and_strict_hex", TestDigestHelpersAndStrictHex);
  RunTest("domain_separation_and_second_preimage", TestDomainSeparationAndSecondPreimage);
  RunTest("canonical_event_leaf_injectivity", TestCanonicalEventLeafInjectivity);
  RunTest("builder_matches_tree_and_oracle", TestBuilderMatchesTreeAndOracle);
  RunTest("cve_2012_2459_protection", TestCve20122459Protection);
  RunTest("inclusion_proofs_and_rejections", TestInclusionProofsAndRejections);
  RunTest("merkle_diff_sublinear_and_edge_cases", TestMerkleDiffSublinearAndEdgeCases);
  RunTest("merkle_diff_randomized_brute_oracle", TestMerkleDiffRandomizedBruteOracle);
  RunTest("chunk_store_accounting_integrity_and_limits",
          TestChunkStoreAccountingIntegrityAndLimits);
  RunTest("chunk_store_direct_corruption_and_boundaries",
          TestChunkStoreDirectCorruptionAndBoundaries);
  return replayfold::test::SummarizeAndExitCode("test_merkle");
}
