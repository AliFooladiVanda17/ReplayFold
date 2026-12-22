#include "test_harness.hpp"

#include "replayfold/causal_clock.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using replayfold::ActorId;
using replayfold::ClockStatus;
using replayfold::CutCheckResult;
using replayfold::CutEventView;
using replayfold::CutStatus;
using replayfold::EventId;
using replayfold::IntervalTreeClock;
using replayfold::IsConsistentCut;
using replayfold::ItcLimits;
using replayfold::ToString;
using replayfold::VectorClock;

constexpr std::uint64_t kU64Max = std::numeric_limits<std::uint64_t>::max();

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

void CheckClockStatus(ClockStatus actual, ClockStatus expected, const char* file, int line,
                      const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_CLOCK_STATUS failed", detail.str());
}

void CheckCutStatus(CutStatus actual, CutStatus expected, const char* file, int line,
                    const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_CUT_STATUS failed", detail.str());
}

#define CHECK_CLOCK_EQ(actual, expected) \
  CheckClockStatus((actual), (expected), __FILE__, __LINE__, #actual)
#define CHECK_CUT_EQ(actual, expected) \
  CheckCutStatus((actual), (expected), __FILE__, __LINE__, #actual)

void AppendU32Le(std::vector<std::uint8_t>& out, std::uint32_t v) {
  for (std::size_t i = 0U; i < 4U; ++i) {
    out.push_back(static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU));
  }
}

void AppendU64Le(std::vector<std::uint8_t>& out, std::uint64_t v) {
  for (std::size_t i = 0U; i < 8U; ++i) {
    out.push_back(static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU));
  }
}

void AppendUleb128(std::vector<std::uint8_t>& out, std::uint64_t v) {
  do {
    std::uint8_t b = static_cast<std::uint8_t>(v & 0x7FU);
    v >>= 7U;
    if (v != 0U) {
      b = static_cast<std::uint8_t>(b | 0x80U);
    }
    out.push_back(b);
  } while (v != 0U);
}

std::vector<std::uint8_t> EncodeVcRaw(const std::vector<std::pair<ActorId, std::uint64_t>>& pairs) {
  std::vector<std::uint8_t> bytes;
  AppendU32Le(bytes, static_cast<std::uint32_t>(pairs.size()));
  for (const auto& [actor, counter] : pairs) {
    AppendU64Le(bytes, actor);
    AppendU64Le(bytes, counter);
  }
  return bytes;
}

std::vector<std::uint8_t> MakeItcBytes(std::span<const std::uint8_t> id_bytes,
                                       std::span<const std::uint8_t> event_bytes) {
  std::vector<std::uint8_t> bytes;
  bytes.push_back(0x01U);
  bytes.insert(bytes.end(), id_bytes.begin(), id_bytes.end());
  bytes.insert(bytes.end(), event_bytes.begin(), event_bytes.end());
  return bytes;
}

// Independent brute-force cut oracle strictly following docs/CAUSAL_TRACE.md section 3.3.
CutStatus OracleConsistentCut(std::span<const CutEventView> events,
                              std::span<const EventId> cut_ids) {
  std::set<EventId> all_ids;
  bool trace_has_gap = false;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    if (!all_ids.insert(events[i].event_id).second) {
      return CutStatus::kInconsistent;
    }
    if (events[i].is_discontinuity_gap) {
      trace_has_gap = true;
    }
  }

  std::set<EventId> cut_set;
  for (EventId id : cut_ids) {
    if (!cut_set.insert(id).second) {
      return CutStatus::kInconsistent;  // Duplicate cut ID.
    }
    if (all_ids.find(id) == all_ids.end()) {
      return CutStatus::kInconsistent;  // Unknown cut ID.
    }
  }

  bool cut_contains_gap = false;
  std::set<ActorId> actors_in_cut;
  for (const auto& e : events) {
    if (cut_set.find(e.event_id) == cut_set.end()) {
      continue;
    }
    if (e.is_discontinuity_gap) {
      cut_contains_gap = true;
    }
    actors_in_cut.insert(e.actor_id);

    // Rule 2: causal-edge closure.
    for (EventId dep : e.causal_deps) {
      if (cut_set.find(dep) == cut_set.end()) {
        return CutStatus::kInconsistent;
      }
    }

    // Rule 3: program-order closure.
    for (const auto& other : events) {
      if (other.actor_id == e.actor_id && other.seq_in_actor < e.seq_in_actor &&
          cut_set.find(other.event_id) == cut_set.end()) {
        return CutStatus::kInconsistent;
      }
    }

    // Rule 4: pairwise clock happens-before closure.
    for (const auto& other : events) {
      if (e.vector_clock.has_value() && other.vector_clock.has_value() &&
          VectorClock::HappensBefore(*other.vector_clock, *e.vector_clock) &&
          cut_set.find(other.event_id) == cut_set.end()) {
        return CutStatus::kInconsistent;
      }
      if (e.itc_clock.has_value() && other.itc_clock.has_value() &&
          IntervalTreeClock::HappensBefore(*other.itc_clock, *e.itc_clock) &&
          cut_set.find(other.event_id) == cut_set.end()) {
        return CutStatus::kInconsistent;
      }
    }
  }

  bool missing_leading_seq = false;
  for (ActorId actor : actors_in_cut) {
    bool has_seq_one = false;
    for (const auto& e : events) {
      if (e.actor_id == actor &&
          (e.seq_in_actor == 1U || (e.is_discontinuity_gap && e.first_dropped_seq == 1U))) {
        has_seq_one = true;
        break;
      }
    }
    if (!has_seq_one) {
      missing_leading_seq = true;
    }
  }

  if (cut_contains_gap || missing_leading_seq || trace_has_gap) {
    return CutStatus::kConsistentWithGap;
  }
  return CutStatus::kConsistent;
}

void TestToStringNonEmpty() {
  const std::array<ClockStatus, 9> clock_statuses = {
      ClockStatus::kOk,
      ClockStatus::kInvalidActorId,
      ClockStatus::kActorLimitExceeded,
      ClockStatus::kCounterOverflow,
      ClockStatus::kOverlappingIds,
      ClockStatus::kAnonymousStamp,
      ClockStatus::kItcLimitExceeded,
      ClockStatus::kMalformedEncoding,
      ClockStatus::kNonCanonicalEncoding,
  };
  for (ClockStatus s : clock_statuses) {
    CHECK_FALSE(ToString(s).empty());
  }
  CHECK_FALSE(ToString(CutStatus::kConsistent).empty());
  CHECK_FALSE(ToString(CutStatus::kConsistentWithGap).empty());
  CHECK_FALSE(ToString(CutStatus::kInconsistent).empty());
}

