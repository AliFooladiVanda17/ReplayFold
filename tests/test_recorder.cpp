#include "test_harness.hpp"

#include "replayfold/cpg_format.hpp"
#include "replayfold/recorder.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using replayfold::ActorId;
using replayfold::BackpressurePolicy;
using replayfold::ClockTag;
using replayfold::CpgEofStatus;
using replayfold::CpgEvent;
using replayfold::CpgEventKind;
using replayfold::CpgReadStatus;
using replayfold::CpgStreamReader;
using replayfold::Diagnostic;
using replayfold::DropReason;
using replayfold::EventId;
using replayfold::EventInput;
using replayfold::OversizePolicy;
using replayfold::Recorder;
using replayfold::RecorderConfig;
using replayfold::RecorderStats;
using replayfold::RecordStatus;
using replayfold::ToString;
using replayfold::ValidateCpgDag;
using replayfold::Verdict;

constexpr auto kWaitTimeout = std::chrono::seconds(15);

void CheckRecordStatus(RecordStatus actual, RecordStatus expected, const char* file, int line,
                       const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_RECORD_STATUS failed",
                                      detail.str());
}

void CheckEofStatus(CpgEofStatus actual, CpgEofStatus expected, const char* file, int line,
                    const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_EOF_STATUS failed", detail.str());
}

#define CHECK_REC_EQ(actual, expected) \
  CheckRecordStatus((actual), (expected), __FILE__, __LINE__, #actual)
#define CHECK_EOF_EQ(actual, expected) \
  CheckEofStatus((actual), (expected), __FILE__, __LINE__, #actual)

class MemorySink final : public replayfold::CpgSink {
public:
  Verdict Write(std::span<const std::uint8_t> bytes, Diagnostic& error) override {
    std::unique_lock<std::mutex> lock(mu_);
    thread_ids_.insert(std::this_thread::get_id());
    ++write_calls_;

    if (gate_armed_) {
      in_write_ = true;
      cv_.notify_all();
      cv_.wait_for(lock, kWaitTimeout, [&]() { return !gate_armed_ || gate_open_; });
      in_write_ = false;
      cv_.notify_all();
    }

    if (fail_on_write_) {
      error.code = "sink_write_error";
      error.message = "synthetic sink write failure";
      return Verdict::kInternalError;
    }
    buf_.insert(buf_.end(), bytes.begin(), bytes.end());
    cv_.notify_all();
    return Verdict::kClean;
  }

  Verdict Flush(bool /*sync_storage*/, Diagnostic& error) override {
    std::lock_guard<std::mutex> lock(mu_);
    thread_ids_.insert(std::this_thread::get_id());
    ++flush_calls_;
    if (fail_on_flush_) {
      error.code = "sink_flush_error";
      error.message = "synthetic sink flush failure";
      return Verdict::kInternalError;
    }
    return Verdict::kClean;
  }

  Verdict Close(Diagnostic& /*error*/) override {
    std::lock_guard<std::mutex> lock(mu_);
    thread_ids_.insert(std::this_thread::get_id());
    ++close_calls_;
    return Verdict::kClean;
  }

  void ArmGate(bool fail_on_write = false) {
    std::lock_guard<std::mutex> lock(mu_);
    gate_armed_ = true;
    gate_open_ = false;
    fail_on_write_ = fail_on_write;
  }

  void OpenGate(bool disarm = true) {
    std::lock_guard<std::mutex> lock(mu_);
    gate_open_ = true;
    if (disarm) {
      gate_armed_ = false;
    }
    cv_.notify_all();
  }

  void SetFailOnFlush(bool fail) {
    std::lock_guard<std::mutex> lock(mu_);
    fail_on_flush_ = fail;
  }

  bool WaitUntilInWrite() {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, kWaitTimeout, [&]() { return in_write_; });
  }

  bool WaitForWriteCallsAtLeast(std::size_t target, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [&]() { return write_calls_ >= target; });
  }

  std::vector<std::uint8_t> Snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    return buf_;
  }

  std::size_t WriteCalls() const {
    std::lock_guard<std::mutex> lock(mu_);
    return write_calls_;
  }

  std::size_t CloseCalls() const {
    std::lock_guard<std::mutex> lock(mu_);
    return close_calls_;
  }

  std::set<std::thread::id> ObservedThreads() const {
    std::lock_guard<std::mutex> lock(mu_);
    return thread_ids_;
  }

private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::uint8_t> buf_;
  std::set<std::thread::id> thread_ids_;
  std::size_t write_calls_ = 0U;
  std::size_t flush_calls_ = 0U;
  std::size_t close_calls_ = 0U;
  bool gate_armed_ = false;
  bool gate_open_ = false;
  bool in_write_ = false;
  bool fail_on_write_ = false;
  bool fail_on_flush_ = false;
};

struct ReadTrace {
  Verdict open_verdict = Verdict::kClean;
  Verdict read_verdict = Verdict::kClean;
  CpgEofStatus eof_status = CpgEofStatus::kNone;
  std::vector<CpgEvent> events;
  std::uint64_t summary_events = 0U;
  std::uint64_t summary_gaps = 0U;
  std::uint64_t summary_dropped = 0U;
};

ReadTrace ColdReadBytes(std::span<const std::uint8_t> bytes) {
  ReadTrace out;
  std::string raw(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  std::istringstream iss(raw, std::ios::binary);
  CpgStreamReader reader;
  Diagnostic err;
  out.open_verdict = reader.OpenStream(iss, {}, /*validate_unique_ids=*/true, &err);
  if (out.open_verdict != Verdict::kClean) {
    out.read_verdict = out.open_verdict;
    out.eof_status = reader.EofStatus();
    return out;
  }
  for (;;) {
    CpgEvent ev;
    CpgReadStatus st = CpgReadStatus::kError;
    const Verdict v = reader.NextEvent(ev, st, err);
    if (v != Verdict::kClean || st == CpgReadStatus::kError) {
      out.read_verdict = v;
      break;
    }
    if (st == CpgReadStatus::kEndOfFile) {
      break;
    }
    out.events.push_back(std::move(ev));
  }
  out.eof_status = reader.EofStatus();
  out.summary_events = reader.Summary().total_events;
  out.summary_gaps = reader.Summary().total_gap_events;
  out.summary_dropped = reader.Summary().total_dropped_events;
  return out;
}

ReadTrace ColdReadFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(ifs)),
                                 std::istreambuf_iterator<char>());
  return ColdReadBytes(data);
}

struct ConservationResult {
  std::uint64_t non_gap_events = 0U;
  std::uint64_t gap_events = 0U;
  std::uint64_t dropped_from_gaps = 0U;
};

