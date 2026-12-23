#include "test_harness.hpp"

#include "replayfold/causal_clock.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/merkle.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::ActorId;
using replayfold::CheckConsistentCut;
using replayfold::ClockStatus;
using replayfold::ClockTag;
using replayfold::CpgActorEntry;
using replayfold::CpgDagValidationResult;
using replayfold::CpgEvent;
using replayfold::CpgEventKind;
using replayfold::CpgFileHeader;
using replayfold::CpgGapMetadata;
using replayfold::CpgLimits;
using replayfold::CpgMetadataEntry;
using replayfold::CpgStreamReader;
using replayfold::CpgStreamWriter;
using replayfold::CpgWriterOptions;
using replayfold::CrossEdge;
using replayfold::CutCheckResult;
using replayfold::CutStatus;
using replayfold::Diagnostic;
using replayfold::Digest256;
using replayfold::DigestEqual;
using replayfold::DropReason;
using replayfold::EncodeCanonicalEventLeaf;
using replayfold::EventId;
using replayfold::FoldBlockSummary;
using replayfold::FoldedTrace;
using replayfold::FoldLimits;
using replayfold::FoldMode;
using replayfold::FoldOptions;
using replayfold::FoldStats;
using replayfold::HashEmptyRoot;
using replayfold::IntervalTreeClock;
using replayfold::kFaultCallerFlagMask;
using replayfold::kFaultFlagDanglingDep;
using replayfold::kFoldFlagDropMetadata;
using replayfold::kFoldFlagDropSnapshots;
using replayfold::kFoldFlagLossyCanonicalized;
using replayfold::kFoldMissingPos;
using replayfold::kRftbFeatVectorClock;
using replayfold::kRftfHeaderBytes;
using replayfold::kRftfTrailerBytes;
using replayfold::MerkleDiffOptions;
using replayfold::MerkleDiffResult;
using replayfold::MerkleInclusionProof;
using replayfold::MerkleTree;
using replayfold::ToString;
using replayfold::ValidateCpgDag;
using replayfold::VectorClock;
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

void CheckCutEq(CutStatus actual, CutStatus expected, const char* file, int line,
                const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_CUT_EQ failed", detail.str());
}

#define CHECK_VERDICT_EQ(actual, expected) \
  CheckVerdictEq((actual), (expected), __FILE__, __LINE__, #actual)
#define CHECK_CUT_EQ(actual, expected) CheckCutEq((actual), (expected), __FILE__, __LINE__, #actual)

struct SplitMix64 {
  std::uint64_t state;

  explicit SplitMix64(std::uint64_t seed) noexcept : state(seed) {}

  std::uint64_t Next() noexcept {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  std::size_t NextIndex(std::size_t bound) noexcept {
    if (bound == 0U) {
      return 0U;
    }
    return static_cast<std::size_t>(Next() % static_cast<std::uint64_t>(bound));
  }
};

std::vector<std::uint8_t> ToBytes(std::string_view s) {
  std::vector<std::uint8_t> out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back(static_cast<std::uint8_t>(c));
  }
  return out;
}

void WriteLe16(std::vector<std::uint8_t>& buf, std::size_t off, std::uint16_t v) {
  buf[off] = static_cast<std::uint8_t>(v & 0xFFU);
  buf[off + 1U] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
}

void WriteLe32(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
  buf[off] = static_cast<std::uint8_t>(v & 0xFFU);
  buf[off + 1U] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  buf[off + 2U] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  buf[off + 3U] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
}

std::uint16_t ReadLe16(const std::vector<std::uint8_t>& buf, std::size_t off) {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(buf[off]) |
                                    (static_cast<std::uint16_t>(buf[off + 1U]) << 8U));
}

void RecomputeHeaderCrc(std::vector<std::uint8_t>& buf) {
  const std::uint32_t crc =
      replayfold::CpgComputeCrc32c(std::span<const std::uint8_t>(buf.data(), 60U));
  WriteLe32(buf, 60U, crc);
}

void RecomputeChunkCrc(std::vector<std::uint8_t>& buf, std::size_t chunk_start,
                       std::size_t chunk_len) {
  const std::uint32_t crc = replayfold::CpgComputeCrc32c(
      std::span<const std::uint8_t>(buf.data() + chunk_start, chunk_len - 4U));
  WriteLe32(buf, chunk_start + chunk_len - 4U, crc);
}

CpgEvent MakeEvent(EventId id, ActorId actor, std::uint64_t seq,
                   CpgEventKind kind = CpgEventKind::kOp, std::string_view op = "op") {
  CpgEvent ev;
  ev.event_id = id;
  ev.actor_id = actor;
  ev.seq_in_actor = seq;
  ev.kind = kind;
  ev.event_flags = 0U;
  ev.clock_tag = ClockTag::kNone;
  ev.op_descriptor = std::string(op);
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

FoldOptions MakeFoldOptions(FoldMode mode = FoldMode::kBitIdentical,
                            std::size_t block_events = 4096U) {
  FoldOptions opts;
  opts.mode = mode;
  opts.limits.block_events = block_events;
  return opts;
}

void ExpectBitIdenticalRoundTrip(std::span<const CpgEvent> events, const FoldOptions& options,
                                 const std::filesystem::path& file_path, FoldedTrace& out_folded) {
  Diagnostic err;
  CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(events, options, out_folded, err), Verdict::kClean);
  CHECK_EQ(out_folded.Mode(), FoldMode::kBitIdentical);
  CHECK_TRUE(out_folded.Stats().bit_identical);
  CHECK_EQ(out_folded.EventCount(), static_cast<std::uint64_t>(events.size()));

  std::vector<CpgEvent> unfolded;
  CHECK_VERDICT_EQ(out_folded.Unfold(unfolded, err), Verdict::kClean);
  CHECK_EQ(unfolded.size(), events.size());
  for (std::size_t i = 0U; i < events.size(); ++i) {
    if (i < unfolded.size() && unfolded[i] != events[i]) {
      CHECK_EQ(unfolded[i].event_id, events[i].event_id);
      CHECK_TRUE(false);
      break;
    }
  }

  // Callback unfold matches too.
  std::vector<CpgEvent> cb_events;
  cb_events.reserve(events.size());
  CHECK_VERDICT_EQ(out_folded.UnfoldToCallback(
                       [&](const CpgEvent& ev, Diagnostic&) {
                         cb_events.push_back(ev);
                         return Verdict::kClean;
                       },
                       err),
                   Verdict::kClean);
  CHECK_EQ(cb_events.size(), events.size());
  CHECK_TRUE(cb_events == unfolded);

  // Exact RFC 6962 Merkle root equality.
  MerkleTree flat_tree;
  CHECK_VERDICT_EQ(MerkleTree::BuildFromEvents(events, flat_tree, err), Verdict::kClean);
  CHECK_TRUE(DigestEqual(out_folded.MerkleRoot(), flat_tree.Root()));

  // RFTF EncodeBytes / DecodeBytes round-trip.
  std::vector<std::uint8_t> encoded;
  CHECK_VERDICT_EQ(out_folded.EncodeBytes(encoded, err), Verdict::kClean);
  FoldedTrace decoded;
  CHECK_VERDICT_EQ(FoldedTrace::DecodeBytes(encoded, options.limits, true, decoded, err),
                   Verdict::kClean);
  CHECK_TRUE(DigestEqual(decoded.MerkleRoot(), out_folded.MerkleRoot()));
  std::vector<CpgEvent> decoded_events;
  CHECK_VERDICT_EQ(decoded.Unfold(decoded_events, err), Verdict::kClean);
  CHECK_TRUE(decoded_events == unfolded);

  // RFTF WriteFile / ReadFile round-trip.
  CHECK_VERDICT_EQ(out_folded.WriteFile(file_path, true, err), Verdict::kClean);
  FoldedTrace from_file;
  CHECK_VERDICT_EQ(FoldedTrace::ReadFile(file_path, options.limits, true, from_file, err),
                   Verdict::kClean);
  CHECK_TRUE(DigestEqual(from_file.MerkleRoot(), out_folded.MerkleRoot()));
  std::vector<CpgEvent> file_events;
  CHECK_VERDICT_EQ(from_file.Unfold(file_events, err), Verdict::kClean);
  CHECK_TRUE(file_events == unfolded);
}

std::vector<CpgEvent> MakeRandomizedTrace(std::uint64_t seed, std::size_t count,
                                          std::size_t actor_count) {
  SplitMix64 rng(seed);
  std::vector<CpgEvent> events;
  events.reserve(count);
  std::vector<std::uint64_t> actor_seq(actor_count, 0U);
  std::vector<VectorClock> actor_vc(actor_count);
  std::vector<EventId> actor_last_id(actor_count, 0U);

  for (std::size_t i = 0U; i < count; ++i) {
    const std::size_t a = rng.NextIndex(actor_count);
    const ActorId actor_id = static_cast<ActorId>(a + 1U);
    ++actor_seq[a];
    const EventId ev_id = static_cast<EventId>(i + 1U);
    CpgEvent ev = MakeEvent(ev_id, actor_id, actor_seq[a], CpgEventKind::kOp,
                            "op_" + std::to_string(rng.NextIndex(6U)));

    if (actor_last_id[a] != 0U) {
      ev.causal_deps.push_back(actor_last_id[a]);
    }
    if (rng.NextIndex(4U) == 0U && actor_count > 1U) {
      const std::size_t peer = (a + 1U + rng.NextIndex(actor_count - 1U)) % actor_count;
      if (actor_last_id[peer] != 0U) {
        ev.kind = CpgEventKind::kSyncRecv;
        ev.causal_deps.push_back(actor_last_id[peer]);
        CHECK_TRUE(actor_vc[a].Merge(actor_vc[peer]) == ClockStatus::kOk);
      }
    }
    CHECK_TRUE(actor_vc[a].Tick(actor_id) == ClockStatus::kOk);
    ev.clock_tag = ClockTag::kVectorClock;
    ev.clock_bytes = actor_vc[a].Encode();

    const std::size_t in_len = rng.NextIndex(12U);
    ev.input_bytes.resize(in_len);
    for (std::size_t b = 0U; b < in_len; ++b) {
      ev.input_bytes[b] = static_cast<std::uint8_t>(rng.Next() & 0xFFU);
    }
    if (rng.NextIndex(3U) == 0U) {
      ev.output_bytes = {static_cast<std::uint8_t>(i & 0xFFU), 0x5AU};
    }
    if (rng.NextIndex(5U) == 0U) {
      ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
      ev.state_snapshot_bytes = {0xDEU, 0xADU, static_cast<std::uint8_t>(a)};
    }
    actor_last_id[a] = ev_id;
    events.push_back(ev);
  }
  return events;
}