void TestVectorClockBasicAndSafety() {
  VectorClock empty;
  CHECK_TRUE(empty.Empty());
  CHECK_EQ(empty.Size(), 0U);
  CHECK_EQ(empty.Get(0U), 0U);
  CHECK_EQ(empty.Get(1U), 0U);

  VectorClock vc;
  CHECK_CLOCK_EQ(vc.Tick(0U), ClockStatus::kInvalidActorId);
  CHECK_TRUE(vc.Empty());

  CHECK_CLOCK_EQ(vc.Tick(1U, /*max_actors=*/0U), ClockStatus::kActorLimitExceeded);
  CHECK_TRUE(vc.Empty());

  // Sorted sparse maintenance and max_actors enforcement with strong failure safety.
  CHECK_CLOCK_EQ(vc.Tick(5U, /*max_actors=*/2U), ClockStatus::kOk);
  CHECK_CLOCK_EQ(vc.Tick(2U, /*max_actors=*/2U), ClockStatus::kOk);
  CHECK_CLOCK_EQ(vc.Tick(2U, /*max_actors=*/2U), ClockStatus::kOk);
  const VectorClock snapshot = vc;
  CHECK_CLOCK_EQ(vc.Tick(9U, /*max_actors=*/2U), ClockStatus::kActorLimitExceeded);
  CHECK_TRUE(VectorClock::Equal(vc, snapshot));
  CHECK_EQ(vc.Size(), 2U);
  CHECK_EQ(vc.Entries()[0].first, 2U);
  CHECK_EQ(vc.Entries()[0].second, 2U);
  CHECK_EQ(vc.Entries()[1].first, 5U);
  CHECK_EQ(vc.Entries()[1].second, 1U);
  CHECK_EQ(vc.Get(9U), 0U);

  // Counter overflow on UINT64_MAX via canonical Decode.
  VectorClock maxed;
  const auto max_bytes = EncodeVcRaw({{42U, kU64Max}});
  CHECK_CLOCK_EQ(VectorClock::Decode(max_bytes, maxed), ClockStatus::kOk);
  CHECK_EQ(maxed.Get(42U), kU64Max);
  CHECK_CLOCK_EQ(maxed.Tick(42U), ClockStatus::kCounterOverflow);
  CHECK_EQ(maxed.Get(42U), kU64Max);

  // Merge strong failure safety on max_actors limit (must not partially mutate actor 2!).
  VectorClock a;
  CHECK_CLOCK_EQ(a.Tick(1U), ClockStatus::kOk);
  CHECK_CLOCK_EQ(a.Tick(2U), ClockStatus::kOk);
  VectorClock b;
  CHECK_CLOCK_EQ(b.Tick(2U), ClockStatus::kOk);
  CHECK_CLOCK_EQ(b.Tick(2U), ClockStatus::kOk);
  CHECK_CLOCK_EQ(b.Tick(2U), ClockStatus::kOk);
  CHECK_CLOCK_EQ(b.Tick(3U), ClockStatus::kOk);
  CHECK_CLOCK_EQ(b.Tick(4U), ClockStatus::kOk);

  const VectorClock a_before = a;
  CHECK_CLOCK_EQ(a.Merge(b, /*max_actors=*/3U), ClockStatus::kActorLimitExceeded);
  CHECK_TRUE(VectorClock::Equal(a, a_before));
  CHECK_EQ(a.Get(2U), 1U);
  CHECK_EQ(a.Get(3U), 0U);

  CHECK_CLOCK_EQ(a.Merge(b, /*max_actors=*/4U), ClockStatus::kOk);
  CHECK_EQ(a.Get(1U), 1U);
  CHECK_EQ(a.Get(2U), 3U);
  CHECK_EQ(a.Get(3U), 1U);
  CHECK_EQ(a.Get(4U), 1U);

  // Merge with empty and self.
  VectorClock a_copy = a;
  CHECK_CLOCK_EQ(a.Merge(empty), ClockStatus::kOk);
  CHECK_TRUE(a == a_copy);
  CHECK_CLOCK_EQ(a.Merge(a_copy), ClockStatus::kOk);
  CHECK_TRUE(a == a_copy);
  CHECK_CLOCK_EQ(a.Merge(maxed), ClockStatus::kOk);
  CHECK_EQ(a.Get(42U), kU64Max);
}

void TestVectorClockPosetAxioms() {
  std::vector<VectorClock> samples;
  samples.emplace_back();  // Empty.

  SplitMix64 rng(0x5643504F53455431ULL);
  for (std::size_t i = 0U; i < 40U; ++i) {
    VectorClock vc;
    const std::size_t ticks = 1U + rng.NextIndex(10U);
    for (std::size_t t = 0U; t < ticks; ++t) {
      const ActorId actor = 1U + rng.NextIndex(4U);
      CHECK_CLOCK_EQ(vc.Tick(actor), ClockStatus::kOk);
    }
    samples.push_back(std::move(vc));
  }

  for (const auto& x : samples) {
    CHECK_TRUE(VectorClock::Equal(x, x));
    CHECK_TRUE(VectorClock::LessOrEqual(x, x));
    CHECK_FALSE(VectorClock::HappensBefore(x, x));
    CHECK_FALSE(VectorClock::IsConcurrent(x, x));
  }

  for (std::size_t i = 0U; i < samples.size(); ++i) {
    for (std::size_t j = 0U; j < samples.size(); ++j) {
      const auto& a = samples[i];
      const auto& b = samples[j];
      const bool le_ab = VectorClock::LessOrEqual(a, b);
      const bool le_ba = VectorClock::LessOrEqual(b, a);
      const bool eq_ab = VectorClock::Equal(a, b);
      const bool hb_ab = VectorClock::HappensBefore(a, b);
      const bool cc_ab = VectorClock::IsConcurrent(a, b);
      const bool cc_ba = VectorClock::IsConcurrent(b, a);

      // Antisymmetry.
      CHECK_EQ(le_ab && le_ba, eq_ab);
      CHECK_EQ(hb_ab, le_ab && !eq_ab);
      CHECK_EQ(cc_ab, !le_ab && !le_ba);
      CHECK_EQ(cc_ab, cc_ba);
    }
  }

  // Transitivity on a representative slice.
  for (std::size_t i = 0U; i < 16U; ++i) {
    for (std::size_t j = 0U; j < 16U; ++j) {
      if (!VectorClock::LessOrEqual(samples[i], samples[j])) {
        continue;
      }
      for (std::size_t k = 0U; k < 16U; ++k) {
        if (VectorClock::LessOrEqual(samples[j], samples[k])) {
          CHECK_TRUE(VectorClock::LessOrEqual(samples[i], samples[k]));
        }
      }
    }
  }
}

void TestVectorClockCodec() {
  VectorClock empty;
  const auto empty_bytes = empty.Encode();
  CHECK_EQ(empty_bytes.size(), 4U);
  for (std::uint8_t b : empty_bytes) {
    CHECK_EQ(static_cast<unsigned>(b), 0U);
  }
  VectorClock decoded;
  CHECK_CLOCK_EQ(VectorClock::Decode(empty_bytes, decoded), ClockStatus::kOk);
  CHECK_TRUE(decoded.Empty());

  // Exact byte-by-byte LE layout verification.
  const std::vector<std::pair<ActorId, std::uint64_t>> pairs = {
      {1U, 0x0102030405060708ULL},
      {0x1122334455667788ULL, 1U},
  };
  const auto expected_bytes = EncodeVcRaw(pairs);
  CHECK_CLOCK_EQ(VectorClock::Decode(expected_bytes, decoded), ClockStatus::kOk);
  CHECK_EQ(decoded.Size(), 2U);
  CHECK_EQ(decoded.Get(1U), 0x0102030405060708ULL);
  CHECK_EQ(decoded.Get(0x1122334455667788ULL), 1U);
  CHECK_TRUE(decoded.Encode() == expected_bytes);

  // Bad lengths.
  for (std::size_t len = 0U; len < expected_bytes.size(); ++len) {
    CHECK_TRUE(VectorClock::Decode(std::span(expected_bytes.data(), len), decoded) !=
               ClockStatus::kOk);
  }
  auto trailing = expected_bytes;
  trailing.push_back(0x00U);
  CHECK_CLOCK_EQ(VectorClock::Decode(trailing, decoded), ClockStatus::kMalformedEncoding);

  // Huge count (no overflow / OOM).
  std::vector<std::uint8_t> huge_count;
  AppendU32Le(huge_count, 0xFFFFFFFFU);
  const ClockStatus huge_status = VectorClock::Decode(huge_count, decoded, /*max_actors=*/4U);
  CHECK_TRUE(huge_status == ClockStatus::kMalformedEncoding ||
             huge_status == ClockStatus::kActorLimitExceeded);

  // Exceeds max_actors.
  CHECK_CLOCK_EQ(VectorClock::Decode(expected_bytes, decoded, /*max_actors=*/1U),
                 ClockStatus::kActorLimitExceeded);

  // actor_id == 0.
  const auto zero_actor = EncodeVcRaw({{0U, 1U}});
  const ClockStatus zero_actor_status = VectorClock::Decode(zero_actor, decoded);
  CHECK_TRUE(zero_actor_status == ClockStatus::kNonCanonicalEncoding ||
             zero_actor_status == ClockStatus::kInvalidActorId);

  // counter == 0.
  const auto zero_counter = EncodeVcRaw({{1U, 0U}});
  CHECK_CLOCK_EQ(VectorClock::Decode(zero_counter, decoded), ClockStatus::kNonCanonicalEncoding);

  // Unsorted actor IDs.
  const auto unsorted = EncodeVcRaw({{5U, 1U}, {2U, 1U}});
  CHECK_CLOCK_EQ(VectorClock::Decode(unsorted, decoded), ClockStatus::kNonCanonicalEncoding);

  // Duplicate actor IDs.
  const auto duplicate = EncodeVcRaw({{5U, 1U}, {5U, 2U}});
  CHECK_CLOCK_EQ(VectorClock::Decode(duplicate, decoded), ClockStatus::kNonCanonicalEncoding);
}

