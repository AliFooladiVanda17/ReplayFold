#include "test_harness.hpp"

#include "pal.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/replayfold_c.h"
#include "replayfold/shm_ring.hpp"
#include "replayfold/stitch.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if RF_PAL_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

std::string UniqueRingName(std::string_view tag) {
  static std::atomic<std::uint64_t> g_seq{1ULL};
  return "t12_" + std::to_string(replayfold::pal::CurrentProcessId()) + "_" +
         std::to_string(g_seq.fetch_add(1ULL, std::memory_order_relaxed)) + "_" + std::string(tag);
}

void TestWire32RoundTripAndRejection() {
  replayfold::TraceContext ctx;
  ctx.trace_id_hi = 0ULL;
  ctx.trace_id_lo = 0x0123456789ABCDEFULL;
  ctx.origin_node_id = 0x11223344ULL;
  ctx.origin_event_id = 0xFEDCBA9876543210ULL;
  ctx.hlc_ns = 1798000000123000ULL;
  ctx.hlc_logical = 37U;
  ctx.flags = replayfold::kTraceCtxFlagSampled | replayfold::kTraceCtxFlagHasHlc;

  std::array<std::uint8_t, 32> wire{};
  replayfold::Diagnostic err;
  CHECK_EQ(replayfold::EncodeWireHeader32(ctx, wire, err), replayfold::Verdict::kClean);

  replayfold::TraceContext dec;
  CHECK_EQ(replayfold::DecodeWireHeader32(wire, dec, err), replayfold::Verdict::kClean);
  CHECK_EQ(dec.trace_id_hi, 0ULL);
  CHECK_EQ(dec.trace_id_lo, ctx.trace_id_lo);
  CHECK_EQ(dec.origin_node_id, ctx.origin_node_id);
  CHECK_EQ(dec.origin_event_id, ctx.origin_event_id);
  CHECK_EQ(dec.hlc_ns, 1798000000123000ULL);
  CHECK_EQ(dec.hlc_logical, 37U);
  CHECK_EQ(dec.flags, ctx.flags);

  // Every single bit-flip must be rejected cleanly by CRC/magic/version.
  for (std::size_t byte = 0U; byte < 32U; ++byte) {
    auto bad = wire;
    bad[byte] ^= 0x01U;
    replayfold::TraceContext ignored;
    CHECK_EQ(replayfold::DecodeWireHeader32(bad, ignored, err),
             replayfold::Verdict::kMalformedInput);
  }

  // Rejects trace_id_hi != 0 and node_id > UINT32_MAX (zero silent truncation).
  auto hi = ctx;
  hi.trace_id_hi = 1ULL;
  CHECK_EQ(replayfold::EncodeWireHeader32(hi, wire, err), replayfold::Verdict::kMalformedInput);
  auto big_node = ctx;
  big_node.origin_node_id = 0x100000000ULL;
  CHECK_EQ(replayfold::EncodeWireHeader32(big_node, wire, err),
           replayfold::Verdict::kMalformedInput);

  // Seeded fuzz over arbitrary 32-byte inputs: zero crashes/UB.
  std::mt19937_64 rng(20261226ULL);
  for (int i = 0; i < 4000; ++i) {
    std::array<std::uint8_t, 32> fuzz{};
    for (std::size_t j = 0U; j < 32U; j += 8U) {
      const std::uint64_t r = rng();
      std::memcpy(fuzz.data() + j, &r, 8U);
    }
    replayfold::TraceContext out;
    (void)replayfold::DecodeWireHeader32(fuzz, out, err);
  }

  // Reject unknown flag bits outside kTraceCtxKnownFlags (0x07).
  auto bad_flag = ctx;
  bad_flag.flags = 0x08U;
  CHECK_EQ(replayfold::EncodeWireHeader32(bad_flag, wire, err),
           replayfold::Verdict::kMalformedInput);

  // Cross-language golden vector parity with tests/test_distributed_oracle.py.
  replayfold::TraceContext golden;
  golden.trace_id_hi = 0ULL;
  golden.trace_id_lo = 5001ULL;
  golden.origin_node_id = 1001ULL;
  golden.origin_event_id = 7ULL;
  golden.hlc_ns = 1798000000123000ULL;
  golden.hlc_logical = 9U;
  golden.flags = 0x03U;
  std::array<std::uint8_t, 32> gwire{};
  CHECK_EQ(replayfold::EncodeWireHeader32(golden, gwire, err), replayfold::Verdict::kClean);
  constexpr std::array<std::uint8_t, 32> kExpectedGolden = {
      0x52, 0x13, 0x09, 0xAD, 0x89, 0x13, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0xE9, 0x03, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x09, 0xB0, 0xC7, 0x6B, 0x12, 0x2A, 0x1A, 0x00};
  CHECK_TRUE(gwire == kExpectedGolden);
  replayfold::TraceContext gdec;
  CHECK_EQ(replayfold::DecodeWireHeader32(gwire, gdec, err), replayfold::Verdict::kClean);
  CHECK_EQ(gdec, golden);
}