void TestRoundTripEdgeCasesAndCompression() {
  replayfold::test::ScopedTempDir tmp("replayfold_fold_rt");

  // Empty trace.
  {
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip({}, MakeFoldOptions(), tmp.path() / "empty.rftf", folded);
    CHECK_TRUE(folded.IsEmpty());
    CHECK_TRUE(DigestEqual(folded.MerkleRoot(), HashEmptyRoot()));
  }

  // Single event.
  {
    CpgEvent ev = MakeEvent(1U, 1U, 1U, CpgEventKind::kOp, "solo");
    ev.input_bytes = ToBytes("hello");
    ev.output_bytes = ToBytes("world");
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(std::span<const CpgEvent>(&ev, 1U), MakeFoldOptions(),
                                tmp.path() / "single.rftf", folded);
  }

  // Extreme 0 / UINT64_MAX IDs, seqs, and wrapping dep deltas.
  {
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    std::vector<CpgEvent> extreme;
    CpgEvent e0 = MakeEvent(0U, 0U, 0U, CpgEventKind::kOp, "zero");
    e0.causal_deps = {kMax};
    CpgEvent e1 = MakeEvent(kMax, kMax, kMax, CpgEventKind::kOp, "max");
    e1.causal_deps = {0U, kMax - 1U};
    CpgEvent e2 = MakeEvent(kMax - 1U, 1U, kMax - 1U, CpgEventKind::kOp, "max_m1");
    e2.causal_deps = {kMax};
    extreme.push_back(e0);
    extreme.push_back(e1);
    extreme.push_back(e2);
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(extreme, MakeFoldOptions(), tmp.path() / "extreme.rftf", folded);
  }

  // Tight 10,000-event loop compresses via templates and repeat nodes.
  {
    std::vector<CpgEvent> loop;
    loop.reserve(10000U);
    VectorClock vc;
    for (std::size_t i = 0U; i < 10000U; ++i) {
      CHECK_TRUE(vc.Tick(1U) == ClockStatus::kOk);
      CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U),
                              CpgEventKind::kOp, "tick");
      ev.clock_tag = ClockTag::kVectorClock;
      ev.clock_bytes = vc.Encode();
      if (i > 0U) {
        ev.causal_deps.push_back(static_cast<EventId>(i));
      }
      loop.push_back(ev);
    }
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(loop, MakeFoldOptions(FoldMode::kBitIdentical, 4096U),
                                tmp.path() / "loop10k.rftf", folded);
    const FoldStats& st = folded.Stats();
    CHECK_TRUE(st.unique_templates <= 16U);
    CHECK_TRUE(st.repeat_nodes > 0U);
    CHECK_TRUE(st.leaf_blocks == 3U);
  }

  // Nested loop ((A B)^4 C)^50 with max_loop_period = 4 ensures both RLE and Re-Pair fire.
  {
    std::vector<CpgEvent> nested;
    nested.reserve(450U);
    EventId next_id = 1U;
    for (int outer = 0; outer < 50; ++outer) {
      for (int inner = 0; inner < 4; ++inner) {
        CpgEvent ea = MakeEvent(next_id, 1U, next_id, CpgEventKind::kOp, "A");
        ++next_id;
        CpgEvent eb = MakeEvent(next_id, 1U, next_id, CpgEventKind::kOp, "B");
        ++next_id;
        nested.push_back(ea);
        nested.push_back(eb);
      }
      CpgEvent ec = MakeEvent(next_id, 1U, next_id, CpgEventKind::kOp, "C");
      ++next_id;
      nested.push_back(ec);
    }
    FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 512U);
    opts.limits.max_loop_period = 4U;
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(nested, opts, tmp.path() / "nested.rftf", folded);
    CHECK_TRUE(folded.Stats().unique_templates <= 8U);
    CHECK_TRUE(folded.Stats().repeat_nodes > 0U);
    CHECK_TRUE(folded.Stats().grammar_rules > 0U);
  }

  // Randomized multi-actor interleavings across multiple seeds.
  for (std::uint64_t seed : {0xC0FFEEULL, 0x12345678ULL, 0xDEADBEEFULL}) {
    const std::vector<CpgEvent> trace = MakeRandomizedTrace(seed, 320U, 4U);
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(trace, MakeFoldOptions(FoldMode::kBitIdentical, 64U),
                                tmp.path() / ("rand_" + std::to_string(seed) + ".rftf"), folded);
  }

  // Adversarial out-of-order drain.
  {
    std::vector<CpgEvent> shuffled = MakeRandomizedTrace(0xBAD5EEDULL, 200U, 5U);
    SplitMix64 rng(0x99887766ULL);
    for (std::size_t i = shuffled.size() - 1U; i > 0U; --i) {
      const std::size_t j = rng.NextIndex(i + 1U);
      std::swap(shuffled[i], shuffled[j]);
    }
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(shuffled, MakeFoldOptions(FoldMode::kBitIdentical, 64U),
                                tmp.path() / "ooo.rftf", folded);
  }

  // Duplicate large payloads exercise ChunkStore deduplication.
  {
    const std::vector<std::uint8_t> big_p1(2048U, 0x41U);
    const std::vector<std::uint8_t> big_p2(2048U, 0x42U);
    std::vector<CpgEvent> events;
    events.reserve(100U);
    for (std::size_t i = 0U; i < 100U; ++i) {
      CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U),
                              CpgEventKind::kOp, "op_" + std::to_string(i % 10U));
      ev.input_bytes = big_p1;
      ev.output_bytes = (i % 2U == 0U) ? big_p2 : big_p1;
      events.push_back(ev);
    }
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(events, MakeFoldOptions(FoldMode::kBitIdentical, 64U),
                                tmp.path() / "dedup.rftf", folded);
    CHECK_TRUE(folded.Stats().logical_chunk_bytes > folded.Stats().unique_chunk_bytes);
  }

  // Mixed kNone / kVectorClock / kIntervalTreeClock and non-canonical clock bytes.
  {
    IntervalTreeClock root = IntervalTreeClock::Seed();
    IntervalTreeClock left;
    IntervalTreeClock right;
    CHECK_TRUE(root.Fork(left, right) == ClockStatus::kOk);
    CHECK_TRUE(left.Event() == ClockStatus::kOk);
    CHECK_TRUE(right.Event() == ClockStatus::kOk);
    std::vector<std::uint8_t> itc_left_bytes;
    std::vector<std::uint8_t> itc_right_bytes;
    CHECK_TRUE(left.Encode(itc_left_bytes) == ClockStatus::kOk);
    CHECK_TRUE(right.Encode(itc_right_bytes) == ClockStatus::kOk);

    VectorClock vc;
    CHECK_TRUE(vc.Tick(1U) == ClockStatus::kOk);

    std::vector<CpgEvent> mixed;
    mixed.push_back(MakeEvent(1U, 1U, 1U, CpgEventKind::kOp, "none_clk"));

    CpgEvent ev_vc = MakeEvent(2U, 1U, 2U, CpgEventKind::kOp, "vc");
    ev_vc.clock_tag = ClockTag::kVectorClock;
    ev_vc.clock_bytes = vc.Encode();
    mixed.push_back(ev_vc);

    CpgEvent ev_itc1 = MakeEvent(3U, 2U, 1U, CpgEventKind::kOp, "itc1");
    ev_itc1.clock_tag = ClockTag::kIntervalTreeClock;
    ev_itc1.clock_bytes = itc_left_bytes;
    mixed.push_back(ev_itc1);

    CpgEvent ev_itc2 = MakeEvent(4U, 3U, 1U, CpgEventKind::kOp, "itc2");
    ev_itc2.clock_tag = ClockTag::kIntervalTreeClock;
    ev_itc2.clock_bytes = itc_right_bytes;
    mixed.push_back(ev_itc2);

    // Non-canonical VC bytes (unsorted actor IDs + zero counter) and bad ITC bytes.
    CpgEvent ev_bad_vc = MakeEvent(5U, 4U, 1U, CpgEventKind::kOp, "bad_vc");
    ev_bad_vc.clock_tag = ClockTag::kVectorClock;
    ev_bad_vc.clock_bytes = {2U, 0U, 0U, 0U, 9U, 0U, 0U, 0U, 0U, 0U, 0U, 0U,
                             0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 1U, 0U, 0U, 0U,
                             0U, 0U, 0U, 0U, 1U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
    mixed.push_back(ev_bad_vc);

    CpgEvent ev_bad_itc = MakeEvent(6U, 5U, 1U, CpgEventKind::kOp, "bad_itc");
    ev_bad_itc.clock_tag = ClockTag::kIntervalTreeClock;
    ev_bad_itc.clock_bytes = {0xFFU, 0x01U, 0x02U};
    mixed.push_back(ev_bad_itc);

    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(mixed, MakeFoldOptions(), tmp.path() / "mixed_clk.rftf", folded);
    CHECK_FALSE(folded.RootSummary().clock_summary.has_comparable_bounds);
  }

  // Dangling deps and invalid traces preserved verbatim under kBitIdentical.
  {
    std::vector<CpgEvent> invalid;
    CpgEvent dup1 = MakeEvent(10U, 1U, 5U, CpgEventKind::kOp, "dup1");
    dup1.causal_deps = {999999U};
    CpgEvent dup2 = MakeEvent(10U, 1U, 2U, static_cast<CpgEventKind>(0xAAU), "dup2");
    dup2.clock_tag = static_cast<ClockTag>(0x55U);
    dup2.event_flags = 0xFFU;
    CpgEvent cyc1 = MakeEvent(20U, 2U, 1U, CpgEventKind::kOp, "cyc1");
    cyc1.causal_deps = {21U};
    CpgEvent cyc2 = MakeEvent(21U, 2U, 2U, CpgEventKind::kOp, "cyc2");
    cyc2.causal_deps = {20U};
    invalid.push_back(dup1);
    invalid.push_back(dup2);
    invalid.push_back(cyc1);
    invalid.push_back(cyc2);

    CHECK_NE(ValidateCpgDag(invalid).verdict, Verdict::kClean);
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(invalid, MakeFoldOptions(), tmp.path() / "invalid.rftf", folded);
    CHECK_EQ(folded.RootSummary().dangling_dep_count, std::uint64_t{1});
    CHECK_TRUE((folded.RootSummary().fault_flags & kFaultFlagDanglingDep) != 0U);
  }
}