void TestItcCoreOperationsAndSafety() {
  IntervalTreeClock anon_default;
  CHECK_TRUE(anon_default.IsAnonymous());

  IntervalTreeClock root = IntervalTreeClock::Seed();
  CHECK_FALSE(root.IsAnonymous());
  CHECK_EQ(root.IdNodeCount(), 1U);
  CHECK_EQ(root.EventNodeCount(), 1U);
  CHECK_TRUE(IntervalTreeClock::EqualEvent(anon_default, root));
  CHECK_FALSE(IntervalTreeClock::EqualStamp(anon_default, root));

  // Anonymous rejects Fork and Event.
  IntervalTreeClock fl;
  IntervalTreeClock fr;
  CHECK_CLOCK_EQ(anon_default.Fork(fl, fr), ClockStatus::kAnonymousStamp);
  CHECK_CLOCK_EQ(anon_default.Event(), ClockStatus::kAnonymousStamp);

  // Peek preserves sender Id and returns anonymous read-only snapshot.
  IntervalTreeClock peek = root.Peek();
  CHECK_TRUE(peek.IsAnonymous());
  CHECK_FALSE(root.IsAnonymous());
  CHECK_TRUE(IntervalTreeClock::EqualEvent(peek, root));
  CHECK_FALSE(IntervalTreeClock::EqualStamp(peek, root));

  // Fork produces disjoint non-zero Ids whose Join recovers parent exactly.
  CHECK_CLOCK_EQ(root.Fork(fl, fr), ClockStatus::kOk);
  CHECK_FALSE(fl.IsAnonymous());
  CHECK_FALSE(fr.IsAnonymous());
  CHECK_TRUE(IntervalTreeClock::EqualEvent(fl, root));
  CHECK_TRUE(IntervalTreeClock::EqualEvent(fr, root));
  CHECK_FALSE(IntervalTreeClock::EqualStamp(fl, fr));

  IntervalTreeClock rejoined_lr = fl;
  CHECK_CLOCK_EQ(rejoined_lr.Join(fr), ClockStatus::kOk);
  CHECK_TRUE(IntervalTreeClock::EqualStamp(rejoined_lr, root));

  IntervalTreeClock rejoined_rl = fr;
  CHECK_CLOCK_EQ(rejoined_rl.Join(fl), ClockStatus::kOk);
  CHECK_TRUE(IntervalTreeClock::EqualStamp(rejoined_rl, root));

  // Event strictly increases via HappensBefore and never mutates unowned intervals.
  IntervalTreeClock fl_before = fl;
  CHECK_CLOCK_EQ(fl.Event(), ClockStatus::kOk);
  CHECK_TRUE(IntervalTreeClock::HappensBefore(fl_before, fl));
  CHECK_TRUE(IntervalTreeClock::IsConcurrent(fl, fr) == false);  // fr has older Leaf(0) < fl.

  CHECK_CLOCK_EQ(fr.Event(), ClockStatus::kOk);
  CHECK_TRUE(IntervalTreeClock::IsConcurrent(fl, fr));
  CHECK_CLOCK_EQ(fl.Event(), ClockStatus::kOk);
  CHECK_TRUE(IntervalTreeClock::IsConcurrent(fl, fr));

  // Explicit kOverlappingIds rejection with strong failure safety.
  IntervalTreeClock self_copy = fl;
  CHECK_CLOCK_EQ(fl.Join(self_copy), ClockStatus::kOverlappingIds);
  CHECK_TRUE(IntervalTreeClock::EqualStamp(fl, self_copy));

  // Full-stamp send between two Seed()-derived stamps.
  IntervalTreeClock full_a = IntervalTreeClock::Seed();
  CHECK_CLOCK_EQ(full_a.Event(), ClockStatus::kOk);
  IntervalTreeClock full_b = IntervalTreeClock::Seed();
  CHECK_CLOCK_EQ(full_b.Event(), ClockStatus::kOk);
  CHECK_CLOCK_EQ(full_b.Event(), ClockStatus::kOk);
  const IntervalTreeClock full_a_before = full_a;
  CHECK_CLOCK_EQ(full_a.Join(full_b), ClockStatus::kOverlappingIds);
  CHECK_TRUE(IntervalTreeClock::EqualStamp(full_a, full_a_before));

  // Double-join of forked sibling.
  IntervalTreeClock p = IntervalTreeClock::Seed();
  IntervalTreeClock s1;
  IntervalTreeClock s2;
  CHECK_CLOCK_EQ(p.Fork(s1, s2), ClockStatus::kOk);
  CHECK_CLOCK_EQ(s2.Event(), ClockStatus::kOk);
  CHECK_CLOCK_EQ(s1.Join(s2), ClockStatus::kOk);
  const IntervalTreeClock s1_after_join = s1;
  CHECK_CLOCK_EQ(s1.Join(s2), ClockStatus::kOverlappingIds);
  CHECK_TRUE(IntervalTreeClock::EqualStamp(s1, s1_after_join));

  // Overlapping grandchild vs ancestor.
  IntervalTreeClock g0 = IntervalTreeClock::Seed();
  IntervalTreeClock gl;
  IntervalTreeClock gr;
  IntervalTreeClock gll;
  IntervalTreeClock glr;
  CHECK_CLOCK_EQ(g0.Fork(gl, gr), ClockStatus::kOk);
  CHECK_CLOCK_EQ(gl.Fork(gll, glr), ClockStatus::kOk);
  CHECK_CLOCK_EQ(gll.Event(), ClockStatus::kOk);
  CHECK_CLOCK_EQ(gr.Join(gl), ClockStatus::kOk);
  const IntervalTreeClock gr_before = gr;
  CHECK_CLOCK_EQ(gr.Join(gll), ClockStatus::kOverlappingIds);
  CHECK_TRUE(IntervalTreeClock::EqualStamp(gr, gr_before));

  // Peek transfer propagates event knowledge without transferring Id.
  IntervalTreeClock t0 = IntervalTreeClock::Seed();
  IntervalTreeClock a;
  IntervalTreeClock b;
  CHECK_CLOCK_EQ(t0.Fork(a, b), ClockStatus::kOk);
  CHECK_CLOCK_EQ(b.Event(), ClockStatus::kOk);
  IntervalTreeClock b_peek = b.Peek();
  CHECK_TRUE(b_peek.IsAnonymous());
  CHECK_CLOCK_EQ(a.Join(b_peek), ClockStatus::kOk);
  CHECK_TRUE(IntervalTreeClock::EqualEvent(a, b));
  CHECK_FALSE(IntervalTreeClock::EqualStamp(a, b));
  CHECK_CLOCK_EQ(a.Join(b), ClockStatus::kOk);
  CHECK_TRUE(IntervalTreeClock::EqualEvent(a, b));
  CHECK_EQ(a.IdNodeCount(), 1U);
}

