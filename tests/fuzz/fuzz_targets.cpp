#include "fuzz_targets.hpp"

#include "pal.hpp"
#include "replayfold/causal_clock.hpp"
#include "replayfold/causal_reduce.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/proof_bundle.hpp"
#include "replayfold/replayfold_c.h"
#include "replayfold/types.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <istream>
#include <limits>
#include <mutex>
#include <span>
#include <streambuf>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold::fuzz {
namespace {

constexpr std::size_t kMaxFuzzBytes = 64ULL * 1024ULL;
constexpr std::size_t kMaxFuzzEvents = 256U;

class FuzzSpanStreambuf final : public std::streambuf {
public:
  FuzzSpanStreambuf(const std::uint8_t* data, std::size_t size) noexcept {
    char* begin = const_cast<char*>(reinterpret_cast<const char*>(data));
    char* end = begin + static_cast<std::ptrdiff_t>(size);
    setg(begin, begin, end);
  }

protected:
  pos_type seekoff(off_type off, std::ios_base::seekdir dir,
                   std::ios_base::openmode which) override {
    if ((which & std::ios_base::in) == 0) {
      return pos_type(off_type(-1));
    }
    const off_type total = static_cast<off_type>(egptr() - eback());
    off_type base = 0;
    if (dir == std::ios_base::beg) {
      base = 0;
    } else if (dir == std::ios_base::cur) {
      base = static_cast<off_type>(gptr() - eback());
    } else if (dir == std::ios_base::end) {
      base = total;
    } else {
      return pos_type(off_type(-1));
    }
    if (off < -base || off > total - base) {
      return pos_type(off_type(-1));
    }
    setg(eback(), eback() + base + off, egptr());
    return pos_type(base + off);
  }