void TestSemanticFoldingSoundnessAndRollups() {
  replayfold::test::ScopedTempDir tmp("replayfold_fold_sound");

  // ValidateCpgDag, CheckConsistentCut, and custom oracle preservation.
  {
    const std::vector<CpgEvent> trace = MakeRandomizedTrace(0x5011D0ULL, 180U, 4U);
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(trace, MakeFoldOptions(FoldMode::kBitIdentical, 64U),
                                tmp.path() / "sound.rftf", folded);

    std::vector<CpgEvent> unfolded;
    Diagnostic err;
    CHECK_VERDICT_EQ(folded.Unfold(unfolded, err), Verdict::kClean);

    const CpgDagValidationResult dag_orig = ValidateCpgDag(trace);
    const CpgDagValidationResult dag_unfold = ValidateCpgDag(unfolded);
    CHECK_VERDICT_EQ(dag_unfold.verdict, dag_orig.verdict);
    CHECK_EQ(dag_unfold.node_count, dag_orig.node_count);
    CHECK_EQ(dag_unfold.edge_count, dag_orig.edge_count);
    CHECK_EQ(dag_unfold.has_gaps, dag_orig.has_gaps);
    CHECK_EQ(dag_unfold.missing_dep_with_trace_gap, dag_orig.missing_dep_with_trace_gap);
    CHECK_EQ(dag_unfold.error.code, dag_orig.error.code);

    // Consistent cut (first event only) and inconsistent cut (last event only).
    const std::array<EventId, 1> good_cut = {trace.front().event_id};
    const std::array<EventId, 1> bad_cut = {trace.back().event_id};
    const CutCheckResult cut_g1 = CheckConsistentCut(trace, good_cut);
    const CutCheckResult cut_g2 = CheckConsistentCut(unfolded, good_cut);
    CHECK_CUT_EQ(cut_g2.status, cut_g1.status);
    CHECK_EQ(cut_g2.code, cut_g1.code);
    const CutCheckResult cut_b1 = CheckConsistentCut(trace, bad_cut);
    const CutCheckResult cut_b2 = CheckConsistentCut(unfolded, bad_cut);
    CHECK_CUT_EQ(cut_b2.status, cut_b1.status);
    CHECK_EQ(cut_b2.code, cut_b1.code);

    // Custom pure oracle verdict preserved.
    auto custom_oracle = [](std::span<const CpgEvent> evs) -> std::uint64_t {
      std::uint64_t acc = 0ULL;
      for (const auto& ev : evs) {
        if (ev.kind == CpgEventKind::kSyncRecv) {
          acc += ev.event_id + ev.causal_deps.size();
        }
      }
      return acc;
    };
    CHECK_EQ(custom_oracle(unfolded), custom_oracle(trace));
  }

  // Embedded kDiscontinuityGap monotonic rollup including saturating overflow.
  {
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    std::vector<CpgEvent> trace;
    trace.reserve(192U);
    for (std::size_t i = 0U; i < 192U; ++i) {
      CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U));
      if (i == 70U) {
        ev.kind = CpgEventKind::kDiscontinuityGap;
        ev.gap = MakeGap(kMax, 100U, 101U, DropReason::kRingFull);
      } else if (i == 80U) {
        ev.kind = CpgEventKind::kDiscontinuityGap;
        ev.gap = MakeGap(10U, 200U, 209U, DropReason::kPayloadOversize);
      }
      trace.push_back(ev);
    }
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(trace, MakeFoldOptions(FoldMode::kBitIdentical, 64U),
                                tmp.path() / "gaps.rftf", folded);
    CHECK_EQ(folded.LeafCount(), std::size_t{3});
    CHECK_FALSE(folded.LeafSummary(0U).has_gap);
    CHECK_EQ(folded.LeafSummary(0U).gap_event_count, std::uint64_t{0});
    CHECK_EQ(folded.LeafSummary(0U).dropped_event_count, std::uint64_t{0});
    CHECK_TRUE(folded.LeafSummary(1U).has_gap);
    CHECK_EQ(folded.LeafSummary(1U).gap_event_count, std::uint64_t{2});
    CHECK_EQ(folded.LeafSummary(1U).dropped_event_count, kMax);
    CHECK_TRUE(folded.LeafSummary(1U).dropped_count_overflow);
    CHECK_FALSE(folded.LeafSummary(2U).has_gap);
    CHECK_TRUE(folded.RootSummary().has_gap);
    CHECK_EQ(folded.RootSummary().gap_event_count, std::uint64_t{2});
    CHECK_EQ(folded.RootSummary().dropped_event_count, kMax);
    CHECK_TRUE(folded.RootSummary().dropped_count_overflow);
  }

  // Single faulted event at index 5000 of 10,000 lights up exact path to root.
  {
    constexpr std::uint32_t kCallerBit = 0x00040000U;
    std::vector<CpgEvent> trace;
    trace.reserve(10000U);
    for (std::size_t i = 0U; i < 10000U; ++i) {
      trace.push_back(
          MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U)));
    }
    FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 1024U);
    opts.fault_predicate = [](const CpgEvent& ev) -> std::uint32_t {
      return ev.event_id == 5001U ? kCallerBit : 0U;
    };
    FoldedTrace folded;
    Diagnostic err;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(trace, opts, folded, err), Verdict::kClean);

    const std::size_t fault_leaf = 5000U / 1024U;  // leaf 4
    CHECK_EQ(folded.LeafCount(), std::size_t{10});
    for (std::size_t leaf = 0U; leaf < folded.LeafCount(); ++leaf) {
      const FoldBlockSummary& ls = folded.LeafSummary(leaf);
      if (leaf == fault_leaf) {
        CHECK_TRUE(ls.has_fault);
        CHECK_EQ(ls.fault_flags & kCallerBit, kCallerBit);
      } else {
        CHECK_FALSE(ls.has_fault);
        CHECK_EQ(ls.fault_flags & kFaultCallerFlagMask, std::uint32_t{0});
      }
    }
    for (std::size_t node = 0U; node < folded.NodeCount(); ++node) {
      const FoldBlockSummary& ns = folded.NodeSummary(node);
      const bool covers_5000 = (ns.start_pos <= 5000U) && (5000U < ns.start_pos + ns.event_count);
      CHECK_EQ(ns.has_fault, covers_5000);
      if (covers_5000) {
        CHECK_EQ(ns.fault_flags & kCallerBit, kCallerBit);
      } else {
        CHECK_EQ(ns.fault_flags & kFaultCallerFlagMask, std::uint32_t{0});
      }
    }
    CHECK_TRUE(folded.RootSummary().has_fault);
    CHECK_EQ(folded.RootSummary().fault_flags & kCallerBit, kCallerBit);

    // Representation independence across block_events = 64 vs 4096 and persist_full_merkle.
    MerkleTree flat;
    CHECK_VERDICT_EQ(MerkleTree::BuildFromEvents(trace, flat, err), Verdict::kClean);
    for (std::size_t bs : {std::size_t{64}, std::size_t{4096}}) {
      for (bool persist : {false, true}) {
        FoldOptions o = MakeFoldOptions(FoldMode::kBitIdentical, bs);
        o.limits.persist_full_merkle = persist;
        FoldedTrace f;
        CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(trace, o, f, err), Verdict::kClean);
        CHECK_TRUE(DigestEqual(f.MerkleRoot(), flat.Root()));
      }
    }
  }
}

void TestRandomAccessBoundsAndMerkleProofs() {
  std::vector<CpgEvent> trace;
  trace.reserve(600U);
  VectorClock vc;
  for (std::size_t i = 0U; i < 600U; ++i) {
    const ActorId actor = (i % 40U == 39U) ? ActorId{2} : ActorId{1};
    CHECK_TRUE(vc.Tick(actor) == ClockStatus::kOk);
    CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), actor, static_cast<std::uint64_t>(i + 1U),
                            CpgEventKind::kOp, (i % 5U == 0U) ? "loop_a" : "loop_b");
    ev.clock_tag = ClockTag::kVectorClock;
    ev.clock_bytes = vc.Encode();
    ev.input_bytes = {static_cast<std::uint8_t>(i & 0xFFU)};
    trace.push_back(ev);
  }

  Diagnostic err;
  for (std::size_t stride : {std::size_t{16}, std::size_t{256}}) {
    FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
    opts.limits.checkpoint_stride = stride;
    FoldedTrace folded;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(trace, opts, folded, err), Verdict::kClean);

    if (stride == 16U) {
      for (std::size_t i = 0U; i < trace.size(); ++i) {
        CpgEvent got;
        CHECK_VERDICT_EQ(folded.EventAt(static_cast<std::uint64_t>(i), got, err), Verdict::kClean);
        CHECK_TRUE(got == trace[i]);
      }
    } else {
      for (std::size_t i : {std::size_t{0}, std::size_t{1}, std::size_t{15}, std::size_t{16},
                            std::size_t{17}, std::size_t{63}, std::size_t{64}, std::size_t{127},
                            std::size_t{128}, std::size_t{255}, std::size_t{256}, std::size_t{257},
                            std::size_t{511}, std::size_t{512}, std::size_t{599}}) {
        CpgEvent got;
        CHECK_VERDICT_EQ(folded.EventAt(static_cast<std::uint64_t>(i), got, err), Verdict::kClean);
        CHECK_TRUE(got == trace[i]);
      }
    }

    // RangeUnfold across block boundaries.
    std::vector<CpgEvent> range;
    CHECK_VERDICT_EQ(folded.RangeUnfold(50U, 100U, range, err), Verdict::kClean);
    CHECK_EQ(range.size(), std::size_t{100});
    for (std::size_t i = 0U; i < range.size(); ++i) {
      CHECK_TRUE(range[i] == trace[50U + i]);
    }
    CHECK_VERDICT_EQ(folded.RangeUnfold(0U, 0U, range, err), Verdict::kClean);
    CHECK_TRUE(range.empty());

    // Bounds & overflow rejection: s == N, s + c wraparound.
    CpgEvent dummy;
    const std::uint64_t n = static_cast<std::uint64_t>(trace.size());
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    CHECK_NE(folded.EventAt(n, dummy, err), Verdict::kClean);
    CHECK_NE(folded.EventAt(kMax, dummy, err), Verdict::kClean);
    CHECK_NE(folded.RangeUnfold(n, 1U, range, err), Verdict::kClean);
    CHECK_NE(folded.RangeUnfold(kMax - 5U, 10U, range, err), Verdict::kClean);
    CHECK_NE(folded.RangeUnfold(10U, kMax, range, err), Verdict::kClean);
  }

  // Event-level Merkle inclusion proofs under persist_full_merkle = false and true.
  for (bool persist : {false, true}) {
    FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
    opts.limits.persist_full_merkle = persist;
    FoldedTrace folded;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(trace, opts, folded, err), Verdict::kClean);

    for (std::uint64_t idx : {std::uint64_t{0}, std::uint64_t{63}, std::uint64_t{64},
                              std::uint64_t{65}, std::uint64_t{127}, std::uint64_t{599}}) {
      MerkleInclusionProof proof;
      CHECK_VERDICT_EQ(folded.BuildEventMerkleProof(idx, proof, err), Verdict::kClean);
      std::vector<std::uint8_t> leaf_bytes;
      EncodeCanonicalEventLeaf(trace[static_cast<std::size_t>(idx)], leaf_bytes);
      CHECK_TRUE(MerkleTree::VerifyInclusionProof(folded.MerkleRoot(), leaf_bytes, proof));
    }
    MerkleInclusionProof oob;
    CHECK_NE(folded.BuildEventMerkleProof(static_cast<std::uint64_t>(trace.size()), oob, err),
             Verdict::kClean);
  }
}