void TestItcFillAndMinimalGrow() {
  // Fill collapses Event back to single Leaf(1) without calling Grow.
  {
    IntervalTreeClock root = IntervalTreeClock::Seed();
    IntervalTreeClock l;
    IntervalTreeClock r;
    CHECK_CLOCK_EQ(root.Fork(l, r), ClockStatus::kOk);
    CHECK_CLOCK_EQ(r.Event(), ClockStatus::kOk);
    CHECK_CLOCK_EQ(l.Join(r.Peek()), ClockStatus::kOk);
    CHECK_EQ(l.EventNodeCount(), 3U);
    CHECK_CLOCK_EQ(l.Event(), ClockStatus::kOk);
    CHECK_EQ(l.EventNodeCount(), 1U);
    CHECK_EQ(l.EventNodes()[0].kind, IntervalTreeClock::EventKind::kLeaf);
    CHECK_EQ(l.EventNodes()[0].val, 1U);
  }

  // Grow prefers shallow split (1 split, depth 1) over deep split (2 splits, depth 2).
  {
    IntervalTreeClock root = IntervalTreeClock::Seed();
    IntervalTreeClock a;
    IntervalTreeClock b;
    IntervalTreeClock a1;
    IntervalTreeClock a2;
    CHECK_CLOCK_EQ(root.Fork(a, b), ClockStatus::kOk);
    CHECK_CLOCK_EQ(a.Fork(a1, a2), ClockStatus::kOk);
    CHECK_CLOCK_EQ(a1.Join(b), ClockStatus::kOk);  // Id = ((1, 0), 1), Event = Leaf(0).
    CHECK_CLOCK_EQ(a1.Event(), ClockStatus::kOk);
    CHECK_EQ(a1.EventNodeCount(), 3U);
    const auto& en = a1.EventNodes();
    CHECK_EQ(en[0].kind, IntervalTreeClock::EventKind::kSplit);
    CHECK_EQ(en[0].val, 0U);
    CHECK_EQ(en[en[0].left].kind, IntervalTreeClock::EventKind::kLeaf);
    CHECK_EQ(en[en[0].left].val, 0U);
    CHECK_EQ(en[en[0].right].kind, IntervalTreeClock::EventKind::kLeaf);
    CHECK_EQ(en[en[0].right].val, 1U);
  }

  // Grow tie-breaks (0 splits, depth 1) over (0 splits, depth 2) when Fill is a no-op.
  {
    IntervalTreeClock root = IntervalTreeClock::Seed();
    IntervalTreeClock l;
    IntervalTreeClock r;
    IntervalTreeClock l1;
    IntervalTreeClock l2;
    CHECK_CLOCK_EQ(root.Fork(l, r), ClockStatus::kOk);
    CHECK_CLOCK_EQ(l.Fork(l1, l2), ClockStatus::kOk);
    CHECK_CLOCK_EQ(l1.Event(), ClockStatus::kOk);  // Event = (0, (0, 1, 0), 0)
    CHECK_CLOCK_EQ(r.Event(), ClockStatus::kOk);   // Event = (0, 0, 1)
    CHECK_CLOCK_EQ(l1.Join(r), ClockStatus::kOk);  // Id = ((1,0), 1), Event = (0, (0, 1, 0), 1)
    CHECK_CLOCK_EQ(l1.Event(), ClockStatus::kOk);
    const auto& en = l1.EventNodes();
    CHECK_EQ(en[0].kind, IntervalTreeClock::EventKind::kSplit);
    CHECK_EQ(en[0].val, 0U);
    CHECK_EQ(en[en[0].left].kind, IntervalTreeClock::EventKind::kSplit);
    CHECK_EQ(en[en[0].right].kind, IntervalTreeClock::EventKind::kLeaf);
    CHECK_EQ(en[en[0].right].val, 2U);
  }

  // Grow minimizes splits BEFORE depth: (0 splits, depth 2) beats (1 split, depth 1).
  {
    IntervalTreeClock root = IntervalTreeClock::Seed();
    IntervalTreeClock a;
    IntervalTreeClock b;
    IntervalTreeClock a1;
    IntervalTreeClock a2;
    IntervalTreeClock b1;
    IntervalTreeClock b2;
    CHECK_CLOCK_EQ(root.Fork(a, b), ClockStatus::kOk);
    CHECK_CLOCK_EQ(a.Fork(a1, a2), ClockStatus::kOk);
    CHECK_CLOCK_EQ(a1.Event(), ClockStatus::kOk);  // Event = (0, (0, 1, 0), 0)
    CHECK_CLOCK_EQ(b.Fork(b1, b2), ClockStatus::kOk);
    CHECK_CLOCK_EQ(a1.Join(b1), ClockStatus::kOk);  // Id = ((1,0), (1,0)), Event = (0, (0,1,0), 0)
    CHECK_CLOCK_EQ(a1.Event(), ClockStatus::kOk);
    CHECK_EQ(a1.EventNodeCount(), 5U);
    const auto& en = a1.EventNodes();
    CHECK_EQ(en[0].kind, IntervalTreeClock::EventKind::kSplit);
    CHECK_EQ(en[en[0].right].kind, IntervalTreeClock::EventKind::kLeaf);
    CHECK_EQ(en[en[0].right].val, 0U);
    const auto& left_split = en[en[0].left];
    CHECK_EQ(left_split.kind, IntervalTreeClock::EventKind::kSplit);
    CHECK_EQ(en[left_split.left].val, 2U);
    CHECK_EQ(en[left_split.right].val, 0U);
  }
}