ConservationResult VerifyActorConservation(const std::vector<CpgEvent>& events,
                                           const std::map<ActorId, std::uint64_t>& produced) {
  ConservationResult total;
  std::map<ActorId, std::vector<const CpgEvent*>> by_actor;
  for (const auto& ev : events) {
    by_actor[ev.actor_id].push_back(&ev);
  }

  for (const auto& [actor, expected_produced] : produced) {
    CHECK_TRUE(by_actor.find(actor) != by_actor.end());
    if (by_actor.find(actor) == by_actor.end()) {
      continue;
    }
    std::uint64_t prev_seq = 0U;
    std::uint64_t actor_non_gap = 0U;
    std::uint64_t actor_gap_count = 0U;
    std::uint64_t actor_dropped = 0U;
    for (const CpgEvent* ev : by_actor[actor]) {
      CHECK_TRUE(ev->seq_in_actor > prev_seq);
      if (ev->kind == CpgEventKind::kDiscontinuityGap) {
        CHECK_TRUE(ev->gap.has_value());
        if (ev->gap.has_value()) {
          CHECK_EQ(ev->gap->first_dropped_seq, prev_seq + 1U);
          CHECK_EQ(ev->gap->last_dropped_seq, ev->seq_in_actor);
          CHECK_TRUE(ev->gap->dropped_count >= 1U);
          CHECK_EQ(ev->gap->last_dropped_seq - ev->gap->first_dropped_seq + 1U,
                   ev->gap->dropped_count);
          const auto reason = static_cast<std::uint8_t>(ev->gap->drop_reason);
          CHECK_TRUE(reason >= 1U && reason <= 5U);
          actor_dropped += ev->gap->dropped_count;
          ++actor_gap_count;
        }
      } else {
        CHECK_EQ(ev->seq_in_actor, prev_seq + 1U);
        ++actor_non_gap;
      }
      prev_seq = ev->seq_in_actor;
    }
    CHECK_EQ(actor_non_gap + actor_dropped, expected_produced);
    CHECK_EQ(prev_seq, expected_produced);
    if (actor_non_gap < expected_produced) {
      CHECK_TRUE(actor_gap_count > 0U);
    }
    total.non_gap_events += actor_non_gap;
    total.gap_events += actor_gap_count;
    total.dropped_from_gaps += actor_dropped;
  }

  return total;
}

void TestToStringAndInvalidConfig() {
  CHECK_FALSE(ToString(BackpressurePolicy::kBlock).empty());
  CHECK_FALSE(ToString(BackpressurePolicy::kDropWithMarker).empty());
  CHECK_FALSE(ToString(BackpressurePolicy::kFlushAsync).empty());
  CHECK_FALSE(ToString(OversizePolicy::kDropWithMarker).empty());
  CHECK_FALSE(ToString(OversizePolicy::kTruncateWithFlag).empty());
  CHECK_FALSE(ToString(RecordStatus::kOk).empty());
  CHECK_FALSE(ToString(RecordStatus::kDroppedRingFull).empty());
  CHECK_FALSE(ToString(RecordStatus::kDroppedOversize).empty());
  CHECK_FALSE(ToString(RecordStatus::kStopped).empty());
  CHECK_FALSE(ToString(RecordStatus::kConsumerError).empty());
  CHECK_FALSE(ToString(RecordStatus::kInvalidInput).empty());

  auto sink = std::make_shared<MemorySink>();
  std::unique_ptr<Recorder> rec;
  Diagnostic err;
  RecorderConfig cfg;

  for (std::size_t bad_cap : {0U, 1U, 3U, 6U, 2097152U}) {
    cfg.ring_capacity = bad_cap;
    CHECK_NE(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
    CHECK_TRUE(rec == nullptr);
  }
  cfg.ring_capacity = 8U;
  CHECK_NE(Recorder::OpenSink(nullptr, cfg, rec, err), Verdict::kClean);
  CHECK_TRUE(rec == nullptr);
}

void TestRejectCallerDiscontinuityGapAndBasicRecordOp() {
  auto sink = std::make_shared<MemorySink>();
  RecorderConfig cfg;
  cfg.ring_capacity = 8U;
  std::unique_ptr<Recorder> rec;
  Diagnostic err;
  CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
  CHECK_TRUE(rec->IsRunning());

  EventInput gap_in;
  gap_in.kind = CpgEventKind::kDiscontinuityGap;
  gap_in.op_descriptor = "forged_gap";
  CHECK_REC_EQ(rec->Record(gap_in), RecordStatus::kInvalidInput);

  const std::vector<std::uint8_t> in_bytes = {1U, 2U, 3U};
  const std::vector<std::uint8_t> out_bytes = {4U, 5U};
  EventId id = 0U;
  CHECK_REC_EQ(rec->RecordOp("hello", in_bytes, out_bytes, &id), RecordStatus::kOk);
  CHECK_TRUE(id >= 1U);

  CHECK_EQ(rec->Stop(err), Verdict::kClean);
  CHECK_EQ(rec->Stop(err), Verdict::kClean);  // Idempotent Stop().
  CHECK_FALSE(rec->IsRunning());

  const auto trace = ColdReadBytes(sink->Snapshot());
  CHECK_EQ(trace.open_verdict, Verdict::kClean);
  CHECK_EQ(trace.read_verdict, Verdict::kClean);
  CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
  CHECK_EQ(trace.events.size(), 1U);
  CHECK_EQ(trace.events[0].event_id, id);
  CHECK_EQ(trace.events[0].seq_in_actor, 1U);
  CHECK_EQ(trace.events[0].op_descriptor, "hello");
  CHECK_TRUE(trace.events[0].input_bytes == in_bytes);
  CHECK_TRUE(trace.events[0].output_bytes == out_bytes);
}

void TestMultiThreadedDropWithMarkerConservation() {
  struct Case {
    std::size_t threads;
    std::size_t events_per_thread;
    std::size_t ring_cap;
  };
  const std::array<Case, 3> cases = {{
      {4U, 1500U, 4U},
      {8U, 800U, 8U},
      {16U, 400U, 64U},
  }};

  for (const auto& tc : cases) {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = tc.ring_cap;
    cfg.backpressure = BackpressurePolicy::kDropWithMarker;
    cfg.max_chunk_events = 32U;
    cfg.drain_batch_size = 16U;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);

    std::mutex map_mu;
    std::map<ActorId, std::uint64_t> produced;
    std::atomic<std::uint64_t> dropped_local{0U};
    std::atomic<std::uint64_t> bad_actor{0U};
    std::atomic<std::uint64_t> bad_status{0U};
    std::vector<std::thread> workers;
    workers.reserve(tc.threads);
    for (std::size_t t = 0U; t < tc.threads; ++t) {
      workers.emplace_back([&, t]() {
        const ActorId actor = rec->CurrentActorId();
        if (actor < 1U) {
          bad_actor.fetch_add(1U, std::memory_order_relaxed);
        }
        const std::string desc = "t" + std::to_string(t);
        for (std::size_t i = 0U; i < tc.events_per_thread; ++i) {
          const RecordStatus st = rec->RecordOp(desc);
          if (st == RecordStatus::kDroppedRingFull) {
            dropped_local.fetch_add(1U, std::memory_order_relaxed);
          } else if (st != RecordStatus::kOk) {
            bad_status.fetch_add(1U, std::memory_order_relaxed);
          }
        }
        std::lock_guard<std::mutex> lock(map_mu);
        produced[actor] = static_cast<std::uint64_t>(tc.events_per_thread);
      });
    }
    for (auto& w : workers) {
      w.join();
    }
    CHECK_EQ(bad_actor.load(), 0U);
    CHECK_EQ(bad_status.load(), 0U);
    CHECK_EQ(rec->Stop(err), Verdict::kClean);

    const RecorderStats stats = rec->Stats();
    const auto trace = ColdReadBytes(sink->Snapshot());
    CHECK_EQ(trace.open_verdict, Verdict::kClean);
    CHECK_EQ(trace.read_verdict, Verdict::kClean);
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);

    const auto cons = VerifyActorConservation(trace.events, produced);
    const std::uint64_t total_produced =
        static_cast<std::uint64_t>(tc.threads * tc.events_per_thread);
    CHECK_EQ(cons.non_gap_events + cons.dropped_from_gaps, total_produced);
    CHECK_EQ(cons.dropped_from_gaps, dropped_local.load());
    CHECK_EQ(stats.produced, total_produced);
    CHECK_EQ(stats.dropped_events, cons.dropped_from_gaps);
    CHECK_EQ(stats.dropped_ring_full + stats.dropped_oversize, stats.dropped_events);
    CHECK_EQ(stats.delivered_gap_events, cons.gap_events);
    CHECK_EQ(stats.delivered_events, trace.summary_events);
    CHECK_EQ(trace.summary_events, trace.events.size());
    CHECK_EQ(trace.summary_gaps, cons.gap_events);

    const auto dag = ValidateCpgDag(trace.events);
    CHECK_EQ(dag.verdict, Verdict::kClean);
    CHECK_EQ(dag.has_gaps, cons.gap_events > 0U);
  }
}