void TestCrossingEdgeQueriesWithoutUnfolding() {
  // 6 blocks of 64 events (384 total):
  //   Block 0 [0, 64):    actor 10, strictly local causal_deps.
  //   Block 1 [64, 128):  actor 20, local deps; pos 73 (id 110) referenced by block 2.
  //   Block 2 [128, 192): actor 30, pos 137 (id 210) depends on id 110 (pos 73).
  //   Block 3 [192, 256): actor 40, pos 200 (id 309) has dangling dep 999999.
  //   Block 4 [256, 320): actor 50, seq 1..64 (id 401..464), no explicit cross-block deps.
  //   Block 5 [320, 384): actor 50, seq 65..128 (id 465..528), intra-actor continuation.
  std::vector<CpgEvent> trace;
  trace.reserve(384U);

  for (std::size_t i = 0U; i < 64U; ++i) {
    CpgEvent ev = MakeEvent(static_cast<EventId>(1U + i), 10U, static_cast<std::uint64_t>(i + 1U));
    if (i > 0U) {
      ev.causal_deps.push_back(static_cast<EventId>(i));
    }
    trace.push_back(ev);
  }
  for (std::size_t i = 0U; i < 64U; ++i) {
    CpgEvent ev =
        MakeEvent(static_cast<EventId>(101U + i), 20U, static_cast<std::uint64_t>(i + 1U));
    if (i > 0U) {
      ev.causal_deps.push_back(static_cast<EventId>(100U + i));
    }
    trace.push_back(ev);
  }
  for (std::size_t i = 0U; i < 64U; ++i) {
    CpgEvent ev =
        MakeEvent(static_cast<EventId>(201U + i), 30U, static_cast<std::uint64_t>(i + 1U));
    if (i == 9U) {
      ev.causal_deps.push_back(110U);  // pos 73 -> pos 137
    }
    trace.push_back(ev);
  }
  for (std::size_t i = 0U; i < 64U; ++i) {
    CpgEvent ev =
        MakeEvent(static_cast<EventId>(301U + i), 40U, static_cast<std::uint64_t>(i + 1U));
    if (i == 8U) {
      ev.causal_deps.push_back(999999U);  // pos 200 dangling
    }
    trace.push_back(ev);
  }
  for (std::size_t i = 0U; i < 128U; ++i) {
    trace.push_back(
        MakeEvent(static_cast<EventId>(401U + i), 50U, static_cast<std::uint64_t>(i + 1U)));
  }

  FoldedTrace folded;
  Diagnostic err;
  CHECK_VERDICT_EQ(
      FoldedTrace::FoldEvents(trace, MakeFoldOptions(FoldMode::kBitIdentical, 64U), folded, err),
      Verdict::kClean);

  bool has_ext = true;
  std::vector<CrossEdge> edges;

  // Block 0: strictly block-local loop.
  CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(0U, 64U, has_ext, err), Verdict::kClean);
  CHECK_FALSE(has_ext);
  CHECK_VERDICT_EQ(folded.QueryCrossingEdges(0U, 64U, false, edges, err), Verdict::kClean);
  CHECK_TRUE(edges.empty());
  CHECK_VERDICT_EQ(folded.QueryCrossingEdges(0U, 64U, true, edges, err), Verdict::kClean);
  CHECK_TRUE(edges.empty());

  // Block 1 and Block 2 individually cross; union [64, 128) covers both endpoints!
  const CrossEdge expected_cross{110U, 73U, 210U, 137U};
  CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(64U, 64U, has_ext, err), Verdict::kClean);
  CHECK_TRUE(has_ext);
  CHECK_VERDICT_EQ(folded.QueryCrossingEdges(64U, 64U, false, edges, err), Verdict::kClean);
  CHECK_EQ(edges.size(), std::size_t{1});
  if (edges.size() == 1U) {
    CHECK_TRUE(edges[0] == expected_cross);
  }

  CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(128U, 64U, has_ext, err), Verdict::kClean);
  CHECK_TRUE(has_ext);
  CHECK_VERDICT_EQ(folded.QueryCrossingEdges(128U, 64U, false, edges, err), Verdict::kClean);
  CHECK_EQ(edges.size(), std::size_t{1});
  if (edges.size() == 1U) {
    CHECK_TRUE(edges[0] == expected_cross);
  }

  CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(64U, 128U, has_ext, err), Verdict::kClean);
  CHECK_FALSE(has_ext);
  CHECK_VERDICT_EQ(folded.QueryCrossingEdges(64U, 128U, false, edges, err), Verdict::kClean);
  CHECK_TRUE(edges.empty());

  // Block 3: dangling dep reported as external crossing edge.
  CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(192U, 64U, has_ext, err), Verdict::kClean);
  CHECK_TRUE(has_ext);
  CHECK_VERDICT_EQ(folded.QueryCrossingEdges(192U, 64U, false, edges, err), Verdict::kClean);
  CHECK_EQ(edges.size(), std::size_t{1});
  if (edges.size() == 1U) {
    const CrossEdge expected_dangling{999999U, kFoldMissingPos, 309U, 200U};
    CHECK_TRUE(edges[0] == expected_dangling);
  }

  // Block 4: no explicit causal_deps crossing, but include_program_order surfaces 464 -> 465.
  CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(256U, 64U, has_ext, err), Verdict::kClean);
  CHECK_FALSE(has_ext);
  CHECK_VERDICT_EQ(folded.QueryCrossingEdges(256U, 64U, false, edges, err), Verdict::kClean);
  CHECK_TRUE(edges.empty());
  CHECK_VERDICT_EQ(folded.QueryCrossingEdges(256U, 64U, true, edges, err), Verdict::kClean);
  CHECK_EQ(edges.size(), std::size_t{1});
  if (edges.size() == 1U) {
    const CrossEdge expected_po{464U, 319U, 465U, 320U};
    CHECK_TRUE(edges[0] == expected_po);
  }
}

void TestObservationalEquivalence() {
  // Invalid DAG rejected.
  {
    std::vector<CpgEvent> cyclic;
    CpgEvent a = MakeEvent(1U, 1U, 1U);
    a.causal_deps = {2U};
    CpgEvent b = MakeEvent(2U, 2U, 1U);
    b.causal_deps = {1U};
    cyclic.push_back(a);
    cyclic.push_back(b);
    FoldedTrace out;
    Diagnostic err;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(
                         cyclic, MakeFoldOptions(FoldMode::kObservationalEquivalence), out, err),
                     Verdict::kInvalidHistory);
  }

  // Valid DAG with out-of-order IDs, metadata event, snapshots, and a gap.
  std::vector<CpgEvent> trace;
  CpgEvent a1 = MakeEvent(100U, 1U, 1U, CpgEventKind::kOp, "a1");
  a1.input_bytes = ToBytes("in1");
  a1.output_bytes = ToBytes("out1");
  a1.event_flags = replayfold::kCpgFlagHasStateSnapshot;
  a1.state_snapshot_bytes = ToBytes("snap1");
  CpgEvent a2 = MakeEvent(50U, 1U, 2U, CpgEventKind::kOp, "a2");
  a2.causal_deps = {100U};
  a2.event_flags = replayfold::kCpgFlagHasStateSnapshot;
  a2.state_snapshot_bytes = ToBytes("snap2");
  CpgEvent b1 = MakeEvent(200U, 2U, 1U, CpgEventKind::kSyncRecv, "b1");
  b1.causal_deps = {100U};
  b1.input_bytes = ToBytes("in2");
  b1.output_bytes = ToBytes("out2");
  b1.event_flags = replayfold::kCpgFlagHasStateSnapshot;
  b1.state_snapshot_bytes = ToBytes("snap3");
  CpgEvent meta = MakeEvent(300U, 3U, 1U, CpgEventKind::kMetadata, "meta");
  meta.event_flags = replayfold::kCpgFlagHasStateSnapshot;
  meta.state_snapshot_bytes = ToBytes("msnap");
  CpgEvent g_pre = MakeEvent(400U, 4U, 1U, CpgEventKind::kOp, "pre");
  CpgEvent g_ev = MakeEvent(401U, 4U, 2U, CpgEventKind::kDiscontinuityGap, "gap");
  g_ev.gap = MakeGap(1U, 2U, 2U, DropReason::kRingFull);
  CpgEvent g_post = MakeEvent(402U, 4U, 3U, CpgEventKind::kOp, "post");

  trace.push_back(b1);
  trace.push_back(meta);
  trace.push_back(a2);
  trace.push_back(a1);
  trace.push_back(g_pre);
  trace.push_back(g_ev);
  trace.push_back(g_post);
  CHECK_VERDICT_EQ(ValidateCpgDag(trace).verdict, Verdict::kClean);

  // Without drop opt-ins: keeps metadata and snapshots, still flags lossy canonicalized.
  {
    FoldOptions opts = MakeFoldOptions(FoldMode::kObservationalEquivalence);
    FoldedTrace obs;
    Diagnostic err;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(trace, opts, obs, err), Verdict::kClean);
    CHECK_EQ(obs.Mode(), FoldMode::kObservationalEquivalence);
    CHECK_FALSE(obs.Stats().bit_identical);
    CHECK_TRUE((obs.FeatureFlags() & kFoldFlagLossyCanonicalized) != 0U);
    CHECK_EQ(obs.FeatureFlags() & kFoldFlagDropMetadata, std::uint32_t{0});
    CHECK_EQ(obs.FeatureFlags() & kFoldFlagDropSnapshots, std::uint32_t{0});

    std::vector<CpgEvent> unfolded;
    CHECK_VERDICT_EQ(obs.Unfold(unfolded, err), Verdict::kClean);
    CHECK_EQ(unfolded.size(), trace.size());
    bool saw_meta = false;
    bool saw_snap = false;
    for (std::size_t i = 0U; i < unfolded.size(); ++i) {
      CHECK_EQ(unfolded[i].event_id, unfolded[0].event_id + static_cast<EventId>(i));
      if (unfolded[i].kind == CpgEventKind::kMetadata) {
        saw_meta = true;
      }
      if (!unfolded[i].state_snapshot_bytes.empty()) {
        saw_snap = true;
      }
    }
    CHECK_TRUE(saw_meta);
    CHECK_TRUE(saw_snap);
  }

  // With both drop opt-ins: drops metadata and snapshots, preserves semantic fields & gap.
  {
    FoldOptions opts = MakeFoldOptions(FoldMode::kObservationalEquivalence);
    opts.drop_metadata_events = true;
    opts.drop_state_snapshots = true;
    FoldedTrace obs;
    Diagnostic err;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(trace, opts, obs, err), Verdict::kClean);
    CHECK_FALSE(obs.Stats().bit_identical);
    CHECK_TRUE((obs.FeatureFlags() & kFoldFlagLossyCanonicalized) != 0U);
    CHECK_TRUE((obs.FeatureFlags() & kFoldFlagDropMetadata) != 0U);
    CHECK_TRUE((obs.FeatureFlags() & kFoldFlagDropSnapshots) != 0U);

    std::vector<CpgEvent> unfolded;
    CHECK_VERDICT_EQ(obs.Unfold(unfolded, err), Verdict::kClean);
    CHECK_EQ(unfolded.size(), trace.size() - 1U);
    CHECK_TRUE(unfolded[0].actor_id == 1U && unfolded[0].seq_in_actor == 1U &&
               unfolded[0].op_descriptor == "a1" && unfolded[0].input_bytes == ToBytes("in1") &&
               unfolded[0].output_bytes == ToBytes("out1"));
    bool saw_gap = false;
    for (const auto& ev : unfolded) {
      CHECK_NE(ev.kind, CpgEventKind::kMetadata);
      CHECK_TRUE(ev.state_snapshot_bytes.empty());
      if (ev.kind == CpgEventKind::kDiscontinuityGap) {
        saw_gap = true;
        CHECK_TRUE(ev.gap.has_value());
        CHECK_TRUE(ev.gap == g_ev.gap);
      }
    }
    CHECK_TRUE(saw_gap);
  }
}