  pos_type seekpos(pos_type pos, std::ios_base::openmode which) override {
    return seekoff(off_type(pos), std::ios_base::beg, which);
  }
};

[[noreturn]] void FuzzFail(const char* msg, int line) noexcept {
  std::fprintf(stderr, "FUZZ_FAIL line %d: %s\n", line, msg);
  std::fflush(stderr);
  std::abort();
}

#define RF_FUZZ_FAIL(msg) ::replayfold::fuzz::FuzzFail((msg), __LINE__)

void CheckVerdictKnown(Verdict v) noexcept {
  switch (v) {
    case Verdict::kClean:
    case Verdict::kTargetReproduced:
    case Verdict::kDifferentFailure:
    case Verdict::kInvalidHistory:
    case Verdict::kMalformedInput:
    case Verdict::kResourceExhaustion:
    case Verdict::kInternalError:
    case Verdict::kBudgetExhausted:
    case Verdict::kCancelled:
      return;
  }
  RF_FUZZ_FAIL("unknown Verdict enum value");
}

std::uint64_t ReadLe64Safe(const std::uint8_t* p, std::size_t rem) noexcept {
  std::uint64_t v = 0ULL;
  const std::size_t n = std::min<std::size_t>(rem, 8U);
  for (std::size_t i = 0U; i < n; ++i) {
    v |= static_cast<std::uint64_t>(p[i]) << (i * 8U);
  }
  return v;
}

std::uint32_t ReadLe32Safe(const std::uint8_t* p, std::size_t rem) noexcept {
  return static_cast<std::uint32_t>(ReadLe64Safe(p, std::min<std::size_t>(rem, 4U)));
}

CpgLimits TightCpgLimits() noexcept {
  CpgLimits l;
  l.max_file_bytes = kMaxFuzzBytes;
  l.max_header_bytes = 512U;
  l.max_chunk_bytes = 32ULL * 1024ULL;
  l.max_events = kMaxFuzzEvents;
  l.max_deps = 32U;
  l.max_op_bytes = 256U;
  l.max_input_bytes = 4096U;
  l.max_output_bytes = 4096U;
  l.max_snapshot_bytes = 4096U;
  l.max_clock_bytes = 512U;
  l.max_actors = 64U;
  return l;
}

FoldLimits TightFoldLimits() noexcept {
  FoldLimits l;
  l.window_events = 256U;
  l.block_events = 64U;
  l.max_loop_period = 16U;
  l.max_repair_steps_per_block = 32U;
  l.max_rule_depth = 32U;
  l.max_templates = 512U;
  l.max_rules = 1024U;
  l.checkpoint_stride = 16U;
  l.max_indexed_cross_edges = 2048U;
  l.max_events = kMaxFuzzEvents;
  l.max_summary_vc_actors = 32U;
  l.chunk_store_limits.max_chunks = 512U;
  l.chunk_store_limits.max_total_bytes = 256ULL * 1024ULL;
  l.chunk_store_limits.max_chunk_bytes = 32ULL * 1024ULL;
  l.cpg_limits = TightCpgLimits();
  return l;
}

MonitorLimits TightMonitorLimits() noexcept {
  MonitorLimits l;
  l.max_rules = 16U;
  l.max_expr_nodes = 48U;
  l.max_expr_depth = 8U;
  l.max_pending_obligations = 256U;
  l.max_fifo_entries = 256U;
  l.max_tracked_keys = 256U;
  l.max_tracked_actors = 64U;
  l.max_seen_event_ids = 512U;
  l.max_spec_bytes = 16ULL * 1024ULL;
  l.max_json_payload_bytes = 4096ULL;
  return l;
}

struct FailAllocState {
  std::atomic<std::size_t> calls{0U};
  std::atomic<std::size_t> live{0U};
  std::size_t fail_at = 0U;  // 0 = never fail
};

void* RF_CALL FuzzAlloc(void* user_data, std::size_t size, std::size_t alignment) {
  auto* st = static_cast<FailAllocState*>(user_data);
  const std::size_t idx = st->calls.fetch_add(1U, std::memory_order_relaxed) + 1U;
  if (st->fail_at != 0U && idx == st->fail_at) {
    return nullptr;
  }
  if (size == 0U) {
    size = 1U;
  }
  const std::size_t align = std::max<std::size_t>(alignment, alignof(std::max_align_t));
  const std::size_t rounded = ((size + align - 1U) / align) * align;
  void* ptr = nullptr;
#if defined(_WIN32)
  ptr = _aligned_malloc(rounded, align);
#else
  if (posix_memalign(&ptr, align, rounded) != 0) {
    ptr = nullptr;
  }
#endif
  if (ptr != nullptr) {
    st->live.fetch_add(1U, std::memory_order_relaxed);
  }
  return ptr;
}

void RF_CALL FuzzFree(void* user_data, void* ptr, std::size_t /*size*/, std::size_t /*alignment*/) {
  if (ptr == nullptr) {
    return;
  }
  auto* st = static_cast<FailAllocState*>(user_data);
  const std::size_t prev = st->live.fetch_sub(1U, std::memory_order_relaxed);
  if (prev == 0U) {
    RF_FUZZ_FAIL("FuzzFree underflow");
  }
#if defined(_WIN32)
  _aligned_free(ptr);
#else
  std::free(ptr);
#endif
}

const std::vector<CpgEvent>& BaselineRftfEvents() {
  static const std::vector<CpgEvent> kEvents = [] {
    std::vector<CpgEvent> evs;
    evs.reserve(8U);
    for (std::size_t i = 0U; i < 8U; ++i) {
      CpgEvent ev;
      ev.event_id = static_cast<EventId>(i + 1U);
      ev.actor_id = (i % 2U == 0U) ? 1ULL : 2ULL;
      ev.seq_in_actor = static_cast<std::uint64_t>((i / 2U) + 1U);
      ev.kind = CpgEventKind::kOp;
      ev.op_descriptor = "step";
      if (i > 0U) {
        ev.causal_deps.push_back(static_cast<EventId>(i));
      }
      const std::string st = "{\"n\":" + std::to_string(i) + "}";
      ev.state_snapshot_bytes.assign(st.begin(), st.end());
      ev.event_flags = kCpgFlagHasStateSnapshot;
      evs.push_back(std::move(ev));
    }
    return evs;
  }();
  return kEvents;
}

const FoldedTrace& BaselineFoldedTrace() {
  static const FoldedTrace kFolded = [] {
    FoldedTrace ft;
    FoldOptions opts;
    opts.mode = FoldMode::kBitIdentical;
    opts.limits = TightFoldLimits();
    Diagnostic err;
    const Verdict v = FoldedTrace::FoldEvents(BaselineRftfEvents(), opts, ft, err);
    if (v != Verdict::kClean) {
      std::abort();
    }
    return ft;
  }();
  return kFolded;
}

std::filesystem::path FuzzTempPath(std::string_view suffix) {
  static std::atomic<std::uint64_t> counter{0ULL};
  const auto id = counter.fetch_add(1ULL, std::memory_order_relaxed);
  const auto pid = pal::CurrentProcessId();
  return std::filesystem::temp_directory_path() / ("rf_fuzz_sdk_" + std::to_string(pid) + "_" +
                                                   std::to_string(id & 0x3U) + std::string(suffix));
}

bool WriteTempBytes(const std::filesystem::path& p, std::span<const std::uint8_t> bytes) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  if (!out) {
    return false;
  }
  if (!bytes.empty()) {
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
  out.flush();
  const bool ok = static_cast<bool>(out);
  out.close();
  if (!ok) {
    std::error_code ec;
    std::filesystem::remove(p, ec);
    return false;
  }
  return true;
}

}  // namespace