void TestFinalDropBeforeThreadExit() {
  // Case 1: Ring-full drop as the thread's very last action before exit.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = 4U;
    cfg.backpressure = BackpressurePolicy::kDropWithMarker;
    cfg.max_chunk_events = 1U;
    cfg.max_chunk_bytes = 84U;
    cfg.drain_batch_size = 1U;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
    sink->ArmGate();

    ActorId worker_actor = 0U;
    std::uint64_t worker_produced = 0U;
    RecordStatus warmup_status = RecordStatus::kInvalidInput;
    bool waited_in_write = false;
    RecordStatus last_status = RecordStatus::kOk;
    std::thread worker([&]() {
      worker_actor = rec->CurrentActorId();
      warmup_status = rec->RecordOp("warmup");
      ++worker_produced;
      waited_in_write = sink->WaitUntilInWrite();
      for (int i = 0; i < 32; ++i) {
        last_status = rec->RecordOp("burst");
        ++worker_produced;
      }
    });
    worker.join();
    CHECK_REC_EQ(warmup_status, RecordStatus::kOk);
    CHECK_TRUE(waited_in_write);
    CHECK_REC_EQ(last_status, RecordStatus::kDroppedRingFull);

    sink->OpenGate();
    CHECK_EQ(rec->Stop(err), Verdict::kClean);

    const auto trace = ColdReadBytes(sink->Snapshot());
    CHECK_EQ(trace.read_verdict, Verdict::kClean);
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
    const auto cons = VerifyActorConservation(trace.events, {{worker_actor, worker_produced}});
    CHECK_TRUE(cons.gap_events >= 1U);
    CHECK_TRUE(cons.dropped_from_gaps >= 1U);
    CHECK_EQ(ValidateCpgDag(trace.events).verdict, Verdict::kClean);
  }

  // Case 2: Oversize drop as the thread's very last action before exit.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = 8U;
    cfg.oversize = OversizePolicy::kDropWithMarker;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);

    ActorId worker_actor = 0U;
    RecordStatus first_status = RecordStatus::kInvalidInput;
    RecordStatus second_status = RecordStatus::kInvalidInput;
    std::thread worker([&]() {
      worker_actor = rec->CurrentActorId();
      first_status = rec->RecordOp("ok");
      const std::vector<std::uint8_t> big(replayfold::kRecorderMaxInlineBytes + 64U, 0x42U);
      second_status = rec->RecordOp("too_big", big);
    });
    worker.join();
    CHECK_REC_EQ(first_status, RecordStatus::kOk);
    CHECK_REC_EQ(second_status, RecordStatus::kDroppedOversize);

    CHECK_EQ(rec->Stop(err), Verdict::kClean);
    const auto trace = ColdReadBytes(sink->Snapshot());
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
    const auto cons = VerifyActorConservation(trace.events, {{worker_actor, 2U}});
    CHECK_EQ(cons.non_gap_events, 1U);
    CHECK_EQ(cons.gap_events, 1U);
    CHECK_EQ(cons.dropped_from_gaps, 1U);
    CHECK_EQ(trace.events.back().kind, CpgEventKind::kDiscontinuityGap);
    CHECK_TRUE(trace.events.back().gap.has_value());
    CHECK_EQ(trace.events.back().gap->drop_reason, DropReason::kPayloadOversize);
  }
}