void TestFoldedTraceDiff() {
  constexpr std::size_t kCount = 16384U;
  std::vector<CpgEvent> base;
  base.reserve(kCount);
  for (std::size_t i = 0U; i < kCount; ++i) {
    CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U));
    ev.output_bytes = {static_cast<std::uint8_t>(i & 0xFFU)};
    base.push_back(ev);
  }
  std::vector<CpgEvent> cand = base;
  cand[10000U].output_bytes[0] ^= 0x01U;

  FoldedTrace f_base;
  FoldedTrace f_cand;
  FoldedTrace f_cand_diff_bs;
  Diagnostic err;
  CHECK_VERDICT_EQ(
      FoldedTrace::FoldEvents(base, MakeFoldOptions(FoldMode::kBitIdentical, 1024U), f_base, err),
      Verdict::kClean);
  CHECK_VERDICT_EQ(
      FoldedTrace::FoldEvents(cand, MakeFoldOptions(FoldMode::kBitIdentical, 1024U), f_cand, err),
      Verdict::kClean);
  CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(cand, MakeFoldOptions(FoldMode::kBitIdentical, 256U),
                                           f_cand_diff_bs, err),
                   Verdict::kClean);

  MerkleDiffOptions opts;
  MerkleDiffResult diff_same;
  CHECK_VERDICT_EQ(FoldedTrace::Diff(f_base, f_base, opts, diff_same, err), Verdict::kClean);
  CHECK_TRUE(diff_same.identical);
  CHECK_TRUE(diff_same.ranges.empty());

  MerkleDiffResult diff_one;
  CHECK_VERDICT_EQ(FoldedTrace::Diff(f_base, f_cand, opts, diff_one, err), Verdict::kClean);
  CHECK_FALSE(diff_one.identical);
  CHECK_FALSE(diff_one.truncated);
  CHECK_EQ(diff_one.ranges.size(), std::size_t{1});
  if (diff_one.ranges.size() == 1U) {
    CHECK_EQ(diff_one.ranges[0].start, std::uint64_t{10000});
    CHECK_EQ(diff_one.ranges[0].count, std::uint64_t{1});
  }
  CHECK_TRUE(diff_one.subtrees_pruned > 0U);
  CHECK_TRUE(diff_one.node_comparisons <= 128U);

  // Different block_events sizes still find exact differing event.
  MerkleDiffResult diff_bs;
  CHECK_VERDICT_EQ(FoldedTrace::Diff(f_base, f_cand_diff_bs, opts, diff_bs, err), Verdict::kClean);
  CHECK_FALSE(diff_bs.identical);
  CHECK_EQ(diff_bs.ranges.size(), std::size_t{1});
  if (diff_bs.ranges.size() == 1U) {
    CHECK_EQ(diff_bs.ranges[0].start, std::uint64_t{10000});
    CHECK_EQ(diff_bs.ranges[0].count, std::uint64_t{1});
  }
}

void TestFoldFromReaderRftb() {
  replayfold::test::ScopedTempDir tmp("replayfold_fold_rftb");
  const std::filesystem::path rftb_path = tmp.path() / "source.rftb";

  const std::vector<CpgEvent> events = MakeRandomizedTrace(0x4F7B001ULL, 150U, 3U);
  CpgWriterOptions wopts;
  wopts.header.feature_flags = kRftbFeatVectorClock;
  wopts.header.trace_id = 0xCAFEBABEULL;
  wopts.force_overwrite = true;

  CpgStreamWriter writer;
  Diagnostic err;
  CHECK_VERDICT_EQ(writer.OpenFile(rftb_path, wopts, err), Verdict::kClean);
  for (ActorId a = 1U; a <= 3U; ++a) {
    CpgActorEntry ae;
    ae.actor_id = a;
    ae.label = "actor-" + std::to_string(a);
    CHECK_VERDICT_EQ(writer.WriteActorEntry(ae, err), Verdict::kClean);
  }
  CpgMetadataEntry me;
  me.key = "suite";
  me.value = ToBytes("test_fold");
  CHECK_VERDICT_EQ(writer.WriteMetadataEntry(me, err), Verdict::kClean);
  for (const auto& ev : events) {
    CHECK_VERDICT_EQ(writer.WriteEvent(ev, err), Verdict::kClean);
  }
  CHECK_VERDICT_EQ(writer.Finalize(false, err), Verdict::kClean);

  CpgStreamReader reader;
  CHECK_VERDICT_EQ(reader.OpenFile(rftb_path, CpgLimits{}, true, &err), Verdict::kClean);
  FoldedTrace folded;
  CHECK_VERDICT_EQ(FoldedTrace::FoldFromReader(
                       reader, MakeFoldOptions(FoldMode::kBitIdentical, 64U), folded, err),
                   Verdict::kClean);

  std::vector<CpgEvent> unfolded;
  CHECK_VERDICT_EQ(folded.Unfold(unfolded, err), Verdict::kClean);
  CHECK_TRUE(unfolded == events);

  MerkleTree flat;
  CHECK_VERDICT_EQ(MerkleTree::BuildFromEvents(events, flat, err), Verdict::kClean);
  CHECK_TRUE(DigestEqual(folded.MerkleRoot(), flat.Root()));
}

void TestUntrustedRftfDecoderAndNoClobber() {
  replayfold::test::ScopedTempDir tmp("replayfold_fold_bad");
  const std::vector<CpgEvent> trace = MakeRandomizedTrace(0xBADF00DULL, 100U, 3U);
  const FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
  FoldedTrace folded;
  Diagnostic err;
  CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(trace, opts, folded, err), Verdict::kClean);

  std::vector<std::uint8_t> good;
  CHECK_VERDICT_EQ(folded.EncodeBytes(good, err), Verdict::kClean);
  CHECK_TRUE(good.size() > kRftfHeaderBytes + kRftfTrailerBytes + 20U);

  // Sanity check baseline decode and trailer layout offsets from docs/FOLDING.md section 2.4.
  {
    FoldedTrace ok;
    CHECK_VERDICT_EQ(FoldedTrace::DecodeBytes(good, opts.limits, true, ok, err), Verdict::kClean);
    const std::size_t trailer_start = good.size() - kRftfTrailerBytes;
    CHECK_EQ(ReadLe16(good, trailer_start), std::uint16_t{0xFFFF});
    CHECK_EQ(good[good.size() - 16U], static_cast<std::uint8_t>('R'));
    CHECK_EQ(good[good.size() - 15U], static_cast<std::uint8_t>('F'));
    CHECK_EQ(good[good.size() - 14U], static_cast<std::uint8_t>('T'));
    CHECK_EQ(good[good.size() - 13U], static_cast<std::uint8_t>('E'));
  }

  auto expect_rejected = [&](const std::vector<std::uint8_t>& buf, bool verify_merkle = true) {
    FoldedTrace out;
    Diagnostic dec_err;
    CHECK_NE(FoldedTrace::DecodeBytes(buf, opts.limits, verify_merkle, out, dec_err),
             Verdict::kClean);
  };

  // Bad magic (with recomputed header CRC).
  {
    auto b = good;
    b[0] = static_cast<std::uint8_t>('X');
    RecomputeHeaderCrc(b);
    expect_rejected(b);
  }
  // Wrong format_major version (with recomputed header CRC).
  {
    auto b = good;
    WriteLe16(b, 4U, 2U);
    RecomputeHeaderCrc(b);
    expect_rejected(b);
  }
  // Unknown mandatory feature bit [0..15] (with recomputed header CRC).
  {
    auto b = good;
    b[21] |= 0x80U;  // sets bit 15
    RecomputeHeaderCrc(b);
    expect_rejected(b);
  }
  // Non-power-of-2 block_events = 100 (with recomputed header CRC).
  {
    auto b = good;
    WriteLe32(b, 32U, 100U);
    RecomputeHeaderCrc(b);
    expect_rejected(b);
  }
  // Bad CRC in header and in chunk payload.
  {
    auto b = good;
    b[10] ^= 0x01U;
    expect_rejected(b);
  }
  {
    auto b = good;
    b[kRftfHeaderBytes + 16U] ^= 0x01U;
    expect_rejected(b);
  }
  // Flipped root_state_hash in EOF trailer with valid trailer CRC32C.
  {
    auto b = good;
    const std::size_t trailer_start = b.size() - kRftfTrailerBytes;
    b[trailer_start + 16U + 24U] ^= 0x01U;
    RecomputeChunkCrc(b, trailer_start, kRftfTrailerBytes);
    expect_rejected(b, true);
  }
  // Truncations.
  for (std::size_t len :
       {std::size_t{0}, std::size_t{1}, std::size_t{32}, std::size_t{63}, std::size_t{64},
        std::size_t{80}, good.size() - kRftfTrailerBytes, good.size() - 1U}) {
    const std::vector<std::uint8_t> trunc(good.begin(),
                                          good.begin() + static_cast<std::ptrdiff_t>(len));
    expect_rejected(trunc);
  }
  // Trailing bytes.
  {
    auto b = good;
    b.push_back(0x00U);
    expect_rejected(b);
  }
  // WriteFile non-clobber without force_overwrite.
  {
    const std::filesystem::path target = tmp.path() / "existing.rftf";
    {
      std::ofstream ofs(target, std::ios::binary);
      ofs << "KEEP_ME";
    }
    CHECK_NE(folded.WriteFile(target, false, err), Verdict::kClean);
    {
      std::ifstream ifs(target, std::ios::binary);
      std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
      CHECK_EQ(content, std::string("KEEP_ME"));
    }
    CHECK_VERDICT_EQ(folded.WriteFile(target, true, err), Verdict::kClean);
    FoldedTrace reloaded;
    CHECK_VERDICT_EQ(FoldedTrace::ReadFile(target, opts.limits, true, reloaded, err),
                     Verdict::kClean);
    CHECK_TRUE(DigestEqual(reloaded.MerkleRoot(), folded.MerkleRoot()));
  }
}

void TestDictionarySaturation() {
  replayfold::test::ScopedTempDir tmp("replayfold_fold_sat");
  // Block 0 [0, 64): only 4 templates (sat_op_0..3) with 5+ repeated non-overlapping digrams
  // and no period-1 repeats so Re-Pair saturates max_rules = 4.
  // Block 1 [64, 128): 16 new ops (sat_op_4..19) saturate max_templates = 4.
  const std::array<std::size_t, 64> block0_ops = {
      0U, 1U, 2U, 3U, 1U, 3U, 0U, 2U, 3U, 1U,  // r1
      0U, 2U, 1U, 3U, 2U, 3U, 0U, 1U, 3U, 1U,  // r2
      2U, 3U, 0U, 1U, 3U, 1U, 0U, 2U, 1U, 3U,  // r3
      0U, 1U, 3U, 1U, 0U, 2U, 1U, 3U, 2U, 3U,  // r4
      1U, 3U, 0U, 1U, 2U, 3U, 0U, 2U, 3U, 1U,  // r5
      0U, 1U, 2U, 3U, 0U, 2U, 1U, 3U, 0U, 1U, 2U, 3U, 0U, 2U,
  };
  std::vector<CpgEvent> events;
  events.reserve(128U);
  for (std::size_t i = 0U; i < 128U; ++i) {
    const std::size_t op_idx = (i < 64U) ? block0_ops[i] : (4U + ((i - 64U) % 16U));
    CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U),
                            CpgEventKind::kOp, "sat_op_" + std::to_string(op_idx));
    events.push_back(ev);
  }
  FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
  opts.limits.max_loop_period = 1U;
  opts.limits.max_templates = 4U;
  opts.limits.max_rules = 4U;

  FoldedTrace folded;
  ExpectBitIdenticalRoundTrip(events, opts, tmp.path() / "sat.rftf", folded);
  const FoldStats& st = folded.Stats();
  CHECK_TRUE(st.templates_saturated);
  CHECK_TRUE(st.rules_saturated);
  CHECK_TRUE(st.unique_templates <= 4U);
  CHECK_TRUE(st.grammar_rules <= 4U);
}

void WriteLe32Test(std::uint8_t* p, std::uint32_t v) {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
}

std::uint16_t ReadLe16Test(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8U));
}