int RunFuzzCpg(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > kMaxFuzzBytes) {
    return 0;
  }

  const CpgLimits limits = TightCpgLimits();
  for (int mode = 0; mode < 2; ++mode) {
    FuzzSpanStreambuf sbuf(data, size);
    std::istream is(&sbuf);
    CpgStreamReader reader;
    Diagnostic err;
    const bool validate_ids = (mode == 1);
    const Verdict ov = reader.OpenStream(is, limits, validate_ids, &err);
    CheckVerdictKnown(ov);
    if (ov != Verdict::kClean) {
      continue;
    }
    std::vector<CpgEvent> events;
    events.reserve(16U);
    CpgEvent ev;
    for (std::size_t iter = 0U; iter < kMaxFuzzEvents + 2U; ++iter) {
      CpgReadStatus st = CpgReadStatus::kEvent;
      const Verdict nv = reader.NextEvent(ev, st, err);
      CheckVerdictKnown(nv);
      if (nv != Verdict::kClean || st == CpgReadStatus::kEndOfFile || st == CpgReadStatus::kError) {
        break;
      }
      if (st == CpgReadStatus::kEvent) {
        if (events.size() < kMaxFuzzEvents) {
          // Exercise ITC & VectorClock decode paths safely on embedded clock bytes.
          if (ev.clock_tag == ClockTag::kVectorClock && !ev.clock_bytes.empty()) {
            VectorClock vc;
            (void)VectorClock::Decode(ev.clock_bytes, vc, 32U);
          } else if (ev.clock_tag == ClockTag::kIntervalTreeClock && !ev.clock_bytes.empty()) {
            IntervalTreeClock itc;
            (void)IntervalTreeClock::Decode(ev.clock_bytes, itc, ItcLimits{32U, 64U});
          }
          events.push_back(std::move(ev));
        }
      }
    }
    if (!events.empty()) {
      const auto dag_res = ValidateCpgDag(events, limits);
      CheckVerdictKnown(dag_res.verdict);
      std::vector<EventId> cut;
      cut.reserve(std::min<std::size_t>(events.size(), 8U));
      for (std::size_t i = 0U; i < events.size() && i < 8U; ++i) {
        cut.push_back(events[i].event_id);
      }
      const auto cut_res = CheckConsistentCut(events, cut, ItcLimits{32U, 64U});
      if (cut_res.status != CutStatus::kConsistent &&
          cut_res.status != CutStatus::kConsistentWithGap &&
          cut_res.status != CutStatus::kInconsistent) {
        RF_FUZZ_FAIL("unknown CutStatus enum value");
      }
    }
  }
  return 0;
}