void TestDropThenIdleFlushNoDoubleEmit() {
  auto sink = std::make_shared<MemorySink>();
  RecorderConfig cfg;
  cfg.ring_capacity = 4U;
  cfg.backpressure = BackpressurePolicy::kDropWithMarker;
  cfg.max_chunk_events = 1U;
  cfg.max_chunk_bytes = 84U;
  cfg.drain_batch_size = 1U;
  std::unique_ptr<Recorder> rec;
  Diagnostic err;
  CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
  sink->ArmGate();

  std::mutex mu;
  std::condition_variable cv;
  bool burst_done = false;
  bool push_final = false;
  ActorId worker_actor = 0U;
  std::uint64_t burst_count = 0U;
  std::uint64_t drop_count = 0U;

  RecordStatus warmup_status = RecordStatus::kInvalidInput;
  bool waited_in_write = false;
  RecordStatus after_flush_status = RecordStatus::kInvalidInput;

  std::thread worker([&]() {
    worker_actor = rec->CurrentActorId();
    warmup_status = rec->RecordOp("warmup");
    ++burst_count;
    waited_in_write = sink->WaitUntilInWrite();
    for (int i = 0; i < 24; ++i) {
      const RecordStatus st = rec->RecordOp("burst");
      ++burst_count;
      if (st == RecordStatus::kDroppedRingFull) {
        ++drop_count;
      }
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      burst_done = true;
    }
    cv.notify_all();

    std::unique_lock<std::mutex> lock(mu);
    cv.wait_for(lock, kWaitTimeout, [&]() { return push_final; });
    after_flush_status = rec->RecordOp("after_flush");
  });

  {
    std::unique_lock<std::mutex> lock(mu);
    CHECK_TRUE(cv.wait_for(lock, kWaitTimeout, [&]() { return burst_done; }));
  }
  CHECK_REC_EQ(warmup_status, RecordStatus::kOk);
  CHECK_TRUE(waited_in_write);
  CHECK_TRUE(drop_count >= 1U);

  // Release sink and call idle Flush() while worker stays alive and silent.
  sink->OpenGate();
  CHECK_EQ(rec->Flush(false, err), Verdict::kClean);

  const auto mid_trace = ColdReadBytes(sink->Snapshot());
  CHECK_EQ(mid_trace.open_verdict, Verdict::kClean);
  CHECK_EQ(mid_trace.read_verdict, Verdict::kClean);
  CHECK_EOF_EQ(mid_trace.eof_status, CpgEofStatus::kEofTruncatedCleanBoundary);
  const auto mid_cons = VerifyActorConservation(mid_trace.events, {{worker_actor, burst_count}});
  CHECK_EQ(mid_cons.dropped_from_gaps, drop_count);
  CHECK_TRUE(mid_cons.gap_events >= 1U);

  // Now let worker push one more event and verify NO double-emission of prior drops.
  {
    std::lock_guard<std::mutex> lock(mu);
    push_final = true;
  }
  cv.notify_all();
  worker.join();
  CHECK_REC_EQ(after_flush_status, RecordStatus::kOk);

  CHECK_EQ(rec->Flush(false, err), Verdict::kClean);
  CHECK_EQ(rec->Stop(err), Verdict::kClean);

  const auto final_trace = ColdReadBytes(sink->Snapshot());
  CHECK_EOF_EQ(final_trace.eof_status, CpgEofStatus::kEofComplete);
  const auto final_cons =
      VerifyActorConservation(final_trace.events, {{worker_actor, burst_count + 1U}});
  CHECK_EQ(final_cons.dropped_from_gaps, drop_count);
  CHECK_EQ(final_cons.gap_events, mid_cons.gap_events);
  CHECK_EQ(ValidateCpgDag(final_trace.events).verdict, Verdict::kClean);
}

void TestFlushAsyncWatermarkAndOverflowConservation() {
  // High-watermark wake check with very long flush_interval_ms.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = 8U;
    cfg.high_watermark_percent = 50U;
    cfg.backpressure = BackpressurePolicy::kFlushAsync;
    cfg.flush_interval_ms = 60000U;
    cfg.max_chunk_events = 4U;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
    const std::size_t baseline_writes = sink->WriteCalls();

    for (int i = 0; i < 6; ++i) {
      CHECK_REC_EQ(rec->RecordOp("wm"), RecordStatus::kOk);
    }
    CHECK_TRUE(sink->WaitForWriteCallsAtLeast(baseline_writes + 1U, std::chrono::seconds(5)));
    CHECK_EQ(rec->Stop(err), Verdict::kClean);
  }

  // Overflow under kFlushAsync still emits lossless gap markers.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = 4U;
    cfg.high_watermark_percent = 50U;
    cfg.backpressure = BackpressurePolicy::kFlushAsync;
    cfg.max_chunk_events = 1U;
    cfg.max_chunk_bytes = 84U;
    cfg.drain_batch_size = 1U;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
    sink->ArmGate();

    ActorId a1 = 0U;
    RecordStatus warmup_status = RecordStatus::kInvalidInput;
    bool waited_in_write = false;
    std::atomic<std::uint64_t> dropped{0U};
    std::atomic<std::uint64_t> bad_status{0U};
    std::thread t([&]() {
      a1 = rec->CurrentActorId();
      warmup_status = rec->RecordOp("warmup");
      waited_in_write = sink->WaitUntilInWrite();
      for (int i = 0; i < 40; ++i) {
        const RecordStatus st = rec->RecordOp("burst");
        if (st == RecordStatus::kDroppedRingFull) {
          dropped.fetch_add(1U, std::memory_order_relaxed);
        } else if (st != RecordStatus::kOk) {
          bad_status.fetch_add(1U, std::memory_order_relaxed);
        }
      }
    });
    t.join();
    CHECK_REC_EQ(warmup_status, RecordStatus::kOk);
    CHECK_TRUE(waited_in_write);
    CHECK_EQ(bad_status.load(), 0U);
    CHECK_TRUE(dropped.load() > 0U);
    sink->OpenGate();
    CHECK_EQ(rec->Stop(err), Verdict::kClean);

    const auto trace = ColdReadBytes(sink->Snapshot());
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
    const auto cons = VerifyActorConservation(trace.events, {{a1, 41U}});
    CHECK_EQ(cons.dropped_from_gaps, dropped.load());
    CHECK_EQ(ValidateCpgDag(trace.events).verdict, Verdict::kClean);
  }
}