std::uint32_t ReadLe32Test(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

void TestAuditRemediations() {
  replayfold::test::ScopedTempDir tmp("replayfold_fold_audit");
  Diagnostic err;

  // 1. Critical fix: kVcSingleActorTick must not corrupt VC when base_c == 0.
  {
    std::vector<CpgEvent> events;
    replayfold::VectorClock vc0;
    for (int i = 0; i < 5; ++i) {
      CHECK_EQ(vc0.Tick(2U), ClockStatus::kOk);
    }
    replayfold::VectorClock vc1;
    CHECK_EQ(vc1.Tick(1U), ClockStatus::kOk);

    CpgEvent e0 = MakeEvent(1U, 1U, 1U, CpgEventKind::kOp, "vc_swap");
    e0.clock_tag = ClockTag::kVectorClock;
    e0.clock_bytes = vc0.Encode();
    CpgEvent e1 = MakeEvent(2U, 1U, 2U, CpgEventKind::kOp, "vc_swap");
    e1.clock_tag = ClockTag::kVectorClock;
    e1.clock_bytes = vc1.Encode();
    events.push_back(std::move(e0));
    events.push_back(std::move(e1));

    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(events, MakeFoldOptions(FoldMode::kBitIdentical, 64U),
                                tmp.path() / "vc_absent_actor.rftf", folded);
  }

  // 2. High fix: >1024 unique ops & payloads under max_templates=4 must not leak or fail decode.
  {
    std::vector<CpgEvent> events;
    events.reserve(1200U);
    for (std::size_t i = 0U; i < 1200U; ++i) {
      CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U),
                              CpgEventKind::kOp, "sat_big_op_" + std::to_string(i));
      ev.input_bytes.assign(128U, static_cast<std::uint8_t>(i & 0xFFU));
      ev.input_bytes[0] = static_cast<std::uint8_t>((i >> 8U) & 0xFFU);
      events.push_back(std::move(ev));
    }
    FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
    opts.limits.max_templates = 4U;
    opts.limits.max_rules = 4U;
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(events, opts, tmp.path() / "sat_big.rftf", folded);
    CHECK_TRUE(folded.Stats().templates_saturated);
    CHECK_TRUE(folded.Stats().unique_templates <= 4U);
  }

  // 3. High fix: forged leaf summary (valid CRC32C, valid Merkle root) and bad lossy flag rejected.
  {
    std::vector<CpgEvent> events;
    for (std::size_t i = 0U; i < 64U; ++i) {
      events.push_back(MakeEvent(static_cast<EventId>(i + 1U), 1U,
                                 static_cast<std::uint64_t>(i + 1U), CpgEventKind::kOp, "clean"));
    }
    FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
    FoldedTrace folded;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(events, opts, folded, err), Verdict::kClean);
    std::vector<std::uint8_t> rftf;
    CHECK_VERDICT_EQ(folded.EncodeBytes(rftf, err), Verdict::kClean);

    // 3a: flip kFoldFlagLossyCanonicalized in header with recomputed header CRC.
    std::vector<std::uint8_t> bad_flag = rftf;
    WriteLe32Test(bad_flag.data() + 20U, ReadLe32Test(bad_flag.data() + 20U) | 1U);
    WriteLe32Test(bad_flag.data() + 60U, replayfold::CpgComputeCrc32c(
                                             std::span<const std::uint8_t>(bad_flag.data(), 60U)));
    FoldedTrace dec;
    CHECK_VERDICT_EQ(FoldedTrace::DecodeBytes(bad_flag, opts.limits, true, dec, err),
                     Verdict::kMalformedInput);

    // 3b: locate kBlocks chunk, flip has_gap (offset 4+32+32=68 in payload), recompute chunk CRC.
    std::vector<std::uint8_t> bad_sum = rftf;
    std::size_t pos = replayfold::kRftfHeaderBytes;
    bool patched = false;
    while (pos + 20U <= bad_sum.size()) {
      const std::uint16_t ct = ReadLe16Test(bad_sum.data() + pos);
      const std::uint32_t pl = ReadLe32Test(bad_sum.data() + pos + 4U);
      if (ct == static_cast<std::uint16_t>(replayfold::RftfChunkType::kBlocks)) {
        bad_sum[pos + 16U + 68U] = 1U;  // forge has_gap = true
        const std::uint32_t crc = replayfold::CpgComputeCrc32c(
            std::span<const std::uint8_t>(bad_sum.data() + pos, 16U + pl));
        WriteLe32Test(bad_sum.data() + pos + 16U + pl, crc);
        patched = true;
        break;
      }
      pos += 16U + pl + 4U;
    }
    CHECK_TRUE(patched);
    CHECK_VERDICT_EQ(FoldedTrace::DecodeBytes(bad_sum, opts.limits, true, dec, err),
                     Verdict::kMalformedInput);
  }

  // 4. High fix: sub-leaf intra-leaf crossing edge query & partial-leaf program-order accuracy.
  {
    std::vector<CpgEvent> events;
    events.reserve(128U);
    for (std::size_t i = 0U; i < 128U; ++i) {
      const ActorId aid = (i == 60U) ? 2U : 1U;
      CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), aid, static_cast<std::uint64_t>(i + 1U),
                              CpgEventKind::kOp, "sub");
      if (i == 1U) {
        ev.causal_deps = {1U};
      }
      events.push_back(std::move(ev));
    }
    FoldedTrace folded;
    CHECK_VERDICT_EQ(
        FoldedTrace::FoldEvents(events, MakeFoldOptions(FoldMode::kBitIdentical, 64U), folded, err),
        Verdict::kClean);

    bool has_ext = false;
    CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(1U, 1U, has_ext, err), Verdict::kClean);
    CHECK_TRUE(has_ext);
    std::vector<CrossEdge> edges;
    CHECK_VERDICT_EQ(folded.QueryCrossingEdges(1U, 1U, false, edges, err), Verdict::kClean);
    CHECK_EQ(edges.size(), std::size_t{1});
    if (edges.size() == 1U) {
      CHECK_EQ(edges[0].src_pos, std::uint64_t{0});
      CHECK_EQ(edges[0].dst_pos, std::uint64_t{1});
    }

    // Query [0, 61) ends on actor 2 at pos 60; actor 1's last event inside [0, 61) is pos 59 (not
    // 60).
    CHECK_VERDICT_EQ(folded.QueryCrossingEdges(0U, 61U, true, edges, err), Verdict::kClean);
    bool found_actor1_out = false;
    for (const CrossEdge& e : edges) {
      CHECK_NE(e.src_pos, std::uint64_t{60});  // Actor 2 has no event in leaf 1.
      if (e.src_pos == 59ULL && e.dst_pos == 61ULL) {
        found_actor1_out = true;
      }
    }
    CHECK_TRUE(found_actor1_out);
  }

  // 5. High fix: internal-node external src bounds & dangling dep exclusion from
  // inbound_cross_count.
  {
    std::vector<CpgEvent> events;
    events.reserve(192U);
    for (std::size_t i = 0U; i < 192U; ++i) {
      CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U),
                              CpgEventKind::kOp, "node_sum");
      if (i == 70U) {
        // pos 10 (event 11) is inside parent [0, 128), pos 150 (event 151) is external,
        // and 999999 is dangling.
        ev.causal_deps = {11U, 151U, 999999ULL};
      }
      events.push_back(std::move(ev));
    }
    FoldedTrace folded;
    CHECK_VERDICT_EQ(
        FoldedTrace::FoldEvents(events, MakeFoldOptions(FoldMode::kBitIdentical, 64U), folded, err),
        Verdict::kClean);
    bool found_parent = false;
    for (std::size_t ni = 0U; ni < folded.NodeCount(); ++ni) {
      const FoldBlockSummary& ns = folded.NodeSummary(ni);
      if (ns.start_pos == 0ULL && ns.event_count == 128ULL) {
        found_parent = true;
        CHECK_EQ(ns.dangling_dep_count, std::uint64_t{1});
        CHECK_EQ(ns.inbound_cross_count, std::uint64_t{1});
        CHECK_EQ(ns.min_external_src_pos, std::uint64_t{150});
        CHECK_EQ(ns.max_external_src_pos, std::uint64_t{150});
        break;
      }
    }
    CHECK_TRUE(found_parent);
  }

  // 6. High fix: FoldedTrace::Diff with max_diff_ranges == 0 must set identical=false,
  // truncated=true.
  {
    std::vector<CpgEvent> base;
    for (std::size_t i = 0U; i < 128U; ++i) {
      base.push_back(MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U),
                               CpgEventKind::kOp, "d"));
    }
    std::vector<CpgEvent> cand = base;
    cand[10].op_descriptor = "d_changed";
    FoldedTrace fa;
    FoldedTrace fb;
    CHECK_VERDICT_EQ(
        FoldedTrace::FoldEvents(base, MakeFoldOptions(FoldMode::kBitIdentical, 64U), fa, err),
        Verdict::kClean);
    CHECK_VERDICT_EQ(
        FoldedTrace::FoldEvents(cand, MakeFoldOptions(FoldMode::kBitIdentical, 64U), fb, err),
        Verdict::kClean);
    MerkleDiffOptions dopts;
    dopts.max_diff_ranges = 0U;
    MerkleDiffResult diff;
    CHECK_VERDICT_EQ(FoldedTrace::Diff(fa, fb, dopts, diff, err), Verdict::kClean);
    CHECK_FALSE(diff.identical);
    CHECK_TRUE(diff.truncated);
    CHECK_TRUE(diff.ranges.empty());
  }

  // 7. Medium fix: observational drop_metadata_events bridges A -> M(kMetadata) -> B to A -> B.
  {
    std::vector<CpgEvent> events;
    CpgEvent a = MakeEvent(10U, 1U, 1U, CpgEventKind::kOp, "a");
    CpgEvent m = MakeEvent(20U, 1U, 2U, CpgEventKind::kMetadata, "meta");
    m.causal_deps = {10U};
    CpgEvent b = MakeEvent(30U, 2U, 1U, CpgEventKind::kOp, "b");
    b.causal_deps = {20U};
    events.push_back(std::move(a));
    events.push_back(std::move(m));
    events.push_back(std::move(b));

    FoldOptions opts = MakeFoldOptions(FoldMode::kObservationalEquivalence, 64U);
    opts.drop_metadata_events = true;
    FoldedTrace folded;
    CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(events, opts, folded, err), Verdict::kClean);
    std::vector<CpgEvent> out;
    CHECK_VERDICT_EQ(folded.Unfold(out, err), Verdict::kClean);
    CHECK_EQ(out.size(), std::size_t{2});
    if (out.size() == 2U) {
      CHECK_EQ(out[0].op_descriptor, std::string("a"));
      CHECK_EQ(out[1].op_descriptor, std::string("b"));
      CHECK_EQ(out[1].causal_deps.size(), std::size_t{1});
      if (out[1].causal_deps.size() == 1U) {
        CHECK_EQ(out[1].causal_deps[0], out[0].event_id);
      }
    }
  }

  // 8. Medium fix: duplicate event_id across leaves must not produce spurious intra-leaf edges.
  {
    std::vector<CpgEvent> events;
    events.reserve(128U);
    for (std::size_t i = 0U; i < 128U; ++i) {
      EventId id = static_cast<EventId>(i + 1U);
      if (i == 0U || i == 64U) {
        id = 10U;  // Duplicate event_id in leaf 0 (pos 0) and leaf 1 (pos 64)
      }
      CpgEvent ev = MakeEvent(id, 1U, static_cast<std::uint64_t>(i + 1U), CpgEventKind::kOp, "dup");
      if (i == 65U) {
        ev.causal_deps = {10U};  // Global first-seen id_map resolves 10 -> pos 0 (leaf 0)
      }
      events.push_back(std::move(ev));
    }
    FoldedTrace folded;
    CHECK_VERDICT_EQ(
        FoldedTrace::FoldEvents(events, MakeFoldOptions(FoldMode::kBitIdentical, 64U), folded, err),
        Verdict::kClean);

    bool has_ext = false;
    CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(64U, 1U, has_ext, err), Verdict::kClean);
    CHECK_FALSE(has_ext);
    std::vector<CrossEdge> edges;
    CHECK_VERDICT_EQ(folded.QueryCrossingEdges(65U, 1U, false, edges, err), Verdict::kClean);
    CHECK_EQ(edges.size(), std::size_t{1});
    if (edges.size() == 1U) {
      CHECK_EQ(edges[0].src_event_id, std::uint64_t{10});
      CHECK_EQ(edges[0].src_pos, std::uint64_t{0});
      CHECK_EQ(edges[0].dst_pos, std::uint64_t{65});
    }
  }

  // 9. Medium fix: non-comparable mixed VC + kNone leaf clears min_vc_sum / max_vc_sum in memory.
  {
    std::vector<CpgEvent> events;
    replayfold::VectorClock vc;
    CHECK_EQ(vc.Tick(1U), ClockStatus::kOk);
    CpgEvent e0 = MakeEvent(1U, 1U, 1U, CpgEventKind::kOp, "vc");
    e0.clock_tag = ClockTag::kVectorClock;
    e0.clock_bytes = vc.Encode();
    CpgEvent e1 = MakeEvent(2U, 1U, 2U, CpgEventKind::kOp, "none");
    events.push_back(std::move(e0));
    events.push_back(std::move(e1));
    FoldedTrace folded;
    CHECK_VERDICT_EQ(
        FoldedTrace::FoldEvents(events, MakeFoldOptions(FoldMode::kBitIdentical, 64U), folded, err),
        Verdict::kClean);
    CHECK_FALSE(folded.LeafSummary(0U).clock_summary.has_comparable_bounds);
    CHECK_EQ(folded.LeafSummary(0U).clock_summary.min_vc_sum, std::uint64_t{0});
    CHECK_EQ(folded.LeafSummary(0U).clock_summary.max_vc_sum, std::uint64_t{0});
  }
}