int RunFuzzRftf(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > kMaxFuzzBytes) {
    return 0;
  }

  const FoldLimits limits = TightFoldLimits();
  // Exercise direct ChunkStore Put/Get integrity & limit handling on raw bytes.
  {
    ChunkStore store(limits.chunk_store_limits);
    Digest256 d{};
    Diagnostic err;
    const Verdict pv = store.Put(std::span<const std::uint8_t>(data, size), d, err);
    CheckVerdictKnown(pv);
    if (pv == Verdict::kClean) {
      std::vector<std::uint8_t> out;
      const Verdict gv = store.Get(d, out, err, true);
      CheckVerdictKnown(gv);
      if (gv != Verdict::kClean || out.size() != size ||
          (size > 0U && std::memcmp(out.data(), data, size) != 0)) {
        RF_FUZZ_FAIL("ChunkStore Put/Get mismatch");
      }
    }
  }

  for (int verify = 0; verify < 2; ++verify) {
    FoldedTrace ft;
    Diagnostic err;
    const Verdict dv = FoldedTrace::DecodeBytes(std::span<const std::uint8_t>(data, size), limits,
                                                verify == 1, ft, err);
    CheckVerdictKnown(dv);
    if (dv != Verdict::kClean) {
      continue;
    }

    const std::uint64_t count = ft.EventCount();
    if (count > 0ULL) {
      CpgEvent ev;
      Diagnostic qerr;
      CheckVerdictKnown(ft.EventAt(0ULL, ev, qerr));
      CheckVerdictKnown(ft.EventAt(count - 1ULL, ev, qerr));
      const std::uint64_t mid = count / 2ULL;
      CheckVerdictKnown(ft.EventAt(mid, ev, qerr));

      std::vector<CpgEvent> slice;
      const std::uint64_t rcount = std::min<std::uint64_t>(count, 16ULL);
      CheckVerdictKnown(ft.RangeUnfold(0ULL, rcount, slice, qerr));

      std::vector<CrossEdge> edges;
      CheckVerdictKnown(ft.QueryCrossingEdges(0ULL, rcount, false, edges, qerr));
      bool has_ext = false;
      CheckVerdictKnown(ft.HasExternalCausalEdge(0ULL, rcount, has_ext, qerr));

      MerkleInclusionProof proof;
      if (ft.BuildEventMerkleProof(0ULL, proof, qerr) == Verdict::kClean) {
        if (proof.leaf_count != count) {
          RF_FUZZ_FAIL("proof.leaf_count != count");
        }
        std::vector<std::uint8_t> leaf_bytes;
        if (ft.EventAt(0ULL, ev, qerr) == Verdict::kClean) {
          EncodeCanonicalEventLeaf(ev, leaf_bytes);
          const bool ok = MerkleTree::VerifyInclusionProof(ft.MerkleRoot(), leaf_bytes, proof);
          if (verify == 1 && !ok) {
            RF_FUZZ_FAIL("VerifyInclusionProof failed on verified RFTF");
          }
        }
      }
    }

    if (verify == 1 && count <= kMaxFuzzEvents) {
      std::vector<CpgEvent> unfolded;
      Diagnostic uerr;
      const Verdict uv = ft.Unfold(unfolded, uerr);
      CheckVerdictKnown(uv);
      if (uv == Verdict::kClean && unfolded.size() != count) {
        RF_FUZZ_FAIL("unfolded.size() != count");
      }
    }

    MerkleDiffOptions dopts;
    dopts.max_diff_ranges = 64U;
    MerkleDiffResult diff_self;
    Diagnostic derr;
    const Verdict sdv = FoldedTrace::Diff(ft, ft, dopts, diff_self, derr);
    CheckVerdictKnown(sdv);
    if (sdv == Verdict::kClean && !diff_self.identical && verify == 1) {
      RF_FUZZ_FAIL("FoldedTrace self-diff not identical");
    }
    MerkleDiffResult diff_base;
    CheckVerdictKnown(FoldedTrace::Diff(BaselineFoldedTrace(), ft, dopts, diff_base, derr));
  }
  return 0;
}

int RunFuzzRfbundle(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > kMaxFuzzBytes) {
    return 0;
  }

  ProofBundleLimits lims;
  lims.max_bundle_bytes = kMaxFuzzBytes;
  lims.max_chunk_payload_bytes = kMaxFuzzBytes;
  lims.max_events = kMaxFuzzEvents;
  lims.monitor_limits = TightMonitorLimits();
  lims.fold_limits = TightFoldLimits();

  for (int recheck = 0; recheck < 2; ++recheck) {
    for (int req_causal = 0; req_causal < 2; ++req_causal) {
      ProofBundleVerifyOptions opts;
      opts.recheck_monitor = (recheck == 1);
      opts.require_causal_order_checked = (req_causal == 1);
      opts.limits = lims;

      ProofBundleSummary sum;
      Diagnostic err;
      const Verdict v =
          VerifyProofBundleBytes(std::span<const std::uint8_t>(data, size), opts, sum, err);
      CheckVerdictKnown(v);
      if (v == Verdict::kClean) {
        if (opts.recheck_monitor && !sum.monitor_rechecked) {
          RF_FUZZ_FAIL("recheck_monitor not set");
        }
        if (opts.require_causal_order_checked && !sum.causal_order_checked) {
          RF_FUZZ_FAIL("require_causal_order_checked not set");
        }
      }
    }
  }
  return 0;
}