void TestBlockZeroDropsStopAndFailingSinkWakeup() {
  // Zero drops under kBlock backpressure.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = 4U;
    cfg.backpressure = BackpressurePolicy::kBlock;
    cfg.max_chunk_events = 8U;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);

    constexpr std::size_t kThreads = 4U;
    constexpr std::size_t kPerThread = 500U;
    std::mutex map_mu;
    std::map<ActorId, std::uint64_t> produced;
    std::atomic<std::uint64_t> bad_status{0U};
    std::vector<std::thread> workers;
    for (std::size_t t = 0U; t < kThreads; ++t) {
      workers.emplace_back([&]() {
        const ActorId actor = rec->CurrentActorId();
        for (std::size_t i = 0U; i < kPerThread; ++i) {
          if (rec->RecordOp("blk") != RecordStatus::kOk) {
            bad_status.fetch_add(1U, std::memory_order_relaxed);
          }
        }
        std::lock_guard<std::mutex> lock(map_mu);
        produced[actor] = static_cast<std::uint64_t>(kPerThread);
      });
    }
    for (auto& w : workers) {
      w.join();
    }
    CHECK_EQ(bad_status.load(), 0U);
    CHECK_EQ(rec->Stop(err), Verdict::kClean);

    const RecorderStats stats = rec->Stats();
    CHECK_EQ(stats.dropped_events, 0U);
    CHECK_EQ(stats.delivered_gap_events, 0U);
    const auto trace = ColdReadBytes(sink->Snapshot());
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
    const auto cons = VerifyActorConservation(trace.events, produced);
    CHECK_EQ(cons.non_gap_events, static_cast<std::uint64_t>(kThreads * kPerThread));
    const auto dag = ValidateCpgDag(trace.events);
    CHECK_EQ(dag.verdict, Verdict::kClean);
    CHECK_FALSE(dag.has_gaps);
  }

  // Concurrent Stop() wakes kBlock producers cleanly with bounded exit.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = 2U;
    cfg.backpressure = BackpressurePolicy::kBlock;
    cfg.max_chunk_events = 1U;
    cfg.max_chunk_bytes = 84U;
    cfg.drain_batch_size = 1U;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
    sink->ArmGate();

    CHECK_REC_EQ(rec->RecordOp("warmup"), RecordStatus::kOk);
    CHECK_TRUE(sink->WaitUntilInWrite());

    std::atomic<int> started{0};
    std::atomic<int> finished{0};
    std::atomic<int> bad_status{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&]() {
        started.fetch_add(1, std::memory_order_release);
        for (int i = 0; i < 8; ++i) {
          const RecordStatus st = rec->RecordOp("blocked");
          if (st != RecordStatus::kOk && st != RecordStatus::kStopped) {
            bad_status.fetch_add(1, std::memory_order_relaxed);
          }
          if (st == RecordStatus::kStopped) {
            break;
          }
        }
        finished.fetch_add(1, std::memory_order_release);
      });
    }
    while (started.load(std::memory_order_acquire) < 4) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    Diagnostic stop_err;
    Verdict stop_verdict = Verdict::kInternalError;
    std::thread stopper([&]() { stop_verdict = rec->Stop(stop_err); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    sink->OpenGate();

    stopper.join();
    for (auto& w : workers) {
      w.join();
    }
    CHECK_EQ(stop_verdict, Verdict::kClean);
    CHECK_EQ(finished.load(), 4);
    CHECK_EQ(bad_status.load(), 0);
  }

  // Failing custom CpgSink wakes blocked kBlock producers with kConsumerError.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = 2U;
    cfg.backpressure = BackpressurePolicy::kBlock;
    cfg.max_chunk_events = 1U;
    cfg.max_chunk_bytes = 84U;
    cfg.drain_batch_size = 1U;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
    sink->ArmGate(/*fail_on_write=*/true);

    CHECK_REC_EQ(rec->RecordOp("warmup"), RecordStatus::kOk);
    CHECK_TRUE(sink->WaitUntilInWrite());

    std::atomic<int> saw_consumer_err{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&]() {
        for (int i = 0; i < 8; ++i) {
          const RecordStatus st = rec->RecordOp("wait_err");
          if (st == RecordStatus::kConsumerError) {
            saw_consumer_err.fetch_add(1, std::memory_order_relaxed);
            return;
          }
        }
      });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    sink->OpenGate();

    for (auto& w : workers) {
      w.join();
    }
    CHECK_EQ(saw_consumer_err.load(), 4);
    Diagnostic last_err;
    CHECK_NE(rec->LastError(last_err), Verdict::kClean);
    Diagnostic stop_err;
    CHECK_NE(rec->Stop(stop_err), Verdict::kClean);
  }
}

void TestOversizePolicies() {
  // Default kDropWithMarker.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.oversize = OversizePolicy::kDropWithMarker;
    cfg.feature_flags = replayfold::kRftbFeatVectorClock;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);

    const ActorId a = rec->CurrentActorId();
    const std::vector<std::uint8_t> big(replayfold::kRecorderMaxInlineBytes + 50U, 0x33U);
    const std::vector<EventId> many_deps(replayfold::kRecorderMaxInlineDeps + 2U, 1U);

    CHECK_REC_EQ(rec->RecordOp("big_in", big), RecordStatus::kDroppedOversize);
    CHECK_REC_EQ(rec->RecordOp("big_out", {}, big), RecordStatus::kDroppedOversize);

    EventInput snap_in;
    snap_in.kind = CpgEventKind::kCheckpoint;
    snap_in.op_descriptor = "big_snap";
    snap_in.has_state_snapshot = true;
    snap_in.state_snapshot_bytes = big;
    CHECK_REC_EQ(rec->Record(snap_in), RecordStatus::kDroppedOversize);

    EventInput deps_in;
    deps_in.op_descriptor = "big_deps";
    deps_in.causal_deps = many_deps;
    CHECK_REC_EQ(rec->Record(deps_in), RecordStatus::kDroppedOversize);

    EventInput clk_in;
    clk_in.op_descriptor = "big_clk";
    clk_in.clock_tag = ClockTag::kVectorClock;
    clk_in.clock_bytes = big;
    CHECK_REC_EQ(rec->Record(clk_in), RecordStatus::kDroppedOversize);

    CHECK_REC_EQ(rec->RecordOp("ok"), RecordStatus::kOk);
    CHECK_EQ(rec->Stop(err), Verdict::kClean);

    const auto trace = ColdReadBytes(sink->Snapshot());
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
    const auto cons = VerifyActorConservation(trace.events, {{a, 6U}});
    CHECK_EQ(cons.non_gap_events, 1U);
    CHECK_EQ(cons.dropped_from_gaps, 5U);
    CHECK_EQ(rec->Stats().dropped_oversize, 5U);
  }

  // kTruncateWithFlag truncates input/output/snapshot with flags; deps/clock still drop cleanly.
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.oversize = OversizePolicy::kTruncateWithFlag;
    cfg.feature_flags = replayfold::kRftbFeatVectorClock;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);

    const ActorId a = rec->CurrentActorId();
    const std::vector<std::uint8_t> big(replayfold::kRecorderMaxInlineBytes + 100U, 0x7AU);
    const std::vector<EventId> many_deps(replayfold::kRecorderMaxInlineDeps + 2U, 1U);

    CHECK_REC_EQ(rec->RecordOp("trunc_in", big), RecordStatus::kOk);
    CHECK_REC_EQ(rec->RecordOp("trunc_out", {}, big), RecordStatus::kOk);

    EventInput snap_in;
    snap_in.kind = CpgEventKind::kCheckpoint;
    snap_in.op_descriptor = "trunc_snap";
    snap_in.has_state_snapshot = true;
    snap_in.state_snapshot_bytes = big;
    CHECK_REC_EQ(rec->Record(snap_in), RecordStatus::kOk);

    EventInput deps_in;
    deps_in.op_descriptor = "drop_deps";
    deps_in.causal_deps = many_deps;
    CHECK_REC_EQ(rec->Record(deps_in), RecordStatus::kDroppedOversize);

    EventInput clk_in;
    clk_in.op_descriptor = "drop_clk";
    clk_in.clock_tag = ClockTag::kVectorClock;
    clk_in.clock_bytes = big;
    CHECK_REC_EQ(rec->Record(clk_in), RecordStatus::kDroppedOversize);

    CHECK_EQ(rec->Stop(err), Verdict::kClean);

    const auto trace = ColdReadBytes(sink->Snapshot());
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
    const auto cons = VerifyActorConservation(trace.events, {{a, 5U}});
    CHECK_EQ(cons.non_gap_events, 3U);
    CHECK_EQ(cons.dropped_from_gaps, 2U);

    CHECK_TRUE((trace.events[0].event_flags & replayfold::kCpgFlagInputTruncated) != 0U);
    CHECK_TRUE(trace.events[0].input_bytes.size() <= replayfold::kRecorderMaxInlineBytes);
    CHECK_TRUE((trace.events[1].event_flags & replayfold::kCpgFlagOutputTruncated) != 0U);
    CHECK_TRUE(trace.events[1].output_bytes.size() <= replayfold::kRecorderMaxInlineBytes);
    CHECK_TRUE((trace.events[2].event_flags & replayfold::kCpgFlagHasStateSnapshot) != 0U);
    CHECK_TRUE((trace.events[2].event_flags & replayfold::kCpgFlagSnapshotTruncated) != 0U);
    CHECK_TRUE(trace.events[2].state_snapshot_bytes.size() <= replayfold::kRecorderMaxInlineBytes);
    CHECK_EQ(ValidateCpgDag(trace.events).verdict, Verdict::kClean);
  }
}