void TestW3cTraceHeadersRoundTripAndRejection() {
  replayfold::TraceContext ctx;
  ctx.trace_id_hi = 0x0123456789ABCDEFULL;
  ctx.trace_id_lo = 0xFEDCBA9876543210ULL;
  ctx.origin_node_id = 0xABCDEF0123456789ULL;
  ctx.origin_event_id = 0x0011223344556677ULL;
  ctx.hlc_ns = 1798000123456000ULL;
  ctx.hlc_logical = 4095U;
  ctx.flags = 0x01U;

  char tp[64]{};
  char ts[64]{};
  std::size_t tp_len = 0U;
  std::size_t ts_len = 0U;
  replayfold::Diagnostic err;
  CHECK_EQ(
      replayfold::FormatW3cTraceHeaders(ctx, tp, sizeof(tp), &tp_len, ts, sizeof(ts), &ts_len, err),
      replayfold::Verdict::kClean);
  CHECK_EQ(tp_len, 55U);
  CHECK_EQ(ts_len, 56U);

  replayfold::TraceContext dec;
  CHECK_EQ(replayfold::ParseW3cTraceHeaders(std::string_view(tp, tp_len),
                                            std::string("foo=bar, ") + std::string(ts, ts_len), dec,
                                            err),
           replayfold::Verdict::kClean);
  CHECK_EQ(dec, ctx);

  // Reject uppercase hex, all-zero trace-id, bad version, and control bytes.
  CHECK_EQ(replayfold::ParseW3cTraceHeaders(
               "00-0123456789ABCDEFfedcba9876543210-0011223344556677-01", "", dec, err),
           replayfold::Verdict::kMalformedInput);
  CHECK_EQ(replayfold::ParseW3cTraceHeaders(
               "00-00000000000000000000000000000000-0011223344556677-01", "", dec, err),
           replayfold::Verdict::kMalformedInput);
  CHECK_EQ(replayfold::ParseW3cTraceHeaders(
               "01-0123456789abcdeffedcba9876543210-0011223344556677-01", "", dec, err),
           replayfold::Verdict::kMalformedInput);
  CHECK_EQ(replayfold::ParseW3cTraceHeaders(
               std::string_view("00-0123456789abcdeffedcba9876543210-0011223344556677-0\n"), "",
               dec, err),
           replayfold::Verdict::kMalformedInput);
  // Reject duplicate rf=v1 entries, zero origin_event_id in rf=v1, and oversized tracestate.
  const std::string dup_ts = std::string(ts, ts_len) + "," + std::string(ts, ts_len);
  CHECK_EQ(replayfold::ParseW3cTraceHeaders(std::string_view(tp, tp_len), dup_ts, dec, err),
           replayfold::Verdict::kMalformedInput);
  CHECK_EQ(replayfold::ParseW3cTraceHeaders(
               std::string_view(tp, tp_len),
               "rf=v1.0000000000000001.0000000000000000.0000000000000000", dec, err),
           replayfold::Verdict::kMalformedInput);
  CHECK_EQ(replayfold::ParseW3cTraceHeaders(
               std::string_view(tp, tp_len),
               std::string(replayfold::kW3cTracestateMaxBytes + 1U, 'a'), dec, err),
           replayfold::Verdict::kMalformedInput);
  // Symmetric fail-closed check: FormatW3cTraceHeaders also rejects origin_event_id == 0.
  auto zero_ev = ctx;
  zero_ev.origin_event_id = 0ULL;
  CHECK_EQ(replayfold::FormatW3cTraceHeaders(zero_ev, tp, sizeof(tp), &tp_len, ts, sizeof(ts),
                                             &ts_len, err),
           replayfold::Verdict::kMalformedInput);
}