void WriteLe64Test(std::vector<std::uint8_t>& buf, std::size_t off, std::uint64_t v) {
  for (std::size_t i = 0U; i < 8U; ++i) {
    buf[off + i] = static_cast<std::uint8_t>((v >> (i * 8U)) & 0xFFU);
  }
}

std::uint64_t ReadLe64Test(const std::vector<std::uint8_t>& buf, std::size_t off) {
  std::uint64_t v = 0ULL;
  for (std::size_t i = 0U; i < 8U; ++i) {
    v |= (static_cast<std::uint64_t>(buf[off + i]) << (i * 8U));
  }
  return v;
}

std::vector<std::uint8_t> MakePatternBytes(std::size_t len, std::uint8_t seed) {
  std::vector<std::uint8_t> out(len);
  for (std::size_t i = 0U; i < len; ++i) {
    out[i] = static_cast<std::uint8_t>((i * 29U + seed * 13U + (i >> 8U)) & 0xFFU);
  }
  return out;
}

void TestResidualPayloadsOver4096() {
  replayfold::test::ScopedTempDir tmp("replayfold_fold_res_pay");
  const std::array<std::size_t, 5> sizes = {4095U, 4096U, 4097U, 65536U, 70001U};
  std::vector<CpgEvent> events;
  events.reserve(sizes.size() * 4U);
  EventId eid = 1ULL;

  for (std::size_t si = 0U; si < sizes.size(); ++si) {
    const std::size_t sz = sizes[si];
    // Event A: input_bytes at size sz.
    CpgEvent ea = MakeEvent(eid, 1U, eid, CpgEventKind::kOp, "pay_in");
    ea.input_bytes = MakePatternBytes(sz, static_cast<std::uint8_t>(si + 1U));
    events.push_back(std::move(ea));
    ++eid;

    // Event B: same template structure as A (for >4096 B residual path), distinct payload bytes.
    CpgEvent eb = MakeEvent(eid, 1U, eid, CpgEventKind::kOp, "pay_in");
    eb.input_bytes = MakePatternBytes(sz, static_cast<std::uint8_t>(si + 51U));
    events.push_back(std::move(eb));
    ++eid;

    // Event C: output_bytes at size sz.
    CpgEvent ec = MakeEvent(eid, 2U, eid, CpgEventKind::kOp, "pay_out");
    ec.output_bytes = MakePatternBytes(sz, static_cast<std::uint8_t>(si + 101U));
    events.push_back(std::move(ec));
    ++eid;

    // Event D: state_snapshot_bytes at size sz with snapshot flag set.
    CpgEvent ed = MakeEvent(eid, 3U, eid, CpgEventKind::kCheckpoint, "pay_snap");
    ed.event_flags = replayfold::kCpgFlagHasStateSnapshot;
    ed.state_snapshot_bytes = MakePatternBytes(sz, static_cast<std::uint8_t>(si + 151U));
    events.push_back(std::move(ed));
    ++eid;
  }

  // Raise input/output limits above 64 KiB so 70,001 B odd residual payloads pass validation too.
  FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
  opts.limits.cpg_limits.max_input_bytes = 128ULL * 1024ULL;
  opts.limits.cpg_limits.max_output_bytes = 128ULL * 1024ULL;
  opts.limits.cpg_limits.max_snapshot_bytes = 128ULL * 1024ULL;

  FoldedTrace folded;
  ExpectBitIdenticalRoundTrip(events, opts, tmp.path() / "residual_payloads.rftf", folded);

  // Verify random access and range unfold preserve every byte verbatim.
  Diagnostic err;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    CpgEvent got;
    CHECK_VERDICT_EQ(folded.EventAt(static_cast<std::uint64_t>(i), got, err), Verdict::kClean);
    CHECK_TRUE(got == events[i]);
  }
  std::vector<CpgEvent> slice;
  CHECK_VERDICT_EQ(folded.RangeUnfold(8U, 8U, slice, err), Verdict::kClean);
  CHECK_EQ(slice.size(), std::size_t{8});
  for (std::size_t i = 0U; i < slice.size(); ++i) {
    CHECK_TRUE(slice[i] == events[8U + i]);
  }
}

void TestResidualCausalDepsOver8() {
  replayfold::test::ScopedTempDir tmp("replayfold_fold_res_deps");

  // Default CpgLimits (max_deps = 64): fan-ins of 9, 16, and 64 deps.
  {
    std::vector<CpgEvent> events;
    events.reserve(140U);
    for (std::size_t i = 0U; i < 130U; ++i) {
      events.push_back(MakeEvent(static_cast<EventId>(i + 1U), static_cast<ActorId>((i % 4U) + 1U),
                                 static_cast<std::uint64_t>(i + 1U), CpgEventKind::kOp, "src"));
    }
    auto add_join = [&](EventId id, std::vector<EventId> deps, std::string_view op) {
      CpgEvent ev = MakeEvent(id, 5U, id, CpgEventKind::kSyncRecv, op);
      ev.causal_deps = std::move(deps);
      events.push_back(std::move(ev));
    };

    // 9 deps (unsorted, cross-leaf).
    add_join(131U, {65U, 1U, 66U, 2U, 67U, 3U, 68U, 4U, 69U}, "join_9");
    // 16 deps sharing same template shape as another 16-dep event with different residual deps.
    std::vector<EventId> deps16a;
    std::vector<EventId> deps16b;
    for (EventId k = 1U; k <= 16U; ++k) {
      deps16a.push_back(k);
      deps16b.push_back(70U + k);
    }
    add_join(132U, deps16a, "join_16");
    add_join(133U, deps16b, "join_16");
    // 64 deps including a dangling dep and a duplicate dep (preserved verbatim in kBitIdentical).
    std::vector<EventId> deps64;
    for (EventId k = 1U; k <= 62U; ++k) {
      deps64.push_back(129U - k);
    }
    deps64.push_back(129U - 1U);  // duplicate
    deps64.push_back(999999ULL);  // dangling
    add_join(134U, deps64, "join_64");

    FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(events, opts, tmp.path() / "deps_default.rftf", folded);

    Diagnostic err;
    for (std::size_t idx = 130U; idx < events.size(); ++idx) {
      CpgEvent got;
      CHECK_VERDICT_EQ(folded.EventAt(static_cast<std::uint64_t>(idx), got, err), Verdict::kClean);
      CHECK_TRUE(got == events[idx]);
    }
    bool has_ext = false;
    CHECK_VERDICT_EQ(folded.HasExternalCausalEdge(130U, 4U, has_ext, err), Verdict::kClean);
    CHECK_TRUE(has_ext);
    std::vector<CrossEdge> cross;
    CHECK_VERDICT_EQ(folded.QueryCrossingEdges(130U, 4U, false, cross, err), Verdict::kClean);
    // deps64 contains 1 duplicate dep (preserved verbatim in EventAt above); QueryCrossingEdges
    // deduplicates identical (src_pos, dst_pos) pairs -> 9 + 16 + 16 + 63 = 104.
    CHECK_EQ(cross.size(), std::size_t{9U + 16U + 16U + 63U});
  }

  // Raised max_deps = 256: 200-dep fan-in stress across 4 leaf blocks.
  {
    std::vector<CpgEvent> events;
    events.reserve(205U);
    for (std::size_t i = 0U; i < 200U; ++i) {
      events.push_back(MakeEvent(static_cast<EventId>(i + 1U), static_cast<ActorId>((i % 8U) + 1U),
                                 static_cast<std::uint64_t>(i + 1U), CpgEventKind::kOp, "fan"));
    }
    CpgEvent join200 = MakeEvent(201U, 9U, 201U, CpgEventKind::kSyncRecv, "join_200");
    for (EventId k = 200U; k >= 1U; --k) {
      join200.causal_deps.push_back(k);
    }
    events.push_back(std::move(join200));

    FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
    opts.limits.cpg_limits.max_deps = 256U;
    FoldedTrace folded;
    ExpectBitIdenticalRoundTrip(events, opts, tmp.path() / "deps_200.rftf", folded);

    Diagnostic err;
    CpgEvent got;
    CHECK_VERDICT_EQ(folded.EventAt(200U, got, err), Verdict::kClean);
    CHECK_TRUE(got == events[200]);
  }
}