void TestItcPosetAxiomsRandomHistory() {
  SplitMix64 rng(0x495443504F534554ULL);
  std::vector<IntervalTreeClock> active;
  std::vector<IntervalTreeClock> history;
  active.push_back(IntervalTreeClock::Seed());
  history.push_back(active[0].Peek());

  for (std::size_t step = 0U; step < 60U; ++step) {
    const std::size_t op = rng.NextIndex(4U);
    if (op == 0U || active.size() == 1U) {
      const std::size_t idx = rng.NextIndex(active.size());
      CHECK_CLOCK_EQ(active[idx].Event(), ClockStatus::kOk);
      history.push_back(active[idx].Peek());
    } else if (op == 1U && active.size() < 6U) {
      const std::size_t idx = rng.NextIndex(active.size());
      IntervalTreeClock l;
      IntervalTreeClock r;
      CHECK_CLOCK_EQ(active[idx].Fork(l, r), ClockStatus::kOk);
      active[idx] = std::move(l);
      active.push_back(std::move(r));
      history.push_back(active[idx].Peek());
    } else if (op == 2U && active.size() >= 2U) {
      const std::size_t dst = rng.NextIndex(active.size());
      const std::size_t src = (dst + 1U + rng.NextIndex(active.size() - 1U)) % active.size();
      CHECK_CLOCK_EQ(active[dst].Join(active[src].Peek()), ClockStatus::kOk);
      history.push_back(active[dst].Peek());
    } else if (active.size() >= 2U) {
      std::size_t dst = rng.NextIndex(active.size());
      std::size_t src = (dst + 1U + rng.NextIndex(active.size() - 1U)) % active.size();
      if (dst > src) {
        std::swap(dst, src);
      }
      CHECK_CLOCK_EQ(active[dst].Join(active[src]), ClockStatus::kOk);
      active.erase(active.begin() + static_cast<std::ptrdiff_t>(src));
      history.push_back(active[dst].Peek());
    }
  }

  // Rejoin all active stamps to verify full Id conservation back to Seed's Id.
  while (active.size() > 1U) {
    CHECK_CLOCK_EQ(active[0].Join(active.back()), ClockStatus::kOk);
    active.pop_back();
  }
  CHECK_EQ(active[0].IdNodeCount(), 1U);
  CHECK_FALSE(active[0].IsAnonymous());

  // Check poset axioms across history snapshots.
  const std::size_t n = std::min<std::size_t>(history.size(), 36U);
  for (std::size_t i = 0U; i < n; ++i) {
    CHECK_TRUE(IntervalTreeClock::EqualEvent(history[i], history[i]));
    CHECK_TRUE(IntervalTreeClock::LessOrEqual(history[i], history[i]));
    CHECK_FALSE(IntervalTreeClock::HappensBefore(history[i], history[i]));
    CHECK_FALSE(IntervalTreeClock::IsConcurrent(history[i], history[i]));
    for (std::size_t j = 0U; j < n; ++j) {
      const bool le_ij = IntervalTreeClock::LessOrEqual(history[i], history[j]);
      const bool le_ji = IntervalTreeClock::LessOrEqual(history[j], history[i]);
      const bool eq_ij = IntervalTreeClock::EqualEvent(history[i], history[j]);
      CHECK_EQ(le_ij && le_ji, eq_ij);
      CHECK_EQ(IntervalTreeClock::HappensBefore(history[i], history[j]), le_ij && !eq_ij);
      CHECK_EQ(IntervalTreeClock::IsConcurrent(history[i], history[j]), !le_ij && !le_ji);
    }
  }
  for (std::size_t i = 0U; i < 16U && i < n; ++i) {
    for (std::size_t j = 0U; j < 16U && j < n; ++j) {
      if (!IntervalTreeClock::LessOrEqual(history[i], history[j])) {
        continue;
      }
      for (std::size_t k = 0U; k < 16U && k < n; ++k) {
        if (IntervalTreeClock::LessOrEqual(history[j], history[k])) {
          CHECK_TRUE(IntervalTreeClock::LessOrEqual(history[i], history[k]));
        }
      }
    }
  }
}

void TestItcLifoVsFifoAndLimits() {
  // LIFO spawn/event/join: symmetric activity collapses completely to (1 Id, 1 Event);
  // child-only activity collapses Id to 1 while retaining 1 Event split (3 nodes).
  IntervalTreeClock sym_parent = IntervalTreeClock::Seed();
  for (std::size_t i = 0U; i < 500U; ++i) {
    IntervalTreeClock kept;
    IntervalTreeClock child;
    CHECK_CLOCK_EQ(sym_parent.Fork(kept, child), ClockStatus::kOk);
    CHECK_CLOCK_EQ(kept.Event(), ClockStatus::kOk);
    CHECK_CLOCK_EQ(child.Event(), ClockStatus::kOk);
    CHECK_CLOCK_EQ(kept.Join(child), ClockStatus::kOk);
    sym_parent = std::move(kept);
    CHECK_EQ(sym_parent.IdNodeCount(), 1U);
    CHECK_EQ(sym_parent.EventNodeCount(), 1U);
  }

  IntervalTreeClock parent = IntervalTreeClock::Seed();
  for (std::size_t i = 0U; i < 500U; ++i) {
    IntervalTreeClock child;
    IntervalTreeClock kept;
    CHECK_CLOCK_EQ(parent.Fork(kept, child), ClockStatus::kOk);
    CHECK_CLOCK_EQ(child.Event(), ClockStatus::kOk);
    CHECK_CLOCK_EQ(kept.Join(child), ClockStatus::kOk);
    parent = std::move(kept);
    CHECK_EQ(parent.IdNodeCount(), 1U);
    CHECK_EQ(parent.EventNodeCount(), 3U);
  }

  // Leaked / FIFO churn hits kItcLimitExceeded cleanly without mutating *this.
  ItcLimits tight;
  tight.max_depth = 6U;
  tight.max_nodes = 32U;
  IntervalTreeClock cur = IntervalTreeClock::Seed();
  bool hit_limit = false;
  for (std::size_t i = 0U; i < 64U; ++i) {
    IntervalTreeClock kept;
    IntervalTreeClock leaked;
    const IntervalTreeClock before = cur;
    const ClockStatus st = cur.Fork(kept, leaked, tight);
    if (st == ClockStatus::kItcLimitExceeded) {
      CHECK_TRUE(IntervalTreeClock::EqualStamp(cur, before));
      hit_limit = true;
      break;
    }
    CHECK_CLOCK_EQ(st, ClockStatus::kOk);
    const IntervalTreeClock leaked_before = leaked;
    const ClockStatus ev_st = leaked.Event(tight);
    if (ev_st == ClockStatus::kItcLimitExceeded) {
      CHECK_TRUE(IntervalTreeClock::EqualStamp(leaked, leaked_before));
      hit_limit = true;
      break;
    }
    CHECK_CLOCK_EQ(ev_st, ClockStatus::kOk);
    cur = std::move(kept);
  }
  CHECK_TRUE(hit_limit);
}