void TestFileColdReadAndNoClobber() {
  replayfold::test::ScopedTempDir tmp("rf-rec-file");
  const auto path = tmp.path() / "mt_trace.rftb";

  // Existing file must not be clobbered when force_overwrite == false.
  {
    std::ofstream ofs(path, std::ios::binary);
    ofs << "KEEP_ME";
  }
  {
    RecorderConfig cfg;
    cfg.force_overwrite = false;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_NE(Recorder::OpenFile(path, cfg, rec, err), Verdict::kClean);
    CHECK_TRUE(rec == nullptr);
    std::ifstream ifs(path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    CHECK_EQ(content, "KEEP_ME");
  }

  // Record multi-threaded trace to disk with force_overwrite == true and cold-read.
  {
    RecorderConfig cfg;
    cfg.force_overwrite = true;
    cfg.ring_capacity = 64U;
    cfg.backpressure = BackpressurePolicy::kBlock;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenFile(path, cfg, rec, err), Verdict::kClean);

    constexpr std::size_t kThreads = 4U;
    constexpr std::size_t kPerThread = 250U;
    std::mutex map_mu;
    std::map<ActorId, std::uint64_t> produced;
    std::atomic<std::uint64_t> bad_status{0U};
    std::vector<std::thread> workers;
    for (std::size_t t = 0U; t < kThreads; ++t) {
      workers.emplace_back([&, t]() {
        const ActorId actor = rec->CurrentActorId();
        const std::string op = "w" + std::to_string(t);
        for (std::size_t i = 0U; i < kPerThread; ++i) {
          if (rec->RecordOp(op) != RecordStatus::kOk) {
            bad_status.fetch_add(1U, std::memory_order_relaxed);
          }
        }
        std::lock_guard<std::mutex> lock(map_mu);
        produced[actor] = static_cast<std::uint64_t>(kPerThread);
      });
    }
    for (auto& w : workers) {
      w.join();
    }
    CHECK_EQ(bad_status.load(), 0U);
    CHECK_EQ(rec->Stop(err), Verdict::kClean);

    const auto trace = ColdReadFile(path);
    CHECK_EQ(trace.open_verdict, Verdict::kClean);
    CHECK_EQ(trace.read_verdict, Verdict::kClean);
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
    const auto cons = VerifyActorConservation(trace.events, produced);
    CHECK_EQ(cons.non_gap_events, static_cast<std::uint64_t>(kThreads * kPerThread));
    CHECK_EQ(ValidateCpgDag(trace.events).verdict, Verdict::kClean);
  }

  // Destructor auto-stops cleanly when Stop() is not called explicitly.
  const auto auto_path = tmp.path() / "auto_stop.rftb";
  {
    RecorderConfig cfg;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenFile(auto_path, cfg, rec, err), Verdict::kClean);
    CHECK_REC_EQ(rec->RecordOp("auto"), RecordStatus::kOk);
    // Deliberately drop rec without calling Stop().
  }
  const auto auto_trace = ColdReadFile(auto_path);
  CHECK_EOF_EQ(auto_trace.eof_status, CpgEofStatus::kEofComplete);
  CHECK_EQ(auto_trace.events.size(), 1U);
}