void TestHlcMonotonicity() {
  std::uint64_t ns = 1000000ULL;
  std::uint16_t log = 0U;
  replayfold::AdvanceHlc(1000000ULL, ns, log);
  CHECK_EQ(ns, 1000000ULL);
  CHECK_EQ(log, 1U);
  // Remote ahead jumps physical clock and increments remote logical.
  replayfold::AdvanceHlc(500000ULL, ns, log, true, 2000000ULL, 5U);
  CHECK_EQ(ns, 2000000ULL);
  CHECK_EQ(log, 6U);
  // Same physical tick merges max logical + 1.
  replayfold::AdvanceHlc(2000000ULL, ns, log, true, 2000000ULL, 12U);
  CHECK_EQ(ns, 2000000ULL);
  CHECK_EQ(log, 13U);
}

void TestShmSpscMpscDropAndCrashRecovery() {
  const std::string name = UniqueRingName("spsc");
  replayfold::ShmRingConfig cfg;
  cfg.slot_count = 16U;
  cfg.slot_payload_bytes = 256U;
  cfg.node_id = 77ULL;
  cfg.service_name = "unit_spsc";
  std::unique_ptr<replayfold::ShmRing> prod;
  std::unique_ptr<replayfold::ShmRing> cons;
  replayfold::Diagnostic err;
  CHECK_EQ(replayfold::ShmRing::Create(name, cfg, prod, err), replayfold::Verdict::kClean);
  prod->AttachProducer();
  CHECK_EQ(replayfold::ShmRing::Open(name, cons, err), replayfold::Verdict::kClean);

  // Fill ring completely; 17th event must return kDroppedRingFull (zero stall!).
  replayfold::ShmPublishInput ev;
  ev.actor_id = 1ULL;
  ev.op_descriptor = "ping";
  for (std::uint64_t i = 1ULL; i <= 16ULL; ++i) {
    ev.seq_in_actor = i;
    CHECK_EQ(prod->TryPublish(ev), replayfold::RecordStatus::kOk);
  }
  ev.seq_in_actor = 17ULL;
  CHECK_EQ(prod->TryPublish(ev), replayfold::RecordStatus::kDroppedRingFull);

  // Oversize payload returns kDroppedOversize immediately.
  std::vector<std::uint8_t> big(300U, 0x42U);
  ev.input_bytes = big;
  CHECK_EQ(prod->TryPublish(ev), replayfold::RecordStatus::kDroppedOversize);

  // Drain all 16 cleanly.
  replayfold::ShmConsumedEvent ce;
  for (int i = 0; i < 16; ++i) {
    CHECK_EQ(cons->TryConsume(ce), replayfold::ShmPollStatus::kEvent);
    CHECK_EQ(ce.event.op_descriptor, "ping");
  }
  CHECK_EQ(cons->TryConsume(ce), replayfold::ShmPollStatus::kEmpty);
  const auto st = cons->Stats();
  CHECK_EQ(st.dropped_full, 1ULL);
  CHECK_EQ(st.dropped_oversize, 1ULL);

  // Simulated mid-write torn slot followed by 2 valid committed slots.
  CHECK_TRUE(prod->DebugSimulateTornSlotWrite());
  ev.input_bytes = {};
  ev.seq_in_actor = 18ULL;
  CHECK_EQ(prod->TryPublish(ev), replayfold::RecordStatus::kOk);
  ev.seq_in_actor = 19ULL;
  CHECK_EQ(prod->TryPublish(ev), replayfold::RecordStatus::kOk);
  // Normal TryConsume sees uncommitted torn slot as empty (zero torn read!).
  CHECK_EQ(cons->TryConsume(ce), replayfold::ShmPollStatus::kEmpty);
  // Crash recovery skips 1 uncommitted slot and recovers both committed slots!
  std::vector<replayfold::ShmConsumedEvent> recovered;
  const std::uint64_t lost = cons->RecoverAfterCrash(recovered);
  CHECK_EQ(lost, 1ULL);
  CHECK_EQ(recovered.size(), 2ULL);
  CHECK_EQ(recovered[0].event.seq_in_actor, 18ULL);
  CHECK_EQ(recovered[1].event.seq_in_actor, 19ULL);

  // MPSC multi-threaded stress: 4 producers x 500 events with concurrent consumer.
  const std::string mname = UniqueRingName("mpsc");
  replayfold::ShmRingConfig mcfg;
  mcfg.slot_count = 128U;
  mcfg.slot_payload_bytes = 256U;
  mcfg.flags = replayfold::kShmFlagMpsc;
  mcfg.node_id = 88ULL;
  mcfg.service_name = "unit_mpsc";
  std::unique_ptr<replayfold::ShmRing> mp;
  std::unique_ptr<replayfold::ShmRing> mc;
  CHECK_EQ(replayfold::ShmRing::Create(mname, mcfg, mp, err), replayfold::Verdict::kClean);
  mp->AttachProducer();
  CHECK_EQ(replayfold::ShmRing::Open(mname, mc, err), replayfold::Verdict::kClean);

  std::atomic<bool> done{false};
  std::atomic<std::uint64_t> total_ok{0ULL};
  std::atomic<std::uint64_t> total_drop{0ULL};
  std::atomic<std::uint64_t> consumed{0ULL};
  std::thread reader([&]() {
    replayfold::ShmConsumedEvent item;
    while (!done.load(std::memory_order_acquire)) {
      if (mc->TryConsume(item) == replayfold::ShmPollStatus::kEvent) {
        consumed.fetch_add(1ULL, std::memory_order_relaxed);
      } else {
        std::this_thread::yield();
      }
    }
    while (mc->TryConsume(item) == replayfold::ShmPollStatus::kEvent) {
      consumed.fetch_add(1ULL, std::memory_order_relaxed);
    }
  });
  std::vector<std::thread> writers;
  for (int t = 0; t < 4; ++t) {
    writers.emplace_back([&, t]() {
      replayfold::ShmPublishInput pe;
      pe.actor_id = static_cast<std::uint64_t>(t + 1);
      pe.op_descriptor = "tx";
      for (int i = 1; i <= 500; ++i) {
        pe.seq_in_actor = static_cast<std::uint64_t>(i);
        const auto rs = mp->TryPublish(pe);
        if (rs == replayfold::RecordStatus::kOk) {
          total_ok.fetch_add(1ULL, std::memory_order_relaxed);
        } else {
          total_drop.fetch_add(1ULL, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& w : writers) {
    w.join();
  }
  mp->MarkProducerExit();
  done.store(true, std::memory_order_release);
  reader.join();
  CHECK_EQ(total_ok.load() + total_drop.load(), 2000ULL);
  CHECK_EQ(consumed.load(), total_ok.load());
  CHECK_EQ(mc->Stats().dropped_full, total_drop.load());
  // Reject caller-supplied kDiscontinuityGap on SHM hot path.
  replayfold::ShmPublishInput bad_gap;
  bad_gap.actor_id = 1ULL;
  bad_gap.seq_in_actor = 100ULL;
  bad_gap.kind = replayfold::CpgEventKind::kDiscontinuityGap;
  CHECK_EQ(prod->TryPublish(bad_gap), replayfold::RecordStatus::kInvalidInput);

  // Reject unsupported SHM ring flags on Create.
  replayfold::ShmRingConfig bad_fcfg = cfg;
  bad_fcfg.flags = 0x2U;
  std::unique_ptr<replayfold::ShmRing> bad_ring;
  CHECK_EQ(replayfold::ShmRing::Create(UniqueRingName("badf"), bad_fcfg, bad_ring, err),
           replayfold::Verdict::kMalformedInput);

  // Corrupt slot CRC followed by valid trailing event: TryConsume must yield kCorruptSlot
  // and still deliver the subsequent valid event cleanly.
  const std::string cname = UniqueRingName("corrupt");
  std::unique_ptr<replayfold::ShmRing> cp;
  std::unique_ptr<replayfold::ShmRing> cc;
  CHECK_EQ(replayfold::ShmRing::Create(cname, cfg, cp, err), replayfold::Verdict::kClean);
  cp->AttachProducer();
  CHECK_EQ(replayfold::ShmRing::Open(cname, cc, err), replayfold::Verdict::kClean);
  replayfold::ShmPublishInput cev;
  cev.actor_id = 1ULL;
  cev.op_descriptor = "slot0";
  cev.seq_in_actor = 1ULL;
  CHECK_EQ(cp->TryPublish(cev), replayfold::RecordStatus::kOk);
  cev.op_descriptor = "slot1";
  cev.seq_in_actor = 2ULL;
  CHECK_EQ(cp->TryPublish(cev), replayfold::RecordStatus::kOk);
  cp->MarkProducerExit();
  {
    const std::string os_name =
#if RF_PAL_WINDOWS
        "Local\\rf_" + cname;
    const std::filesystem::path wp = replayfold::pal::Utf8ToPath(os_name);
    HANDLE h = ::OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, wp.c_str());
    CHECK_TRUE(h != nullptr);
    auto* base = static_cast<std::uint8_t*>(::MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0U, 0U, 0U));
    CHECK_TRUE(base != nullptr);
    // Flip a byte inside slot 0 payload (header is 448 bytes, slot fixed header is 104 bytes).
    base[448U + 104U] ^= 0xFFU;
    ::UnmapViewOfFile(base);
    ::CloseHandle(h);
#else
        "/rf_" + cname;
    const int fd = ::shm_open(os_name.c_str(), O_RDWR, 0600);
    CHECK_TRUE(fd >= 0);
    void* raw = ::mmap(nullptr, 448U + 512U, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK_TRUE(raw != MAP_FAILED);
    static_cast<std::uint8_t*>(raw)[448U + 104U] ^= 0xFFU;
    ::munmap(raw, 448U + 512U);
    ::close(fd);
#endif
  }
  CHECK_EQ(cc->TryConsume(ce), replayfold::ShmPollStatus::kCorruptSlot);
  CHECK_EQ(cc->TryConsume(ce), replayfold::ShmPollStatus::kEvent);
  CHECK_EQ(ce.event.op_descriptor, "slot1");
  CHECK_EQ(cc->TryConsume(ce), replayfold::ShmPollStatus::kEmpty);
  CHECK_EQ(cc->Stats().torn_skipped, 1ULL);

  // Corrupt SHM control header flags & CRC must be rejected by ShmRing::Open.
  {
    const std::string os_name =
#if RF_PAL_WINDOWS
        "Local\\rf_" + cname;
    const std::filesystem::path wp = replayfold::pal::Utf8ToPath(os_name);
    HANDLE h = ::OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, wp.c_str());
    CHECK_TRUE(h != nullptr);
    auto* base = static_cast<std::uint8_t*>(::MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0U, 0U, 448U));
    CHECK_TRUE(base != nullptr);
    base[8U] = 0x02U;  // Unsupported flag bit
    ::UnmapViewOfFile(base);
    ::CloseHandle(h);
#else
        "/rf_" + cname;
    const int fd = ::shm_open(os_name.c_str(), O_RDWR, 0600);
    CHECK_TRUE(fd >= 0);
    void* raw = ::mmap(nullptr, 448U, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK_TRUE(raw != MAP_FAILED);
    static_cast<std::uint8_t*>(raw)[8U] = 0x02U;
    ::munmap(raw, 448U);
    ::close(fd);
#endif
    std::unique_ptr<replayfold::ShmRing> bad_open;
    CHECK_EQ(replayfold::ShmRing::Open(cname, bad_open, err), replayfold::Verdict::kMalformedInput);
  }

  replayfold::ShmRing::UnlinkIfPosix(name);
  replayfold::ShmRing::UnlinkIfPosix(mname);
  replayfold::ShmRing::UnlinkIfPosix(cname);
}

void TestDistributedStitchOrphanDuplicateAndIsolatedReplay() {
  replayfold::TraceContext link;
  link.trace_id_lo = 42ULL;
  link.origin_node_id = 1ULL;
  link.origin_event_id = 1ULL;
  link.hlc_ns = 1000000ULL;
  link.flags = replayfold::kTraceCtxFlagSampled;

  replayfold::NodeTraceInput n1;
  n1.node_id = 1ULL;
  n1.service_name = "sender";
  replayfold::CpgEvent s_ev;
  s_ev.event_id = 1ULL;
  s_ev.actor_id = 1ULL;
  s_ev.seq_in_actor = 1ULL;
  s_ev.kind = replayfold::CpgEventKind::kSend;
  s_ev.op_descriptor = "send_msg";
  s_ev.input_bytes = {'A', 'B'};
  n1.events.push_back(s_ev);
  n1.trace_contexts.push_back(replayfold::CpgTraceContextEntry{1ULL, link});

  replayfold::NodeTraceInput n2;
  n2.node_id = 2ULL;
  n2.service_name = "receiver";
  replayfold::CpgEvent r_ev1;
  r_ev1.event_id = 1ULL;
  r_ev1.actor_id = 1ULL;
  r_ev1.seq_in_actor = 1ULL;
  r_ev1.kind = replayfold::CpgEventKind::kRecv;
  r_ev1.op_descriptor = "recv_msg";
  r_ev1.input_bytes = {'{', '}'};
  replayfold::CpgEvent r_ev2 = r_ev1;
  r_ev2.event_id = 2ULL;
  r_ev2.seq_in_actor = 2ULL;
  n2.events.push_back(r_ev1);
  n2.events.push_back(r_ev2);
  n2.trace_contexts.push_back(replayfold::CpgTraceContextEntry{1ULL, link});
  n2.trace_contexts.push_back(replayfold::CpgTraceContextEntry{2ULL, link});

  // Order invariance: stitching (n1, n2) == stitching (n2, n1) byte-for-byte Merkle root.
  const auto st_ab = replayfold::StitchDistributedTraces(std::array{n1, n2});
  const auto st_ba = replayfold::StitchDistributedTraces(std::array{n2, n1});
  CHECK_EQ(st_ab.verdict, replayfold::Verdict::kClean);
  CHECK_EQ(st_ab.matched_links, 2U);
  CHECK_EQ(st_ab.duplicate_deliveries, 1U);
  CHECK_EQ(st_ab.orphaned_recvs, 0U);
  CHECK_TRUE(replayfold::DigestEqual(st_ab.merkle_root, st_ba.merkle_root));

  // Missing sender node => orphan detected, gap event appended, monitor INCONCLUSIVE_DUE_TO_GAP!
  const auto orphan = replayfold::StitchDistributedTraces(std::array{n2});
  CHECK_EQ(orphan.verdict, replayfold::Verdict::kClean);
  CHECK_TRUE(orphan.has_gaps);
  CHECK_EQ(orphan.orphaned_recvs, 2U);
  CHECK_EQ(orphan.events.size(), orphan.origins.size());
  const std::string orphan_json = replayfold::SerializeStitchSummaryJson(orphan);
  CHECK_TRUE(orphan_json.find("\"cross_node_edges_truncated\":false") != std::string::npos);

  // Fallback node_id assignment when node_id == 0 must not collide with explicit node_id == 1.
  replayfold::NodeTraceInput zero_n;
  zero_n.node_id = 0ULL;
  zero_n.service_name = "anon";
  zero_n.events.push_back(s_ev);
  const auto mixed = replayfold::StitchDistributedTraces(std::array{zero_n, n1});
  CHECK_EQ(mixed.verdict, replayfold::Verdict::kClean);
  CHECK_EQ(mixed.origins.size(), mixed.events.size());
  CHECK_NE(mixed.origins[0].node_id, mixed.origins[1].node_id);

  // WriteStitchedRftbFile + LoadNodeTraceFile round-trips events and trace contexts.
  replayfold::Diagnostic err;
  const std::filesystem::path st_path =
      std::filesystem::temp_directory_path() /
      ("rf_stitch_rt_" + std::to_string(replayfold::pal::CurrentProcessId()) + ".rftb");
  CHECK_EQ(replayfold::WriteStitchedRftbFile(st_path, st_ab, true, err),
           replayfold::Verdict::kClean);
  replayfold::NodeTraceInput reloaded;
  CHECK_EQ(replayfold::LoadNodeTraceFile(st_path, reloaded, {}, err), replayfold::Verdict::kClean);
  CHECK_EQ(reloaded.events.size(), st_ab.events.size());
  CHECK_EQ(reloaded.trace_contexts.size(), st_ab.trace_contexts.size());
  std::error_code ec;
  std::filesystem::remove(st_path, ec);

  // Cross-chunk duplicate event_id in kTraceContextTable must be rejected.
  const std::filesystem::path dup_tc_path =
      std::filesystem::temp_directory_path() /
      ("rf_stitch_duptc_" + std::to_string(replayfold::pal::CurrentProcessId()) + ".rftb");
  {
    replayfold::CpgStreamWriter w;
    replayfold::CpgWriterOptions wo;
    wo.header.trace_id = 1ULL;
    wo.force_overwrite = true;
    CHECK_EQ(w.OpenFile(dup_tc_path, wo, err), replayfold::Verdict::kClean);
    CHECK_EQ(w.WriteEvent(s_ev, err), replayfold::Verdict::kClean);
    std::vector<std::uint8_t> tc_bytes;
    const replayfold::CpgTraceContextEntry ent{1ULL, link};
    CHECK_EQ(replayfold::EncodeTraceContextTable(std::span{&ent, 1U}, tc_bytes, err),
             replayfold::Verdict::kClean);
    CHECK_EQ(
        w.WriteRawChunk(static_cast<std::uint16_t>(replayfold::CpgChunkType::kTraceContextTable),
                        replayfold::kRftbChunkFlagOptional, 1U, tc_bytes, err),
        replayfold::Verdict::kClean);
    CHECK_EQ(
        w.WriteRawChunk(static_cast<std::uint16_t>(replayfold::CpgChunkType::kTraceContextTable),
                        replayfold::kRftbChunkFlagOptional, 1U, tc_bytes, err),
        replayfold::Verdict::kClean);
    CHECK_EQ(w.Finalize(true, err), replayfold::Verdict::kClean);
  }
  replayfold::NodeTraceInput dup_tc_node;
  CHECK_EQ(replayfold::LoadNodeTraceFile(dup_tc_path, dup_tc_node, {}, err),
           replayfold::Verdict::kMalformedInput);
  std::filesystem::remove(dup_tc_path, ec);
  replayfold::StitchOptions strict_opts;
  strict_opts.strict_no_gaps = true;
  CHECK_EQ(replayfold::StitchDistributedTraces(std::array{n2}, strict_opts).verdict,
           replayfold::Verdict::kInvalidHistory);

  replayfold::MonitorSpec spec;
  CHECK_EQ(
      replayfold::ParseMonitorSpecJson(
          R"({"spec_version":1,"spec_id":"s","rules":[{"id":"r","kind":"state_invariant","expr":{"op":"bool","value":true}}]})",
          spec, err),
      replayfold::Verdict::kClean);
  replayfold::MonitorReport rep;
  CHECK_EQ(replayfold::CheckTraceWithMonitor(orphan.events, spec, {}, rep, err),
           replayfold::Verdict::kClean);
  CHECK_EQ(rep.status, replayfold::MonitorStatus::kInconclusiveDueToGap);

  // Isolated single-service replay extracts both recorded inbound messages in exact sequence.
  replayfold::IsolatedServiceReplayer isr;
  CHECK_EQ(
      replayfold::IsolatedServiceReplayer::LoadFromEvents(n2.events, n2.trace_contexts, isr, err),
      replayfold::Verdict::kClean);
  CHECK_EQ(isr.MessageCount(), 2U);
  const auto* m0 = isr.NextMessage();
  const auto* m1 = isr.NextMessage();
  CHECK_TRUE(m0 != nullptr && m1 != nullptr && isr.NextMessage() == nullptr);
  CHECK_EQ(m0->payload_bytes.size(), 2U);
  CHECK_EQ(m1->sequence_index, 1ULL);
}

void TestC99V11ApiSmoke() {
  CHECK_EQ(rf_abi_version(), RF_ABI_VERSION);
  CHECK_EQ(RF_ABI_VERSION_MAJOR, 1u);
  CHECK_TRUE(RF_ABI_VERSION_MINOR >= 1u);
  rf_trace_ctx_t tx;
  rf_trace_ctx_t rx;
  CHECK_EQ(rf_trace_ctx_init(&tx, 0u, 777u, 11u, 22u, 1798000000000000ULL, 3u,
                             RF_TRACE_CTX_FLAG_SAMPLED | RF_TRACE_CTX_FLAG_HAS_HLC),
           RF_OK);
  uint8_t wire[RF_WIRE_HEADER_BYTES];
  CHECK_EQ(rf_trace_ctx_encode_wire32(&tx, wire), RF_OK);
  CHECK_EQ(rf_trace_ctx_decode_wire32(wire, &rx), RF_OK);
  CHECK_EQ(rx.trace_id_lo, 777u);
  CHECK_EQ(rx.origin_node_id, 11u);
  CHECK_EQ(rx.origin_event_id, 22u);
  CHECK_EQ(rx.hlc_logical, 3u);

  rf_context_options_t copts;
  RF_INIT_STRUCT(&copts, rf_context_options_t);
  rf_context_t* ctx = nullptr;
  CHECK_EQ(rf_context_create(&copts, &ctx), RF_OK);
  const std::string rname = UniqueRingName("capi");
  rf_shm_config_t scfg;
  RF_INIT_STRUCT(&scfg, rf_shm_config_t);
  scfg.slot_count = 32u;
  scfg.slot_payload_bytes = 256u;
  scfg.node_id = 55u;
  std::memcpy(scfg.service_name, "c99_svc", 8u);
  rf_shm_ring_t* ring = nullptr;
  CHECK_EQ(rf_shm_create(ctx, rname.c_str(), &scfg, &ring), RF_OK);
  rf_event_desc_t ev;
  RF_INIT_STRUCT(&ev, rf_event_desc_t);
  ev.kind = RF_EVENT_SEND;
  ev.op_descriptor = "send";
  ev.op_descriptor_len = 4u;
  uint64_t ev_id = 0u;
  CHECK_EQ(rf_shm_publish(ring, &ev, &tx, &ev_id), RF_OK);
  CHECK_TRUE(ev_id >= 1u);
  rf_shm_stats_t st;
  RF_INIT_STRUCT(&st, rf_shm_stats_t);
  CHECK_EQ(rf_shm_get_stats(ring, &st), RF_OK);
  CHECK_EQ(st.published, 1u);
  // Open existing SHM ring via C99 ABI and reject non-zero reserved0.
  rf_shm_ring_t* ring_open = nullptr;
  CHECK_EQ(rf_shm_open(ctx, rname.c_str(), &ring_open), RF_OK);
  CHECK_TRUE(ring_open != nullptr);
  rf_shm_close(ring_open);
  rf_trace_ctx_t bad_ctx = tx;
  bad_ctx.reserved0 = 1u;
  CHECK_EQ(rf_trace_ctx_encode_wire32(&bad_ctx, wire), RF_ERR_INVALID_ARG);
  rf_shm_config_t bad_scfg = scfg;
  bad_scfg.reserved0 = 1u;
  rf_shm_ring_t* bad_sring = nullptr;
  CHECK_EQ(rf_shm_create(ctx, UniqueRingName("badres").c_str(), &bad_scfg, &bad_sring),
           RF_ERR_INVALID_ARG);
  CHECK_TRUE(bad_sring == nullptr);
  CHECK_EQ(rf_shm_mark_producer_exit(ring), RF_OK);
  rf_shm_close(ring);

  // W3C format/parse via C99 ABI.
  char tp[64]{};
  char ts[64]{};
  size_t tp_len = 0u;
  size_t ts_len = 0u;
  CHECK_EQ(rf_trace_ctx_format_w3c(&tx, tp, sizeof(tp), &tp_len, ts, sizeof(ts), &ts_len), RF_OK);
  rf_trace_ctx_t parsed{};
  CHECK_EQ(rf_trace_ctx_parse_w3c(tp, tp_len, ts, ts_len, &parsed), RF_OK);
  CHECK_EQ(parsed.trace_id_lo, 777u);
  CHECK_EQ(parsed.origin_node_id, 11u);
  CHECK_EQ(parsed.origin_event_id, 22u);

  // C99 recorder send/recv persists chunk 0x0005 cleanly on rf_recorder_close.
  const std::filesystem::path c_rftb =
      std::filesystem::temp_directory_path() /
      ("rf_c99_dist_" + std::to_string(replayfold::pal::CurrentProcessId()) + ".rftb");
  const std::string c_rftb_u8 = std::string(reinterpret_cast<const char*>(c_rftb.u8string().data()),
                                            c_rftb.u8string().size());
  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.force_overwrite = 1u;
  rf_recorder_t* rec = nullptr;
  CHECK_EQ(rf_recorder_open_file(ctx, c_rftb_u8.c_str(), &rcfg, &rec), RF_OK);
  rf_trace_ctx_t msg_ctx{};
  uint64_t send_id = 0u;
  uint64_t recv_id = 0u;
  const uint8_t payload[] = {'{', '}'};
  CHECK_EQ(rf_recorder_record_send(rec, "send_op", 11u, &tx, payload, sizeof(payload), &msg_ctx,
                                   &send_id),
           RF_OK);
  CHECK_EQ(rf_recorder_record_recv(rec, "recv_op", &msg_ctx, payload, sizeof(payload), &recv_id),
           RF_OK);
  CHECK_EQ(rf_recorder_close(rec), RF_OK);
  replayfold::NodeTraceInput loaded;
  replayfold::Diagnostic err;
  CHECK_EQ(replayfold::LoadNodeTraceFile(c_rftb, loaded, {}, err), replayfold::Verdict::kClean);
  CHECK_EQ(loaded.events.size(), 2U);
  CHECK_EQ(loaded.trace_contexts.size(), 2U);
  std::error_code ec;
  std::filesystem::remove(c_rftb, ec);

  rf_context_destroy(ctx);
  replayfold::ShmRing::UnlinkIfPosix(rname);
}

}  // namespace

int main() {
  replayfold::test::RunTest("wire32_roundtrip_and_rejection", TestWire32RoundTripAndRejection);
  replayfold::test::RunTest("w3c_headers_roundtrip_and_rejection",
                            TestW3cTraceHeadersRoundTripAndRejection);
  replayfold::test::RunTest("hlc_monotonicity", TestHlcMonotonicity);
  replayfold::test::RunTest("shm_spsc_mpsc_drop_and_crash_recovery",
                            TestShmSpscMpscDropAndCrashRecovery);
  replayfold::test::RunTest("distributed_stitch_orphan_dup_isolated_replay",
                            TestDistributedStitchOrphanDuplicateAndIsolatedReplay);
  replayfold::test::RunTest("c99_v11_api_smoke", TestC99V11ApiSmoke);
  return replayfold::test::SummarizeAndExitCode("test_distributed");
}