void TestItcCodecAndRejections() {
  // Exact Seed() encoding: version=0x01, Id=kOne(1), Event=kLeaf(0), offset=0.
  const std::vector<std::uint8_t> expected_seed = {0x01U, 0x01U, 0x00U, 0x00U};
  std::vector<std::uint8_t> encoded;
  IntervalTreeClock seed = IntervalTreeClock::Seed();
  CHECK_CLOCK_EQ(seed.Encode(encoded), ClockStatus::kOk);
  CHECK_TRUE(encoded == expected_seed);

  // Anonymous default encoding: version=0x01, Id=kZero(0), Event=kLeaf(0), offset=0.
  const std::vector<std::uint8_t> expected_anon = {0x01U, 0x00U, 0x00U, 0x00U};
  IntervalTreeClock anon;
  CHECK_CLOCK_EQ(anon.Encode(encoded), ClockStatus::kOk);
  CHECK_TRUE(encoded == expected_anon);

  // (Id=(1,0), Event=(0, 1, 0)).
  IntervalTreeClock l;
  IntervalTreeClock r;
  CHECK_CLOCK_EQ(seed.Fork(l, r), ClockStatus::kOk);
  CHECK_CLOCK_EQ(l.Event(), ClockStatus::kOk);
  CHECK_CLOCK_EQ(l.Encode(encoded), ClockStatus::kOk);
  const std::vector<std::uint8_t> expected_forked = {
      0x01U, 0x02U, 0x01U, 0x00U,                // Id: Split(1, 0)
      0x01U, 0x00U, 0x00U, 0x01U, 0x00U, 0x00U,  // Event: Split(0, Leaf(1), Leaf(0))
  };
  CHECK_TRUE(encoded == expected_forked);

  IntervalTreeClock decoded;
  CHECK_CLOCK_EQ(IntervalTreeClock::Decode(encoded, decoded), ClockStatus::kOk);
  CHECK_TRUE(IntervalTreeClock::EqualStamp(decoded, l));

  // Round-trip large uint64_t leaf (10-byte canonical ULEB128 for UINT64_MAX).
  std::vector<std::uint8_t> max_ev = {0x00U};
  AppendUleb128(max_ev, kU64Max);
  const auto max_leaf_bytes = MakeItcBytes(std::array<std::uint8_t, 1>{0x01U}, max_ev);
  CHECK_CLOCK_EQ(IntervalTreeClock::Decode(max_leaf_bytes, decoded), ClockStatus::kOk);
  CHECK_EQ(decoded.EventNodes()[0].val, kU64Max);
  CHECK_CLOCK_EQ(decoded.Encode(encoded), ClockStatus::kOk);
  CHECK_TRUE(encoded == max_leaf_bytes);
  const IntervalTreeClock before_overflow = decoded;
  CHECK_CLOCK_EQ(decoded.Event(), ClockStatus::kCounterOverflow);
  CHECK_TRUE(IntervalTreeClock::EqualStamp(decoded, before_overflow));

  // Empty, bad version, trailing byte, truncated.
  CHECK_CLOCK_EQ(IntervalTreeClock::Decode({}, decoded), ClockStatus::kMalformedEncoding);
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(std::array<std::uint8_t, 4>{0x00U, 0x01U, 0x00U, 0x00U}, decoded),
      ClockStatus::kMalformedEncoding);
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(std::array<std::uint8_t, 4>{0x02U, 0x01U, 0x00U, 0x00U}, decoded),
      ClockStatus::kMalformedEncoding);
  CHECK_CLOCK_EQ(IntervalTreeClock::Decode(
                     std::array<std::uint8_t, 5>{0x01U, 0x01U, 0x00U, 0x00U, 0x00U}, decoded),
                 ClockStatus::kMalformedEncoding);
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(std::array<std::uint8_t, 3>{0x01U, 0x01U, 0x00U}, decoded),
      ClockStatus::kMalformedEncoding);

  // Invalid Id/Event tags.
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(std::array<std::uint8_t, 4>{0x01U, 0x03U, 0x00U, 0x00U}, decoded),
      ClockStatus::kMalformedEncoding);
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(std::array<std::uint8_t, 4>{0x01U, 0x01U, 0x02U, 0x00U}, decoded),
      ClockStatus::kMalformedEncoding);

  // Non-canonical Id: Split(0, 0) and Split(1, 1).
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(MakeItcBytes(std::array<std::uint8_t, 3>{0x02U, 0x00U, 0x00U},
                                             std::array<std::uint8_t, 2>{0x00U, 0x00U}),
                                decoded),
      ClockStatus::kNonCanonicalEncoding);
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(MakeItcBytes(std::array<std::uint8_t, 3>{0x02U, 0x01U, 0x01U},
                                             std::array<std::uint8_t, 2>{0x00U, 0x00U}),
                                decoded),
      ClockStatus::kNonCanonicalEncoding);

  // Non-canonical Event: Split(n, Leaf(m), Leaf(m)).
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(
          MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                       std::array<std::uint8_t, 6>{0x01U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}),
          decoded),
      ClockStatus::kNonCanonicalEncoding);
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(
          MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                       std::array<std::uint8_t, 6>{0x01U, 0x03U, 0x00U, 0x05U, 0x00U, 0x05U}),
          decoded),
      ClockStatus::kNonCanonicalEncoding);

  // Non-canonical Event: both children val > 0.
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(
          MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                       std::array<std::uint8_t, 6>{0x01U, 0x00U, 0x00U, 0x01U, 0x00U, 0x02U}),
          decoded),
      ClockStatus::kNonCanonicalEncoding);
  CHECK_CLOCK_EQ(IntervalTreeClock::Decode(
                     MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                                  std::array<std::uint8_t, 10>{0x01U, 0x00U, 0x01U, 0x01U, 0x00U,
                                                               0x01U, 0x00U, 0x00U, 0x00U, 0x02U}),
                     decoded),
                 ClockStatus::kNonCanonicalEncoding);

  // Overlong ULEB128 (0 as 0x80 0x00, 1 as 0x81 0x00).
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                                             std::array<std::uint8_t, 3>{0x00U, 0x80U, 0x00U}),
                                decoded),
      ClockStatus::kNonCanonicalEncoding);
  CHECK_CLOCK_EQ(
      IntervalTreeClock::Decode(MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                                             std::array<std::uint8_t, 3>{0x00U, 0x81U, 0x00U}),
                                decoded),
      ClockStatus::kNonCanonicalEncoding);

  // 10th-byte overflow, 11-byte varint, unterminated varint.
  const auto overflow_10th =
      MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                   std::array<std::uint8_t, 11>{0x00U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU,
                                                0xFFU, 0xFFU, 0xFFU, 0x02U});
  const ClockStatus ov10_st = IntervalTreeClock::Decode(overflow_10th, decoded);
  CHECK_TRUE(ov10_st == ClockStatus::kMalformedEncoding ||
             ov10_st == ClockStatus::kCounterOverflow);

  const auto over_11 =
      MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                   std::array<std::uint8_t, 12>{0x00U, 0x80U, 0x80U, 0x80U, 0x80U, 0x80U, 0x80U,
                                                0x80U, 0x80U, 0x80U, 0x80U, 0x00U});
  CHECK_TRUE(IntervalTreeClock::Decode(over_11, decoded) != ClockStatus::kOk);

  CHECK_CLOCK_EQ(IntervalTreeClock::Decode(
                     MakeItcBytes(std::array<std::uint8_t, 1>{0x01U},
                                  std::array<std::uint8_t, 4>{0x00U, 0x80U, 0x80U, 0x80U}),
                     decoded),
                 ClockStatus::kMalformedEncoding);

  // Path-sum uint64_t overflow: Split(UINT64_MAX, Leaf(1), Leaf(0)).
  std::vector<std::uint8_t> path_ov = {0x01U};
  AppendUleb128(path_ov, kU64Max);
  path_ov.push_back(0x00U);
  path_ov.push_back(0x01U);
  path_ov.push_back(0x00U);
  path_ov.push_back(0x00U);
  const ClockStatus path_st =
      IntervalTreeClock::Decode(MakeItcBytes(std::array<std::uint8_t, 1>{0x01U}, path_ov), decoded);
  CHECK_TRUE(path_st == ClockStatus::kCounterOverflow ||
             path_st == ClockStatus::kMalformedEncoding);

  // Deep-tree bomb (depth = 1000, canonical left-skewed Id).
  std::vector<std::uint8_t> deep_id;
  for (std::size_t i = 0U; i < 1000U; ++i) {
    deep_id.push_back(0x02U);
  }
  deep_id.push_back(0x01U);  // Deepest left leaf.
  for (std::size_t i = 0U; i < 1000U; ++i) {
    deep_id.push_back(0x00U);  // Right sibling 0 keeps every split canonical.
  }
  const auto deep_bytes = MakeItcBytes(deep_id, std::array<std::uint8_t, 2>{0x00U, 0x00U});
  CHECK_CLOCK_EQ(IntervalTreeClock::Decode(deep_bytes, decoded), ClockStatus::kItcLimitExceeded);

  // Node-count bomb within depth (complete binary tree depth 11 -> 4095 nodes > 2048).
  std::vector<std::uint8_t> wide_id;
  std::size_t leaf_counter = 0U;
  auto build_wide = [&](auto&& self, std::size_t d) -> void {
    if (d == 11U) {
      wide_id.push_back(static_cast<std::uint8_t>((leaf_counter++ % 2U) == 0U ? 0x01U : 0x00U));
      return;
    }
    wide_id.push_back(0x02U);
    self(self, d + 1U);
    self(self, d + 1U);
  };
  build_wide(build_wide, 0U);
  const auto wide_bytes = MakeItcBytes(wide_id, std::array<std::uint8_t, 2>{0x00U, 0x00U});
  CHECK_CLOCK_EQ(IntervalTreeClock::Decode(wide_bytes, decoded), ClockStatus::kItcLimitExceeded);
}