int RunFuzzMonitor(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > kMaxFuzzBytes) {
    return 0;
  }

  const MonitorLimits mlim = TightMonitorLimits();
  // Split input on first NUL byte if present: [spec_json]\0[synthetic payload seed]
  std::size_t split = size;
  for (std::size_t i = 0U; i < size; ++i) {
    if (data[i] == 0U) {
      split = i;
      break;
    }
  }

  const std::string_view spec_json(reinterpret_cast<const char*>(data), split);
  MonitorSpec spec;
  Diagnostic err;
  const Verdict pv = ParseMonitorSpecJson(spec_json, spec, err, mlim);
  CheckVerdictKnown(pv);
  if (pv != Verdict::kClean) {
    return 0;
  }

  // Canonical serialization & hash must be deterministic across repeated calls.
  const std::string canon1 = SerializeMonitorSpecCanonicalJson(spec);
  const Digest256 h1 = ComputeMonitorSpecHash(spec);
  const Digest256 h2 = ComputeMonitorSpecHash(spec);
  if (!DigestEqual(h1, h2)) {
    RF_FUZZ_FAIL("spec hash nondeterministic");
  }
  MonitorSpec reparsed;
  Diagnostic rerr;
  const Verdict rpv = ParseMonitorSpecJson(canon1, reparsed, rerr, mlim);
  CheckVerdictKnown(rpv);
  if (rpv == Verdict::kClean) {
    if (!DigestEqual(h1, ComputeMonitorSpecHash(reparsed))) {
      RF_FUZZ_FAIL("spec canonical round-trip hash mismatch");
    }
  } else if (rpv != Verdict::kResourceExhaustion) {
    RF_FUZZ_FAIL("canonical monitor spec failed to reparse");
  }

  // Build a bounded synthetic event stream steered by any bytes after '\0'.
  const std::uint8_t* tail = (split + 1U < size) ? (data + split + 1U) : nullptr;
  const std::size_t tail_len = (split + 1U < size) ? (size - split - 1U) : 0U;
  std::vector<CpgEvent> events;
  bool injected_gap = false;
  const std::size_t ev_count = 1U + (tail_len > 0U ? (tail[0] % 8U) : 3U);
  for (std::size_t i = 0U; i < ev_count; ++i) {
    CpgEvent ev;
    ev.event_id = static_cast<EventId>(i + 1U);
    const std::uint8_t b =
        (tail != nullptr && i < tail_len) ? tail[i] : static_cast<std::uint8_t>(i);
    ev.actor_id = static_cast<ActorId>(1U + (b & 0x03U));
    ev.seq_in_actor = static_cast<std::uint64_t>(i + 1U);
    if ((b & 0x30U) == 0x30U) {
      ev.kind = CpgEventKind::kDiscontinuityGap;
      ev.gap = CpgGapMetadata{1ULL, ev.seq_in_actor, ev.seq_in_actor, DropReason::kRingFull};
      injected_gap = true;
    } else {
      ev.kind = CpgEventKind::kOp;
      ev.op_descriptor = ((b & 0x04U) != 0U) ? "enqueue" : "dequeue";
      if (i > 0U && (b & 0x08U) != 0U) {
        ev.causal_deps.push_back(static_cast<EventId>(i));
      }
      const std::int64_t v = static_cast<std::int64_t>(b & 0x1FU) - 4;
      const std::string payload = "{\"size\":" + std::to_string(v) +
                                  ",\"cap\":4,\"enqueued\":" + std::to_string(i + 1U) +
                                  ",\"dequeued\":" + std::to_string(i) +
                                  ",\"key\":\"k\",\"version\":" + std::to_string(i + 1U) +
                                  ",\"value\":" + std::to_string(v) + "}";
      ev.input_bytes.assign(payload.begin(), payload.end());
      ev.output_bytes.assign(payload.begin(), payload.end());
      ev.state_snapshot_bytes.assign(payload.begin(), payload.end());
      ev.event_flags = kCpgFlagHasStateSnapshot;
      if ((b & 0x40U) != 0U) {
        ev.event_flags |= kCpgFlagSnapshotTruncated;
      }
    }
    events.push_back(std::move(ev));
  }

  for (int enforce = 0; enforce < 2; ++enforce) {
    MonitorOptions mopts;
    mopts.enforce_causal_order = (enforce == 1);
    mopts.limits = mlim;
    MonitorReport rep;
    Diagnostic merr;
    const Verdict mv = CheckTraceWithMonitor(events, spec, mopts, rep, merr);
    CheckVerdictKnown(mv);
    // Contract: any discontinuity gap MUST prevent SATISFIED; truncation prevents
    // SATISFIED whenever a rule reads the truncated scope (checked in test_monitor).
    if (mv == Verdict::kClean && (rep.saw_gap || injected_gap) &&
        rep.status == MonitorStatus::kSatisfied) {
      RF_FUZZ_FAIL("monitor certified SATISFIED across discontinuity gap");
    }
  }
  return 0;
}