void TestChunkStoreWireCorruption() {
  // Build a 2-leaf (128-event) RFTF buffer containing kChunkStore entries (128 B and 4096 B),
  // kTemplates, kRules, kBlocks, and a cross-leaf edge so kCrossEdges (0x0106) is emitted too.
  std::vector<CpgEvent> events;
  events.reserve(128U);
  for (std::size_t i = 0U; i < 128U; ++i) {
    CpgEvent ev = MakeEvent(static_cast<EventId>(i + 1U), 1U, static_cast<std::uint64_t>(i + 1U),
                            CpgEventKind::kOp, (i % 2U == 0U) ? "small_cs" : "big_cs");
    ev.input_bytes =
        MakePatternBytes((i % 2U == 0U) ? 128U : 4096U, static_cast<std::uint8_t>((i % 2U) + 7U));
    if (i == 65U) {
      ev.causal_deps = {1U};
    }
    events.push_back(std::move(ev));
  }

  FoldOptions opts = MakeFoldOptions(FoldMode::kBitIdentical, 64U);
  FoldedTrace folded;
  Diagnostic err;
  CHECK_VERDICT_EQ(FoldedTrace::FoldEvents(events, opts, folded, err), Verdict::kClean);
  std::vector<std::uint8_t> good;
  CHECK_VERDICT_EQ(folded.EncodeBytes(good, err), Verdict::kClean);

  // Locate kChunkStore (0x0101) chunk framing.
  std::size_t cs_start = 0U;
  std::uint32_t cs_plen = 0U;
  std::uint32_t cs_rcount = 0U;
  bool found = false;
  std::size_t scan = kRftfHeaderBytes;
  while (scan + 20U <= good.size()) {
    const std::uint16_t ct = ReadLe16(good, scan);
    const std::uint32_t pl = ReadLe32Test(good.data() + scan + 4U);
    if (ct == static_cast<std::uint16_t>(replayfold::RftfChunkType::kChunkStore)) {
      cs_start = scan;
      cs_plen = pl;
      cs_rcount = ReadLe32Test(good.data() + scan + 8U);
      found = true;
      break;
    }
    scan += 16U + pl + 4U;
  }
  CHECK_TRUE(found);
  CHECK_TRUE(cs_rcount >= 2U);
  const std::size_t cs_total = 16U + cs_plen + 4U;
  const std::size_t pay = cs_start + 16U;

  auto expect_rejected = [&](const std::vector<std::uint8_t>& buf, bool verify_merkle = true,
                             std::string_view expected_code = "") {
    FoldedTrace out;
    Diagnostic dec_err;
    const Verdict v = FoldedTrace::DecodeBytes(buf, opts.limits, verify_merkle, out, dec_err);
    CHECK_NE(v, Verdict::kClean);
    CHECK_FALSE(dec_err.code.empty());
    if (!expected_code.empty()) {
      CHECK_EQ(dec_err.code, std::string(expected_code));
    }
  };

  // 1. Header bit-flips (type, flags, length, record_count, reserved) raw & with recomputed CRC.
  for (std::size_t off :
       {std::size_t{0}, std::size_t{2}, std::size_t{4}, std::size_t{8}, std::size_t{12}}) {
    auto raw = good;
    raw[cs_start + off] ^= 0x01U;
    expect_rejected(raw, true, "rftf_chunk_crc_mismatch");

    if (off == 0U || off == 4U || off == 8U || off == 12U) {
      auto recrc = good;
      recrc[cs_start + off] ^= 0x01U;
      if (off != 4U) {
        RecomputeChunkCrc(recrc, cs_start, cs_total);
      }
      expect_rejected(recrc);
    }
  }
  // Mismatched chunk flags on all known mandatory chunks AND optional kCrossEdges with valid CRC.
  {
    std::size_t pos = kRftfHeaderBytes;
    bool saw_cs = false;
    bool saw_tmpl = false;
    bool saw_rules = false;
    bool saw_blocks = false;
    bool saw_cross = false;
    while (pos + 20U <= good.size()) {
      const std::uint16_t ct = ReadLe16(good, pos);
      const std::uint32_t pl = ReadLe32Test(good.data() + pos + 4U);
      const std::size_t total = 16U + pl + 4U;
      if (ct == static_cast<std::uint16_t>(replayfold::RftfChunkType::kChunkStore)) {
        auto b = good;
        WriteLe16(b, pos + 2U, 0x0001U);
        RecomputeChunkCrc(b, pos, total);
        expect_rejected(b, true, "invalid_rftf_chunk_header");
        saw_cs = true;
      } else if (ct == static_cast<std::uint16_t>(replayfold::RftfChunkType::kTemplates)) {
        auto b = good;
        WriteLe16(b, pos + 2U, 0x0001U);
        RecomputeChunkCrc(b, pos, total);
        expect_rejected(b, true, "invalid_rftf_chunk_header");
        saw_tmpl = true;
      } else if (ct == static_cast<std::uint16_t>(replayfold::RftfChunkType::kRules)) {
        auto b = good;
        WriteLe16(b, pos + 2U, 0x0001U);
        RecomputeChunkCrc(b, pos, total);
        expect_rejected(b, true, "invalid_rftf_chunk_header");
        saw_rules = true;
      } else if (ct == static_cast<std::uint16_t>(replayfold::RftfChunkType::kBlocks)) {
        auto b = good;
        WriteLe16(b, pos + 2U, 0x0001U);
        RecomputeChunkCrc(b, pos, total);
        expect_rejected(b, true, "invalid_rftf_block");
        saw_blocks = true;
      } else if (ct == static_cast<std::uint16_t>(replayfold::RftfChunkType::kCrossEdges)) {
        auto b = good;
        WriteLe16(b, pos + 2U, 0x0002U);  // unknown flag bit on optional kCrossEdges
        RecomputeChunkCrc(b, pos, total);
        expect_rejected(b, true, "invalid_rftf_cross_edges_header");
        saw_cross = true;
      }
      pos += total;
    }
    CHECK_TRUE(saw_cs);
    CHECK_TRUE(saw_tmpl);
    CHECK_TRUE(saw_rules);
    CHECK_TRUE(saw_blocks);
    CHECK_TRUE(saw_cross);
  }

  // 2. Stored 32-byte digest bit-flip (with valid chunk CRC32C -> chunk_digest_mismatch).
  {
    auto b = good;
    b[pay + 5U] ^= 0x40U;
    RecomputeChunkCrc(b, cs_start, cs_total);
    expect_rejected(b, false, "chunk_digest_mismatch");  // must fail even with verify_merkle=false
  }

  // 3. Stored chunk payload bit-flip (raw CRC mismatch & valid CRC -> chunk_digest_mismatch).
  {
    auto raw = good;
    raw[pay + 36U + 17U] ^= 0x80U;
    expect_rejected(raw, true, "rftf_chunk_crc_mismatch");

    auto recrc = good;
    recrc[pay + 36U + 17U] ^= 0x80U;
    RecomputeChunkCrc(recrc, cs_start, cs_total);
    expect_rejected(recrc, false, "chunk_digest_mismatch");
  }

  // 4. Mutated entry length blen (blen-1, blen+1, max_chunk_bytes+1, UINT32_MAX, trailing byte).
  const std::uint32_t orig_blen = ReadLe32Test(good.data() + pay + 32U);
  for (std::uint32_t bad_blen :
       {orig_blen - 1U, orig_blen + 1U,
        static_cast<std::uint32_t>(opts.limits.chunk_store_limits.max_chunk_bytes + 1U),
        std::numeric_limits<std::uint32_t>::max()}) {
    auto b = good;
    WriteLe32(b, pay + 32U, bad_blen);
    RecomputeChunkCrc(b, cs_start, cs_total);
    expect_rejected(b, false);
  }
  {
    // Append a trailing zero byte inside kChunkStore payload and update chunk length + trailer.
    auto b = good;
    b.insert(b.begin() + static_cast<std::ptrdiff_t>(cs_start + 16U + cs_plen), 0x00U);
    WriteLe32(b, cs_start + 4U, cs_plen + 1U);
    RecomputeChunkCrc(b, cs_start, cs_total + 1U);
    const std::size_t tr = b.size() - kRftfTrailerBytes;
    WriteLe64Test(b, tr + 16U + 56U, ReadLe64Test(b, tr + 16U + 56U) + 1ULL);
    RecomputeChunkCrc(b, tr, kRftfTrailerBytes);
    expect_rejected(b, false);
  }

  // 5. Truncated tails inside and around kChunkStore.
  for (std::size_t rel :
       {std::size_t{0}, std::size_t{1}, std::size_t{8}, std::size_t{15}, std::size_t{16},
        std::size_t{17}, std::size_t{32}, std::size_t{48}, std::size_t{52}, std::size_t{64},
        static_cast<std::size_t>(16U + cs_plen - 1U), static_cast<std::size_t>(16U + cs_plen),
        static_cast<std::size_t>(16U + cs_plen + 3U)}) {
    const std::size_t trunc_len = cs_start + rel;
    if (trunc_len < good.size()) {
      const std::vector<std::uint8_t> trunc(good.begin(),
                                            good.begin() + static_cast<std::ptrdiff_t>(trunc_len));
      expect_rejected(trunc, false);
    }
  }

  // 6. Mismatched chunk framing: rcount+1, rcount-1, duplicate kChunkStore, unknown mandatory
  // chunk.
  for (std::uint32_t bad_rc : {cs_rcount + 1U, cs_rcount - 1U}) {
    auto b = good;
    WriteLe32(b, cs_start + 8U, bad_rc);
    RecomputeChunkCrc(b, cs_start, cs_total);
    expect_rejected(b, false);
  }
  {
    // Duplicate kChunkStore inserted directly after original with updated trailer counts/offset.
    auto b = good;
    const std::vector<std::uint8_t> dup_chunk(
        b.begin() + static_cast<std::ptrdiff_t>(cs_start),
        b.begin() + static_cast<std::ptrdiff_t>(cs_start + cs_total));
    b.insert(b.begin() + static_cast<std::ptrdiff_t>(cs_start + cs_total), dup_chunk.begin(),
             dup_chunk.end());
    const std::size_t tr = b.size() - kRftfTrailerBytes;
    WriteLe64Test(b, tr + 16U + 16U, ReadLe64Test(b, tr + 16U + 16U) + 1ULL);      // total_chunks
    WriteLe64Test(b, tr + 16U + 56U, ReadLe64Test(b, tr + 16U + 56U) + cs_total);  // trailer_offset
    RecomputeChunkCrc(b, tr, kRftfTrailerBytes);
    expect_rejected(b, false);
  }
  {
    // Unknown mandatory chunk (type 0x0999, flags 0) inserted before trailer.
    auto b = good;
    std::vector<std::uint8_t> unk(20U, 0U);
    WriteLe16(unk, 0U, 0x0999U);
    RecomputeChunkCrc(unk, 0U, unk.size());
    const std::size_t tr_old = b.size() - kRftfTrailerBytes;
    b.insert(b.begin() + static_cast<std::ptrdiff_t>(tr_old), unk.begin(), unk.end());
    const std::size_t tr = b.size() - kRftfTrailerBytes;
    WriteLe64Test(b, tr + 16U + 16U, ReadLe64Test(b, tr + 16U + 16U) + 1ULL);
    WriteLe64Test(b, tr + 16U + 56U, ReadLe64Test(b, tr + 16U + 56U) + unk.size());
    RecomputeChunkCrc(b, tr, kRftfTrailerBytes);
    expect_rejected(b, false);
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("round_trip_edge_cases_and_compression", TestRoundTripEdgeCasesAndCompression);
  RunTest("semantic_folding_soundness_and_rollups", TestSemanticFoldingSoundnessAndRollups);
  RunTest("random_access_bounds_and_merkle_proofs", TestRandomAccessBoundsAndMerkleProofs);
  RunTest("crossing_edge_queries_without_unfolding", TestCrossingEdgeQueriesWithoutUnfolding);
  RunTest("observational_equivalence", TestObservationalEquivalence);
  RunTest("folded_trace_diff", TestFoldedTraceDiff);
  RunTest("fold_from_reader_rftb", TestFoldFromReaderRftb);
  RunTest("untrusted_rftf_decoder_and_no_clobber", TestUntrustedRftfDecoderAndNoClobber);
  RunTest("dictionary_saturation", TestDictionarySaturation);
  RunTest("audit_remediations", TestAuditRemediations);
  RunTest("residual_payloads_over_4096", TestResidualPayloadsOver4096);
  RunTest("residual_causal_deps_over_8", TestResidualCausalDepsOver8);
  RunTest("chunk_store_wire_corruption", TestChunkStoreWireCorruption);
  return replayfold::test::SummarizeAndExitCode("test_fold");
}