VectorClock MakeVc(const std::vector<std::pair<ActorId, std::uint64_t>>& entries) {
  VectorClock vc;
  const auto bytes = EncodeVcRaw(entries);
  CHECK_CLOCK_EQ(VectorClock::Decode(bytes, vc), ClockStatus::kOk);
  return vc;
}

void TestConsistentCutExhaustiveAndEdgeCases() {
  // Small 3-actor, 8-event DAG: exhaustively test all 2^8 = 256 subsets against brute-force oracle.
  auto make_ev = [](EventId id, ActorId actor, std::uint64_t seq, std::vector<EventId> deps,
                    std::optional<VectorClock> vc, std::optional<IntervalTreeClock> itc,
                    bool is_gap = false, std::uint64_t first_drop = 0U) {
    CutEventView v;
    v.event_id = id;
    v.actor_id = actor;
    v.seq_in_actor = seq;
    v.is_discontinuity_gap = is_gap;
    v.first_dropped_seq = first_drop;
    v.causal_deps = std::move(deps);
    v.vector_clock = std::move(vc);
    v.itc_clock = std::move(itc);
    return v;
  };
  const std::vector<CutEventView> dag = {
      make_ev(10U, 1U, 1U, {}, MakeVc({{1U, 1U}}), std::nullopt),
      make_ev(20U, 1U, 2U, {}, MakeVc({{1U, 2U}}), std::nullopt),
      make_ev(30U, 2U, 1U, {}, MakeVc({{2U, 1U}}), std::nullopt),
      make_ev(40U, 2U, 2U, {10U}, MakeVc({{1U, 1U}, {2U, 2U}}), std::nullopt),
      make_ev(50U, 3U, 1U, {}, MakeVc({{3U, 1U}}), std::nullopt),
      make_ev(60U, 3U, 2U, {40U}, MakeVc({{1U, 1U}, {2U, 2U}, {3U, 2U}}), std::nullopt),
      make_ev(70U, 1U, 3U, {30U}, MakeVc({{1U, 3U}, {2U, 1U}}), std::nullopt),
      make_ev(80U, 2U, 3U, {}, MakeVc({{1U, 1U}, {2U, 3U}}), std::nullopt),
  };

  std::size_t consistent_count = 0U;
  std::size_t inconsistent_count = 0U;
  for (std::uint32_t mask = 0U; mask < (1U << dag.size()); ++mask) {
    std::vector<EventId> cut;
    for (std::size_t i = 0U; i < dag.size(); ++i) {
      if ((mask & (1U << i)) != 0U) {
        cut.push_back(dag[i].event_id);
      }
    }
    const CutStatus expected = OracleConsistentCut(dag, cut);
    const CutCheckResult actual = IsConsistentCut(dag, cut);
    CHECK_CUT_EQ(actual.status, expected);
    if (expected == CutStatus::kConsistent) {
      ++consistent_count;
    } else if (expected == CutStatus::kInconsistent) {
      ++inconsistent_count;
    }
  }
  CHECK_TRUE(consistent_count > 10U);
  CHECK_TRUE(inconsistent_count > 100U);

  // Concurrent VC cut {(2,0), (0,2)} vs excluded (1,1): MUST be kConsistent (no join(C) bug!).
  {
    const std::vector<CutEventView> events = {
        make_ev(1U, 1U, 1U, {}, MakeVc({{1U, 1U}}), std::nullopt),
        make_ev(2U, 1U, 2U, {}, MakeVc({{1U, 2U}}), std::nullopt),
        make_ev(3U, 2U, 1U, {}, MakeVc({{2U, 1U}}), std::nullopt),
        make_ev(4U, 2U, 2U, {}, MakeVc({{2U, 2U}}), std::nullopt),
        make_ev(5U, 3U, 1U, {1U, 3U}, MakeVc({{1U, 1U}, {2U, 1U}}), std::nullopt),
    };
    const std::array<EventId, 4> cut_ok = {1U, 2U, 3U, 4U};
    CHECK_CUT_EQ(IsConsistentCut(events, cut_ok).status, CutStatus::kConsistent);

    const std::array<EventId, 3> cut_bad = {2U, 4U, 5U};
    CHECK_CUT_EQ(IsConsistentCut(events, cut_bad).status, CutStatus::kInconsistent);
  }

  // causal_dep outside cut vs. missing causal_dep (without and with trace gap).
  {
    const std::vector<CutEventView> outside_cut = {
        make_ev(1U, 1U, 1U, {}, std::nullopt, std::nullopt),
        make_ev(2U, 2U, 1U, {1U}, std::nullopt, std::nullopt),
    };
    const std::array<EventId, 1> cut = {2U};
    const CutCheckResult res_out = IsConsistentCut(outside_cut, cut);
    CHECK_CUT_EQ(res_out.status, CutStatus::kInconsistent);
    CHECK_EQ(res_out.code, "causal_dep_outside_cut");
    CHECK_FALSE(res_out.missing_dep_with_trace_gap);
    CHECK_EQ(res_out.offending_event_id, 2U);
    CHECK_EQ(res_out.missing_or_earlier_event_id, 1U);

    const std::vector<CutEventView> no_gap = {
        make_ev(2U, 2U, 1U, {1U}, std::nullopt, std::nullopt),
    };
    const CutCheckResult res = IsConsistentCut(no_gap, cut);
    CHECK_CUT_EQ(res.status, CutStatus::kInconsistent);
    CHECK_EQ(res.code, "missing_causal_dep");
    CHECK_FALSE(res.missing_dep_with_trace_gap);
    CHECK_EQ(res.offending_event_id, 2U);
    CHECK_EQ(res.missing_or_earlier_event_id, 1U);

    const std::vector<CutEventView> with_gap = {
        make_ev(2U, 2U, 1U, {1U}, std::nullopt, std::nullopt),
        make_ev(3U, 3U, 2U, {}, std::nullopt, std::nullopt, true, 1U),
    };
    const CutCheckResult res_gap = IsConsistentCut(with_gap, cut);
    CHECK_CUT_EQ(res_gap.status, CutStatus::kInconsistent);
    CHECK_EQ(res_gap.code, "missing_causal_dep");
    CHECK_TRUE(res_gap.missing_dep_with_trace_gap);
  }

  // Missing program-order predecessor.
  {
    const std::vector<CutEventView> po_events = {
        make_ev(10U, 1U, 1U, {}, std::nullopt, std::nullopt),
        make_ev(20U, 1U, 2U, {}, std::nullopt, std::nullopt),
    };
    const std::array<EventId, 1> cut = {20U};
    const CutCheckResult res = IsConsistentCut(po_events, cut);
    CHECK_CUT_EQ(res.status, CutStatus::kInconsistent);
    CHECK_EQ(res.offending_event_id, 20U);
    CHECK_EQ(res.missing_or_earlier_event_id, 10U);
  }

  // Clock-only happens-before violation (no explicit causal_dep).
  {
    const std::vector<CutEventView> vc_events = {
        make_ev(1U, 1U, 1U, {}, MakeVc({{1U, 1U}}), std::nullopt),
        make_ev(2U, 2U, 1U, {}, MakeVc({{1U, 1U}, {2U, 1U}}), std::nullopt),
    };
    const std::array<EventId, 1> cut = {2U};
    const CutCheckResult res = IsConsistentCut(vc_events, cut);
    CHECK_CUT_EQ(res.status, CutStatus::kInconsistent);
    CHECK_EQ(res.offending_event_id, 2U);
    CHECK_EQ(res.missing_or_earlier_event_id, 1U);
  }

  // Gap inside cut -> kConsistentWithGap.
  {
    const std::vector<CutEventView> events = {
        make_ev(1U, 1U, 1U, {}, std::nullopt, std::nullopt),
        make_ev(2U, 1U, 3U, {}, std::nullopt, std::nullopt, true, 2U),
        make_ev(3U, 1U, 4U, {}, std::nullopt, std::nullopt),
    };
    const std::array<EventId, 3> cut = {1U, 2U, 3U};
    const CutCheckResult res = IsConsistentCut(events, cut);
    CHECK_CUT_EQ(res.status, CutStatus::kConsistentWithGap);
    CHECK_TRUE(res.cut_contains_gap);
  }

  // Gap on unrelated actor -> kConsistentWithGap.
  {
    const std::vector<CutEventView> events = {
        make_ev(1U, 1U, 1U, {}, std::nullopt, std::nullopt),
        make_ev(2U, 2U, 2U, {}, std::nullopt, std::nullopt, true, 2U),
    };
    const std::array<EventId, 1> cut = {1U};
    const CutCheckResult res = IsConsistentCut(events, cut);
    CHECK_CUT_EQ(res.status, CutStatus::kConsistentWithGap);
    CHECK_FALSE(res.cut_contains_gap);
    CHECK_TRUE(res.trace_has_unscoped_gap);
    // Empty cut on trace with gap is also kConsistentWithGap per spec 3.3.
    CHECK_CUT_EQ(IsConsistentCut(events, {}).status, CutStatus::kConsistentWithGap);
  }

  // Missing leading seq and invalid seq_in_actor == 0 -> kConsistentWithGap.
  {
    const std::vector<CutEventView> events = {
        make_ev(1U, 1U, 2U, {}, std::nullopt, std::nullopt),
    };
    const std::array<EventId, 1> cut = {1U};
    const CutCheckResult res = IsConsistentCut(events, cut);
    CHECK_CUT_EQ(res.status, CutStatus::kConsistentWithGap);
    CHECK_TRUE(res.missing_leading_seq);

    const std::vector<CutEventView> zero_seq = {
        make_ev(1U, 1U, 0U, {}, std::nullopt, std::nullopt),
    };
    const CutCheckResult res_zero = IsConsistentCut(zero_seq, cut);
    CHECK_CUT_EQ(res_zero.status, CutStatus::kConsistentWithGap);
    CHECK_TRUE(res_zero.missing_leading_seq);
  }

  // Duplicate cut ID, unknown cut ID, duplicate event ID in events.
  {
    const std::vector<CutEventView> events = {
        make_ev(1U, 1U, 1U, {}, std::nullopt, std::nullopt),
    };
    CHECK_CUT_EQ(IsConsistentCut(events, std::array<EventId, 2>{1U, 1U}).status,
                 CutStatus::kInconsistent);
    CHECK_CUT_EQ(IsConsistentCut(events, std::array<EventId, 1>{999U}).status,
                 CutStatus::kInconsistent);

    const std::vector<CutEventView> dup_events = {
        make_ev(1U, 1U, 1U, {}, std::nullopt, std::nullopt),
        make_ev(1U, 2U, 1U, {}, std::nullopt, std::nullopt),
    };
    CHECK_CUT_EQ(IsConsistentCut(dup_events, std::array<EventId, 1>{1U}).status,
                 CutStatus::kInconsistent);
    CHECK_CUT_EQ(IsConsistentCut({}, {}).status, CutStatus::kConsistent);
  }

  // ITC-stamped cuts (including concurrent fork cut vs joined event).
  {
    IntervalTreeClock root = IntervalTreeClock::Seed();
    IntervalTreeClock a;
    IntervalTreeClock b;
    CHECK_CLOCK_EQ(root.Fork(a, b), ClockStatus::kOk);
    CHECK_CLOCK_EQ(a.Event(), ClockStatus::kOk);
    const IntervalTreeClock a1 = a.Peek();
    CHECK_CLOCK_EQ(a.Event(), ClockStatus::kOk);
    const IntervalTreeClock a2 = a.Peek();
    CHECK_CLOCK_EQ(b.Event(), ClockStatus::kOk);
    const IntervalTreeClock b1 = b.Peek();
    CHECK_CLOCK_EQ(b.Event(), ClockStatus::kOk);
    const IntervalTreeClock b2 = b.Peek();

    IntervalTreeClock c_root = IntervalTreeClock::Seed();
    IntervalTreeClock ca;
    IntervalTreeClock cb;
    CHECK_CLOCK_EQ(c_root.Fork(ca, cb), ClockStatus::kOk);
    CHECK_CLOCK_EQ(ca.Event(), ClockStatus::kOk);
    CHECK_CLOCK_EQ(cb.Event(), ClockStatus::kOk);
    CHECK_CLOCK_EQ(ca.Join(cb.Peek()), ClockStatus::kOk);
    const IntervalTreeClock join_11 = ca.Peek();

    const std::vector<CutEventView> itc_events = {
        make_ev(1U, 1U, 1U, {}, std::nullopt, a1),      make_ev(2U, 1U, 2U, {}, std::nullopt, a2),
        make_ev(3U, 2U, 1U, {}, std::nullopt, b1),      make_ev(4U, 2U, 2U, {}, std::nullopt, b2),
        make_ev(5U, 3U, 1U, {}, std::nullopt, join_11),
    };
    CHECK_CUT_EQ(IsConsistentCut(itc_events, std::array<EventId, 4>{1U, 2U, 3U, 4U}).status,
                 CutStatus::kConsistent);
    CHECK_CUT_EQ(IsConsistentCut(itc_events, std::array<EventId, 1>{5U}).status,
                 CutStatus::kInconsistent);
    CHECK_CUT_EQ(IsConsistentCut(itc_events, std::array<EventId, 3>{1U, 3U, 5U}).status,
                 CutStatus::kConsistent);
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("to_string_non_empty", TestToStringNonEmpty);
  RunTest("vector_clock_basic_and_safety", TestVectorClockBasicAndSafety);
  RunTest("vector_clock_poset_axioms", TestVectorClockPosetAxioms);
  RunTest("vector_clock_codec", TestVectorClockCodec);
  RunTest("itc_core_operations_and_safety", TestItcCoreOperationsAndSafety);
  RunTest("itc_fill_and_minimal_grow", TestItcFillAndMinimalGrow);
  RunTest("itc_poset_axioms_random_history", TestItcPosetAxiomsRandomHistory);
  RunTest("itc_lifo_vs_fifo_and_limits", TestItcLifoVsFifoAndLimits);
  RunTest("itc_codec_and_rejections", TestItcCodecAndRejections);
  RunTest("consistent_cut_exhaustive_and_edge_cases", TestConsistentCutExhaustiveAndEdgeCases);
  return replayfold::test::SummarizeAndExitCode("test_causal_clock");
}