int RunFuzzCSdk(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > kMaxFuzzBytes) {
    return 0;
  }

  // Exercise adversarial struct_size / abi_version / allocator failure injection.
  const std::uint32_t adv_size = (size >= 4U) ? ReadLe32Safe(data, size) : 0U;
  const std::uint32_t adv_abi = (size >= 8U) ? ReadLe32Safe(data + 4U, size - 4U) : 0U;

  // 1) Adversarial context options must never crash.
  {
    rf_context_options_t opts;
    RF_INIT_STRUCT(&opts, rf_context_options_t);
    opts.struct_size = adv_size;
    opts.abi_version = adv_abi;
    rf_context_t* ctx = nullptr;
    const rf_status_t st = rf_context_create(&opts, &ctx);
    if (st == RF_OK) {
      if (ctx == nullptr) {
        RF_FUZZ_FAIL("rf_context_create OK but ctx null");
      }
      // Exercise tiny error buffers (including 0 and 1 byte).
      char tiny[1] = {0};
      std::size_t need = 0U;
      (void)rf_last_error_message(ctx, tiny, size % 2U, &need);
      rf_context_destroy(ctx);
    } else if (ctx != nullptr) {
      RF_FUZZ_FAIL("rf_context_create failed but ctx non-null");
    }
  }

  // 2) Deterministic allocator failure injection on valid context + monitor creation.
  {
    const std::size_t fail_at = (size >= 9U) ? static_cast<std::size_t>((data[8] % 8U) + 1U) : 1U;
    FailAllocState ast;
    ast.fail_at = fail_at;

    rf_context_options_t opts;
    RF_INIT_STRUCT(&opts, rf_context_options_t);
    opts.start_active = (size >= 10U) ? (data[9] & 1U) : 0U;
    RF_INIT_STRUCT(&opts.allocator, rf_allocator_t);
    opts.allocator.user_data = &ast;
    opts.allocator.alloc_fn = FuzzAlloc;
    opts.allocator.free_fn = FuzzFree;

    rf_context_t* ctx = nullptr;
    const rf_status_t st = rf_context_create(&opts, &ctx);
    if (st != RF_OK && ctx != nullptr) {
      RF_FUZZ_FAIL("rf_context_create (custom alloc) failed but ctx non-null");
    }
    if (st == RF_OK) {
      if (ctx == nullptr) {
        RF_FUZZ_FAIL("rf_context_create (custom alloc) OK but ctx null");
      }
      (void)rf_context_set_active(ctx, 1);
      (void)rf_context_is_active(ctx);
      rf_seams_t seams;
      RF_INIT_STRUCT(&seams, rf_seams_t);
      seams.struct_size = (size >= 14U) ? ReadLe32Safe(data + 10U, size - 10U) : seams.struct_size;
      (void)rf_context_set_seams(ctx, &seams);
      rf_seams_t got;
      RF_INIT_STRUCT(&got, rf_seams_t);
      (void)rf_context_get_seams(ctx, &got);

      const char* spec_ptr = reinterpret_cast<const char*>(data);
      const std::size_t spec_len = std::min<std::size_t>(size, 4096U);
      rf_monitor_options_t mopts;
      RF_INIT_STRUCT(&mopts, rf_monitor_options_t);
      mopts.enforce_causal_order = (size >= 15U) ? (data[14] & 1U) : 0U;
      rf_monitor_t* mon = nullptr;
      const rf_status_t mst = rf_monitor_create_from_json(ctx, spec_ptr, spec_len, &mopts, &mon);
      if (mst != RF_OK && mon != nullptr) {
        RF_FUZZ_FAIL("rf_monitor_create_from_json failed but mon non-null");
      }
      if (mst == RF_OK && mon == nullptr) {
        RF_FUZZ_FAIL("rf_monitor_create_from_json OK but mon null");
      }
      if (mst == RF_OK) {
        rf_event_desc_t desc;
        RF_INIT_STRUCT(&desc, rf_event_desc_t);
        desc.kind = RF_EVENT_OP;
        desc.op_descriptor = "op";
        desc.op_descriptor_len = 2U;
        (void)rf_monitor_feed_event(mon, 1ULL, 1ULL, 1ULL, &desc);
        rf_monitor_report_t rep;
        RF_INIT_STRUCT(&rep, rf_monitor_report_t);
        (void)rf_monitor_finalize(mon, &rep);
        rf_monitor_destroy(mon);
      }

      // Exercise tiny error buffers with live context.
      char err_buf[4] = {};
      std::size_t err_len = 0U;
      const rf_status_t est = rf_last_error_message(ctx, err_buf, size % 5U, &err_len);
      if (est != RF_OK && est != RF_ERR_BUFFER_TOO_SMALL) {
        RF_FUZZ_FAIL("rf_last_error_message unexpected status");
      }
      rf_context_destroy(ctx);
    }
    if (ast.live.load(std::memory_order_relaxed) != 0U) {
      RF_FUZZ_FAIL("custom allocator leak detected");
    }
  }

  // 3) Optional corrupt trace / bundle file span probing (guarded by selector bit
  //    so most fast in-memory libFuzzer execs avoid disk I/O). Payload starts at
  //    offset 16 so the 16-byte ABI header stays separate from file magic bytes.
  if (size > 16U && (data[15] & 0xF0U) == 0xA0U) {
    static std::mutex g_file_mu;
    std::lock_guard<std::mutex> lock(g_file_mu);
    const std::filesystem::path p = FuzzTempPath(".bin");
    if (WriteTempBytes(p, std::span<const std::uint8_t>(data + 16U, size - 16U))) {
      rf_context_options_t copts;
      RF_INIT_STRUCT(&copts, rf_context_options_t);
      rf_context_t* ctx = nullptr;
      if (rf_context_create(&copts, &ctx) == RF_OK && ctx != nullptr) {
        const std::string p_utf8 = pal::PathToUtf8Safe(p);
        rf_replay_t* rep = nullptr;
        if (rf_replay_open_file(ctx, p_utf8.c_str(), &rep) == RF_OK && rep != nullptr) {
          rf_decoded_event_t ev;
          RF_INIT_STRUCT(&ev, rf_decoded_event_t);
          char tiny_op[2] = {};
          std::uint8_t tiny_st[2] = {};
          (void)rf_replay_next_event(rep, &ev, tiny_op, sizeof(tiny_op), tiny_st, sizeof(tiny_st));
          rf_replay_close(rep);
        }
        rf_bundle_verify_options_t vopts;
        RF_INIT_STRUCT(&vopts, rf_bundle_verify_options_t);
        vopts.bundle_path = p_utf8.c_str();
        vopts.recheck_monitor = 1U;
        rf_bundle_summary_t sum;
        RF_INIT_STRUCT(&sum, rf_bundle_summary_t);
        (void)rf_bundle_verify_file(ctx, &vopts, &sum);
        rf_context_destroy(ctx);
      }
      std::error_code ec;
      std::filesystem::remove(p, ec);
    }
  }

  return 0;
}

}  // namespace replayfold::fuzz