void TestLifetimeSafetyAndRepeatedCyclesAba() {
  // Scenario A: Stop() called while worker still alive; worker calls Record() after Stop().
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);

    std::mutex mu;
    std::condition_variable cv;
    bool recorded = false;
    bool stopped = false;

    RecordStatus before_stop_status = RecordStatus::kInvalidInput;
    ActorId after_stop_actor = 999U;
    RecordStatus after_stop_status = RecordStatus::kInvalidInput;
    std::thread worker([&]() {
      before_stop_status = rec->RecordOp("before_stop");
      {
        std::lock_guard<std::mutex> lock(mu);
        recorded = true;
      }
      cv.notify_all();
      std::unique_lock<std::mutex> lock(mu);
      cv.wait_for(lock, kWaitTimeout, [&]() { return stopped; });
      after_stop_actor = rec->CurrentActorId();
      after_stop_status = rec->RecordOp("after_stop");
    });

    {
      std::unique_lock<std::mutex> lock(mu);
      CHECK_TRUE(cv.wait_for(lock, kWaitTimeout, [&]() { return recorded; }));
    }
    CHECK_EQ(rec->Stop(err), Verdict::kClean);
    {
      std::lock_guard<std::mutex> lock(mu);
      stopped = true;
    }
    cv.notify_all();
    worker.join();
    CHECK_REC_EQ(before_stop_status, RecordStatus::kOk);
    CHECK_EQ(after_stop_actor, 0U);
    CHECK_REC_EQ(after_stop_status, RecordStatus::kStopped);
  }

  // Scenario B: Recorder destroyed BEFORE worker thread exits (thread_local teardown after
  // ~Recorder()).
  {
    auto sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    std::unique_ptr<Recorder> rec;
    Diagnostic err;
    CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);

    std::mutex mu;
    std::condition_variable cv;
    bool recorded = false;
    bool destroyed = false;

    RecordStatus live_status = RecordStatus::kInvalidInput;
    std::thread worker([&]() {
      live_status = rec->RecordOp("live");
      {
        std::lock_guard<std::mutex> lock(mu);
        recorded = true;
      }
      cv.notify_all();
      std::unique_lock<std::mutex> lock(mu);
      cv.wait_for(lock, kWaitTimeout, [&]() { return destroyed; });
      // Thread exits now, destroying thread_local ring handle after ~Recorder().
    });

    {
      std::unique_lock<std::mutex> lock(mu);
      CHECK_TRUE(cv.wait_for(lock, kWaitTimeout, [&]() { return recorded; }));
    }
    CHECK_EQ(rec->Stop(err), Verdict::kClean);
    rec.reset();
    {
      std::lock_guard<std::mutex> lock(mu);
      destroyed = true;
    }
    cv.notify_all();
    worker.join();
    CHECK_REC_EQ(live_status, RecordStatus::kOk);
    CHECK_EQ(ColdReadBytes(sink->Snapshot()).events.size(), 1U);
  }

  // Scenario C: Repeated Recorder create/destroy cycles on the same persistent threads (zero ABA).
  {
    constexpr std::size_t kThreads = 4U;
    constexpr std::size_t kCycles = 12U;
    constexpr std::size_t kEventsPerCycle = 40U;

    std::mutex mu;
    std::condition_variable cv;
    std::size_t epoch = 0U;
    std::size_t done_in_epoch = 0U;
    bool shutdown = false;
    Recorder* current_rec = nullptr;

    std::atomic<std::uint64_t> bad_actor{0U};
    std::atomic<std::uint64_t> bad_status{0U};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (std::size_t t = 0U; t < kThreads; ++t) {
      workers.emplace_back([&, t]() {
        std::size_t local_epoch = 0U;
        for (;;) {
          Recorder* r = nullptr;
          {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, kWaitTimeout, [&]() { return epoch > local_epoch || shutdown; });
            if (shutdown && epoch == local_epoch) {
              return;
            }
            local_epoch = epoch;
            r = current_rec;
          }
          if (r->CurrentActorId() < 1U) {
            bad_actor.fetch_add(1U, std::memory_order_relaxed);
          }
          const std::string op = "c" + std::to_string(local_epoch) + "_t" + std::to_string(t);
          for (std::size_t i = 0U; i < kEventsPerCycle; ++i) {
            if (r->RecordOp(op) != RecordStatus::kOk) {
              bad_status.fetch_add(1U, std::memory_order_relaxed);
            }
          }
          {
            std::lock_guard<std::mutex> lock(mu);
            ++done_in_epoch;
          }
          cv.notify_all();
        }
      });
    }

    for (std::size_t c = 0U; c < kCycles; ++c) {
      auto sink = std::make_shared<MemorySink>();
      RecorderConfig cfg;
      cfg.ring_capacity = 16U;
      cfg.backpressure = BackpressurePolicy::kBlock;
      std::unique_ptr<Recorder> rec;
      Diagnostic err;
      CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);
      {
        std::lock_guard<std::mutex> lock(mu);
        current_rec = rec.get();
        done_in_epoch = 0U;
        ++epoch;
      }
      cv.notify_all();
      {
        std::unique_lock<std::mutex> lock(mu);
        CHECK_TRUE(cv.wait_for(lock, kWaitTimeout, [&]() { return done_in_epoch == kThreads; }));
        current_rec = nullptr;
      }
      CHECK_EQ(rec->Stop(err), Verdict::kClean);
      rec.reset();

      const auto trace = ColdReadBytes(sink->Snapshot());
      CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
      CHECK_EQ(trace.events.size(), kThreads * kEventsPerCycle);
      CHECK_EQ(ValidateCpgDag(trace.events).verdict, Verdict::kClean);
    }

    {
      std::lock_guard<std::mutex> lock(mu);
      shutdown = true;
    }
    cv.notify_all();
    for (auto& w : workers) {
      w.join();
    }
    CHECK_EQ(bad_actor.load(), 0U);
    CHECK_EQ(bad_status.load(), 0U);
  }
}

void TestSinkThreadAffinity() {
  auto sink = std::make_shared<MemorySink>();
  RecorderConfig cfg;
  cfg.ring_capacity = 16U;
  cfg.backpressure = BackpressurePolicy::kBlock;
  cfg.max_chunk_events = 4U;
  std::unique_ptr<Recorder> rec;
  Diagnostic err;
  CHECK_EQ(Recorder::OpenSink(sink, cfg, rec, err), Verdict::kClean);

  std::mutex ids_mu;
  std::set<std::thread::id> producer_ids;
  std::atomic<std::uint64_t> bad_status{0U};
  std::vector<std::thread> workers;
  for (int t = 0; t < 4; ++t) {
    workers.emplace_back([&]() {
      {
        std::lock_guard<std::mutex> lock(ids_mu);
        producer_ids.insert(std::this_thread::get_id());
      }
      for (int i = 0; i < 30; ++i) {
        if (rec->RecordOp("aff") != RecordStatus::kOk) {
          bad_status.fetch_add(1U, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  CHECK_EQ(bad_status.load(), 0U);
  CHECK_EQ(rec->Flush(false, err), Verdict::kClean);
  CHECK_EQ(rec->Stop(err), Verdict::kClean);
  CHECK_EQ(rec->Stop(err), Verdict::kClean);

  const auto sink_threads = sink->ObservedThreads();
  CHECK_EQ(sink_threads.size(), 1U);
  CHECK_EQ(sink->CloseCalls(), 1U);
  if (!sink_threads.empty()) {
    const std::thread::id consumer_id = *sink_threads.begin();
    CHECK_TRUE(producer_ids.find(consumer_id) == producer_ids.end());
  }
}

void TestAuditRegressions() {
  Diagnostic err;
  auto sink = std::make_shared<MemorySink>();
  std::unique_ptr<Recorder> rec;

  // 1. Reject pathological id_block_size, flush_interval_ms, and undersized chunk/record limits.
  {
    RecorderConfig bad;
    bad.id_block_size = (1ULL << 63U);
    CHECK_NE(Recorder::OpenSink(sink, bad, rec, err), Verdict::kClean);
  }
  {
    RecorderConfig bad;
    bad.flush_interval_ms = 60001U;
    CHECK_NE(Recorder::OpenSink(sink, bad, rec, err), Verdict::kClean);
  }
  {
    RecorderConfig bad;
    bad.max_chunk_bytes = 52U;
    CHECK_NE(Recorder::OpenSink(sink, bad, rec, err), Verdict::kClean);
  }
  {
    RecorderConfig bad;
    bad.cpg_limits.max_record_bytes = 79U;
    CHECK_NE(Recorder::OpenSink(sink, bad, rec, err), Verdict::kClean);
  }
  {
    RecorderConfig bad;
    bad.cpg_limits.max_payload_bytes = 83U;
    CHECK_NE(Recorder::OpenSink(sink, bad, rec, err), Verdict::kClean);
  }
  {
    RecorderConfig bad;
    bad.cpg_limits.max_chunk_bytes = 103U;
    CHECK_NE(Recorder::OpenSink(sink, bad, rec, err), Verdict::kClean);
  }

  // 2. OpenFile with invalid config must neither create nor truncate files.
  {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "replayfold_rec_audit_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);
    const auto missing_path = tmp_dir / "should_not_exist.rftb";
    const auto existing_path = tmp_dir / "preserve_me.rftb";
    {
      std::ofstream out(existing_path, std::ios::binary);
      out << "PRESERVE";
    }
    RecorderConfig bad;
    bad.ring_capacity = 3U;
    bad.force_overwrite = true;
    CHECK_NE(Recorder::OpenFile(missing_path, bad, rec, err), Verdict::kClean);
    CHECK_FALSE(std::filesystem::exists(missing_path));
    CHECK_NE(Recorder::OpenFile(existing_path, bad, rec, err), Verdict::kClean);
    {
      std::ifstream in(existing_path, std::ios::binary);
      const std::string body((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
      CHECK_EQ(body, "PRESERVE");
    }
    std::filesystem::remove_all(tmp_dir, ec);
  }

  // 3. Single oversize drop after Flush() of a prior ring-full drop must be
  //    labeled kPayloadOversize (not sticky kMixed).
  {
    auto gated_sink = std::make_shared<MemorySink>();
    RecorderConfig cfg;
    cfg.ring_capacity = 4U;
    cfg.backpressure = BackpressurePolicy::kDropWithMarker;
    cfg.oversize = OversizePolicy::kDropWithMarker;
    cfg.max_chunk_events = 1U;
    cfg.flush_interval_ms = 5U;
    CHECK_EQ(Recorder::OpenSink(gated_sink, cfg, rec, err), Verdict::kClean);

    gated_sink->ArmGate();
    std::mutex mu;
    std::condition_variable cv;
    bool stage1_done = false;
    bool do_stage2 = false;
    std::uint64_t ring_drops = 0U;
    RecordStatus oversize_status = RecordStatus::kOk;
    ActorId actor = 0U;

    std::thread worker([&]() {
      actor = rec->CurrentActorId();
      (void)rec->RecordOp("w");
      (void)gated_sink->WaitUntilInWrite();
      for (int i = 0; i < 8; ++i) {
        if (rec->RecordOp("f") == RecordStatus::kDroppedRingFull) {
          ++ring_drops;
        }
      }
      {
        std::lock_guard<std::mutex> lock(mu);
        stage1_done = true;
      }
      cv.notify_all();

      std::unique_lock<std::mutex> lock(mu);
      cv.wait_for(lock, kWaitTimeout, [&]() { return do_stage2; });
      const std::vector<std::uint8_t> big(512U, 0xABU);
      oversize_status = rec->RecordOp("big", big);
    });

    {
      std::unique_lock<std::mutex> lock(mu);
      CHECK_TRUE(cv.wait_for(lock, kWaitTimeout, [&]() { return stage1_done; }));
    }
    CHECK_TRUE(ring_drops >= 1U);
    gated_sink->OpenGate();
    CHECK_EQ(rec->Flush(false, err), Verdict::kClean);

    {
      std::lock_guard<std::mutex> lock(mu);
      do_stage2 = true;
    }
    cv.notify_all();
    worker.join();
    CHECK_REC_EQ(oversize_status, RecordStatus::kDroppedOversize);
    CHECK_EQ(rec->Stop(err), Verdict::kClean);

    const auto trace = ColdReadBytes(gated_sink->Snapshot());
    CHECK_EOF_EQ(trace.eof_status, CpgEofStatus::kEofComplete);
    CHECK_EQ(ValidateCpgDag(trace.events).verdict, Verdict::kClean);
    std::vector<DropReason> gap_reasons;
    for (const CpgEvent& ev : trace.events) {
      if (ev.actor_id == actor && ev.kind == CpgEventKind::kDiscontinuityGap && ev.gap) {
        gap_reasons.push_back(ev.gap->drop_reason);
      }
    }
    CHECK_EQ(gap_reasons.size(), 2U);
    if (gap_reasons.size() == 2U) {
      CHECK_EQ(static_cast<int>(gap_reasons[0]), static_cast<int>(DropReason::kRingFull));
      CHECK_EQ(static_cast<int>(gap_reasons[1]), static_cast<int>(DropReason::kPayloadOversize));
    }
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("to_string_and_invalid_config", TestToStringAndInvalidConfig);
  RunTest("reject_caller_discontinuity_gap_and_basic_record_op",
          TestRejectCallerDiscontinuityGapAndBasicRecordOp);
  RunTest("multi_threaded_drop_with_marker_conservation",
          TestMultiThreadedDropWithMarkerConservation);
  RunTest("final_drop_before_thread_exit", TestFinalDropBeforeThreadExit);
  RunTest("drop_then_idle_flush_no_double_emit", TestDropThenIdleFlushNoDoubleEmit);
  RunTest("flush_async_watermark_and_overflow_conservation",
          TestFlushAsyncWatermarkAndOverflowConservation);
  RunTest("block_zero_drops_stop_and_failing_sink_wakeup",
          TestBlockZeroDropsStopAndFailingSinkWakeup);
  RunTest("oversize_policies", TestOversizePolicies);
  RunTest("file_cold_read_and_no_clobber", TestFileColdReadAndNoClobber);
  RunTest("lifetime_safety_and_repeated_cycles_aba", TestLifetimeSafetyAndRepeatedCyclesAba);
  RunTest("sink_thread_affinity", TestSinkThreadAffinity);
  RunTest("audit_regressions", TestAuditRegressions);
  return replayfold::test::SummarizeAndExitCode("test_recorder");
}
