#include "pal.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/engine.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/recorder.hpp"
#include "replayfold/replayfold_c.h"
#include "test_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

class MemoryCpgSink final : public replayfold::CpgSink {
public:
  replayfold::Verdict Write(std::span<const std::uint8_t> bytes,
                            replayfold::Diagnostic& /*error*/) override {
    std::lock_guard<std::mutex> lock(mu_);
    data_.insert(data_.end(), bytes.begin(), bytes.end());
    return replayfold::Verdict::kClean;
  }

  replayfold::Verdict Flush(bool /*sync_storage*/, replayfold::Diagnostic& /*error*/) override {
    return replayfold::Verdict::kClean;
  }

  std::vector<std::uint8_t> CopyBytes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return data_;
  }

private:
  mutable std::mutex mu_;
  std::vector<std::uint8_t> data_;
};

void VerifyRftbStreamConservation(std::istream& is, std::uint64_t expected_produced,
                                  std::uint64_t expected_delivered,
                                  std::uint64_t expected_gap_events, std::uint64_t expected_dropped,
                                  bool expect_no_drops) {
  replayfold::CpgStreamReader reader;
  replayfold::Diagnostic err;
  CHECK(reader.OpenStream(is, replayfold::CpgLimits{}, true, &err) == replayfold::Verdict::kClean);

  std::uint64_t non_gap = 0ULL;
  std::uint64_t gap_events = 0ULL;
  std::uint64_t dropped_sum = 0ULL;
  replayfold::CpgEvent ev;
  for (;;) {
    replayfold::CpgReadStatus st = replayfold::CpgReadStatus::kEvent;
    CHECK(reader.NextEvent(ev, st, err) == replayfold::Verdict::kClean);
    if (st == replayfold::CpgReadStatus::kEndOfFile) {
      break;
    }
    if (ev.kind == replayfold::CpgEventKind::kDiscontinuityGap) {
      ++gap_events;
      CHECK(ev.gap.has_value());
      if (ev.gap.has_value()) {
        dropped_sum += ev.gap->dropped_count;
      }
    } else {
      ++non_gap;
    }
  }
  CHECK(reader.EofStatus() == replayfold::CpgEofStatus::kEofComplete);
  CHECK(non_gap + gap_events == expected_delivered);
  CHECK(gap_events == expected_gap_events);
  CHECK(non_gap + expected_dropped == expected_produced);
  CHECK(dropped_sum == expected_dropped);
  if (expect_no_drops) {
    CHECK(expected_dropped == 0ULL);
    CHECK(gap_events == 0ULL);
  } else if (expected_dropped > 0ULL) {
    // Discontinuity accounting invariant: never silently lose an event!
    CHECK(gap_events > 0ULL);
  }
}

void VerifyRftbConservation(const std::vector<std::uint8_t>& raw,
                            const replayfold::RecorderStats& stats, bool expect_no_drops) {
  std::istringstream is(std::string(reinterpret_cast<const char*>(raw.data()), raw.size()),
                        std::ios::binary);
  VerifyRftbStreamConservation(is, stats.produced, stats.delivered_events,
                               stats.delivered_gap_events, stats.dropped_events, expect_no_drops);
}

void TestThreadChurnAndSaturation() {
  for (int policy_idx = 0; policy_idx < 2; ++policy_idx) {
    auto sink = std::make_shared<MemoryCpgSink>();
    replayfold::RecorderConfig cfg;
    cfg.ring_capacity = 8U;  // Deliberately tiny to force saturation & markers
    cfg.high_watermark_percent = 50U;
    cfg.backpressure = (policy_idx == 0) ? replayfold::BackpressurePolicy::kDropWithMarker
                                         : replayfold::BackpressurePolicy::kFlushAsync;
    cfg.oversize = replayfold::OversizePolicy::kDropWithMarker;
    cfg.flush_interval_ms = 2U;
    cfg.max_chunk_events = 32U;
    cfg.drain_batch_size = 16U;

    std::unique_ptr<replayfold::Recorder> rec;
    replayfold::Diagnostic err;
    CHECK(replayfold::Recorder::OpenSink(sink, cfg, rec, err) == replayfold::Verdict::kClean);

    std::atomic<std::uint64_t> client_ok{0ULL};
    std::atomic<std::uint64_t> client_drop{0ULL};
    std::atomic<std::uint64_t> bad_status{0ULL};

    // 6 waves x 10 short-lived threads churning spawn/join against tiny rings.
    for (int wave = 0; wave < 6; ++wave) {
      std::vector<std::thread> threads;
      threads.reserve(10U);
      for (int t = 0; t < 10; ++t) {
        threads.emplace_back([&, wave, t] {
          const std::string payload =
              "{\"w\":" + std::to_string(wave) + ",\"t\":" + std::to_string(t) + "}";
          const std::span<const std::uint8_t> bytes(
              reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
          for (int i = 0; i < 120; ++i) {
            const auto st = rec->RecordOp("chaos", bytes, {});
            if (st == replayfold::RecordStatus::kOk) {
              client_ok.fetch_add(1ULL, std::memory_order_relaxed);
            } else if (st == replayfold::RecordStatus::kDroppedRingFull ||
                       st == replayfold::RecordStatus::kDroppedOversize) {
              client_drop.fetch_add(1ULL, std::memory_order_relaxed);
            } else {
              bad_status.fetch_add(1ULL, std::memory_order_relaxed);
            }
          }
        });
      }
      for (auto& th : threads) {
        th.join();
      }
      CHECK(rec->Flush(false, err) == replayfold::Verdict::kClean);
    }

    CHECK(rec->Stop(err) == replayfold::Verdict::kClean);
    CHECK(bad_status.load(std::memory_order_relaxed) == 0ULL);
    const auto stats = rec->Stats();
    CHECK(client_ok.load(std::memory_order_relaxed) + client_drop.load(std::memory_order_relaxed) ==
          6ULL * 10ULL * 120ULL);
    CHECK(stats.produced == 6ULL * 10ULL * 120ULL);
    CHECK(stats.dropped_events == client_drop.load(std::memory_order_relaxed));
    VerifyRftbConservation(sink->CopyBytes(), stats, false);
  }
}

void TestConcurrentHotToggleAndStopRace() {
  replayfold::test::ScopedTempDir tmp_dir("rf_m8_chaos");
  const auto trace_path = tmp_dir.path() / "hot_toggle.rftb";

  rf_context_options_t copts;
  RF_INIT_STRUCT(&copts, rf_context_options_t);
  copts.start_active = 0U;
  rf_context_t* ctx = nullptr;
  CHECK(rf_context_create(&copts, &ctx) == RF_OK);

  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.ring_capacity = 64U;
  rcfg.backpressure_policy = RF_BACKPRESSURE_DROP_WITH_MARKER;
  rcfg.force_overwrite = 1U;
  const std::string path_utf8 = replayfold::pal::PathToUtf8Safe(trace_path);
  rf_recorder_t* rec = nullptr;
  CHECK(rf_recorder_open_file(ctx, path_utf8.c_str(), &rcfg, &rec) == RF_OK);

  std::atomic<bool> stop_flip{false};
  std::atomic<std::uint64_t> bad_worker_status{0ULL};
  std::atomic<std::uint64_t> bad_worker_flush{0ULL};
  std::thread flipper([&] {
    int state = 0;
    while (!stop_flip.load(std::memory_order_relaxed)) {
      state ^= 1;
      (void)rf_context_set_active(ctx, state);
      rf_global_set_active(state);
    }
    (void)rf_context_set_active(ctx, 1);
    rf_global_set_active(1);
  });

  std::vector<std::thread> workers;
  for (int t = 0; t < 6; ++t) {
    workers.emplace_back([&] {
      for (int i = 0; i < 400; ++i) {
        if (rf_context_is_active(ctx)) {
          const rf_status_t st =
              rf_recorder_record_op(rec, "flip_op", nullptr, 0U, nullptr, 0U, nullptr);
          if (st != RF_OK && st != RF_ERR_DROPPED_RING_FULL && st != RF_ERR_STOPPED) {
            bad_worker_status.fetch_add(1ULL, std::memory_order_relaxed);
          }
        }
        if (i == 200) {
          if (rf_recorder_flush(rec, 0) != RF_OK) {
            bad_worker_flush.fetch_add(1ULL, std::memory_order_relaxed);
          }
        }
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  stop_flip.store(true, std::memory_order_relaxed);
  flipper.join();
  CHECK(bad_worker_status.load(std::memory_order_relaxed) == 0ULL);
  CHECK(bad_worker_flush.load(std::memory_order_relaxed) == 0ULL);

  // All producer threads have joined; flush synchronously before reading stats
  // so every final event and gap marker matches the closed RFTB trailer.
  CHECK(rf_recorder_flush(rec, 0) == RF_OK);
  rf_recorder_stats_t rstats;
  RF_INIT_STRUCT(&rstats, rf_recorder_stats_t);
  CHECK(rf_recorder_get_stats(rec, &rstats) == RF_OK);
  CHECK(rf_recorder_close(rec) == RF_OK);
  rf_context_destroy(ctx);

  // Reuse full RFTB conservation checks (gap count, dropped_count sum, EOF).
  std::ifstream in(trace_path, std::ios::binary);
  CHECK(static_cast<bool>(in));
  VerifyRftbStreamConservation(in, rstats.produced, rstats.delivered_events,
                               rstats.delivered_gap_events, rstats.dropped_events, false);
  in.close();

  // Abrupt kBlock + Stop() race must never deadlock.
  {
    auto sink = std::make_shared<MemoryCpgSink>();
    replayfold::RecorderConfig bcfg;
    bcfg.ring_capacity = 4U;
    bcfg.backpressure = replayfold::BackpressurePolicy::kBlock;
    bcfg.flush_interval_ms = 5U;
    std::unique_ptr<replayfold::Recorder> brec;
    replayfold::Diagnostic err;
    CHECK(replayfold::Recorder::OpenSink(sink, bcfg, brec, err) == replayfold::Verdict::kClean);
    std::atomic<std::uint64_t> bad_block_status{0ULL};
    std::vector<std::thread> blockers;
    for (int t = 0; t < 4; ++t) {
      blockers.emplace_back([&] {
        for (int i = 0; i < 200; ++i) {
          const auto st = brec->RecordOp("block_op", {}, {});
          if (st == replayfold::RecordStatus::kStopped) {
            break;
          }
          if (st != replayfold::RecordStatus::kOk) {
            bad_block_status.fetch_add(1ULL, std::memory_order_relaxed);
          }
        }
      });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(brec->Stop(err) == replayfold::Verdict::kClean);
    for (auto& b : blockers) {
      b.join();
    }
    CHECK(bad_block_status.load(std::memory_order_relaxed) == 0ULL);
    const auto bs = brec->Stats();
    VerifyRftbConservation(sink->CopyBytes(), bs, true);
  }
}

void TestThousandSeedDeterminismSweep() {
  // 1) 500 Case A + 500 Case B = 1,000 randomized concurrent schedule seeds:
  //    verify 0 replay flakes, valid non-internal verdicts, and exact divergence points.
  for (int m = 0; m < 2; ++m) {
    const auto model = (m == 0) ? replayfold::Model::kRetry : replayfold::Model::kDispatch;
    std::size_t reproduced_count = 0U;
    std::size_t divergence_count = 0U;
    for (std::uint64_t seed = 1ULL; seed <= 500ULL; ++seed) {
      const auto gen = replayfold::GenerateTrace(model, seed, 32U);
      CHECK(gen.verdict == replayfold::Verdict::kClean && gen.trace.has_value());
      const auto c1 = replayfold::CompareTrace(*gen.trace, true, false);
      const auto c2 = replayfold::CompareTrace(*gen.trace, true, false);
      CHECK(c1.fixed_verdict == replayfold::Verdict::kClean);
      CHECK(c1.faulty_verdict == replayfold::Verdict::kClean ||
            c1.faulty_verdict == replayfold::Verdict::kTargetReproduced);
      CHECK(c1.faulty_verdict == c2.faulty_verdict);
      CHECK(c1.fixed_verdict == c2.fixed_verdict);
      if (c1.faulty_verdict == replayfold::Verdict::kTargetReproduced) {
        ++reproduced_count;
      }
      CHECK(c1.first_divergence.has_value() == c2.first_divergence.has_value());
      if (c1.first_divergence.has_value()) {
        ++divergence_count;
        CHECK(c1.first_divergence->event_id == c2.first_divergence->event_id);
        CHECK(c1.first_divergence->tick == c2.first_divergence->tick);
      }
      CHECK(c1.first_violation.has_value() == c2.first_violation.has_value());
      if (c1.first_violation.has_value()) {
        CHECK(c1.first_violation->event_id == c2.first_violation->event_id);
        CHECK(c1.first_violation->tick == c2.first_violation->tick);
      }
    }
    CHECK(reproduced_count > 0U);
    CHECK(divergence_count > 0U);
  }

  // 2) 600 randomized bounded-queue monitor seeds (clean, bug, gap, bug+gap precedence)
  //    confirming 0 false verdicts, exact violating IDs, and 100% repeat parity.
  const std::string_view spec_json =
      R"({"spec_version":1,"spec_id":"chaos_q","rules":[{"id":"q_bounds","kind":"state_invariant","expr":{"op":"and","args":[{"op":"ge","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]},{"op":"le","args":[{"op":"field","scope":"state","key":"size"},{"op":"field","scope":"state","key":"cap"}]}]}},{"id":"q_cons","kind":"conservation","scope":"state","lhs_keys":["enqueued"],"rhs_keys":["dequeued","size"],"constant":0,"require_all_keys":true}]})";
  replayfold::MonitorSpec spec;
  replayfold::Diagnostic err;
  CHECK(replayfold::ParseMonitorSpecJson(spec_json, spec, err) == replayfold::Verdict::kClean);

  std::mt19937_64 rng(0xC4A05123ULL);
  for (std::uint64_t seed = 0ULL; seed < 600ULL; ++seed) {
    const std::uint64_t bucket = seed % 4ULL;
    const bool inject_bug = (bucket == 1ULL || bucket == 3ULL);
    const bool inject_gap = (bucket == 2ULL || bucket == 3ULL);
    std::vector<replayfold::CpgEvent> evs;
    std::int64_t size = 0;
    std::int64_t enq = 0;
    std::int64_t deq = 0;
    std::uint64_t id = 0ULL;
    std::uint64_t seq[2] = {0ULL, 0ULL};
    const int n = 12 + static_cast<int>(rng() % 12U);
    replayfold::EventId bug_event_id = 0ULL;
    bool gapped = false;

    for (int i = 0; i < n; ++i) {
      const std::size_t a = static_cast<std::size_t>(rng() % 2U);
      replayfold::CpgEvent ev;
      ev.event_id = ++id;
      ev.actor_id = static_cast<replayfold::ActorId>(a + 1U);
      ev.seq_in_actor = ++seq[a];
      if (inject_gap && i == n / 2 && !gapped) {
        ev.kind = replayfold::CpgEventKind::kDiscontinuityGap;
        ev.gap = replayfold::CpgGapMetadata{1ULL, ev.seq_in_actor, ev.seq_in_actor,
                                            replayfold::DropReason::kRingFull};
        gapped = true;
      } else {
        ev.kind = replayfold::CpgEventKind::kOp;
        if (i > 0) {
          ev.causal_deps.push_back(id - 1ULL);
        }
        if (size < 4 && (size == 0 || (rng() % 2U == 0U))) {
          ++enq;
          ++size;
          ev.op_descriptor = "enqueue";
        } else {
          ++deq;
          --size;
          ev.op_descriptor = "dequeue";
        }
        if (inject_bug && i == n - 2 && bug_event_id == 0ULL) {
          size = 5;  // Breaks both bounds and conservation
          bug_event_id = ev.event_id;
        }
        const std::string st = "{\"size\":" + std::to_string(size) +
                               ",\"cap\":4,\"enqueued\":" + std::to_string(enq) +
                               ",\"dequeued\":" + std::to_string(deq) + "}";
        ev.state_snapshot_bytes.assign(st.begin(), st.end());
        ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
      }
      evs.push_back(std::move(ev));
    }

    replayfold::MonitorOptions mopts;
    mopts.enforce_causal_order = true;
    replayfold::MonitorReport r1;
    replayfold::MonitorReport r2;
    CHECK(replayfold::CheckTraceWithMonitor(evs, spec, mopts, r1, err) ==
          replayfold::Verdict::kClean);
    CHECK(replayfold::CheckTraceWithMonitor(evs, spec, mopts, r2, err) ==
          replayfold::Verdict::kClean);
    CHECK(r1.status == r2.status);
    CHECK(r1.first_violating_event_id == r2.first_violating_event_id);
    CHECK(r1.saw_gap == inject_gap);
    CHECK(r1.causal_order_valid == true);
    if (inject_bug) {
      CHECK(r1.status == replayfold::MonitorStatus::kViolated);
      CHECK(r1.first_violating_event_id == bug_event_id);
    } else if (inject_gap) {
      CHECK(r1.status == replayfold::MonitorStatus::kInconclusiveDueToGap);
    } else {
      CHECK(r1.status == replayfold::MonitorStatus::kSatisfied);
    }
  }
}

}  // namespace

int main() {
  replayfold::test::RunTest("thread_churn_and_saturation", TestThreadChurnAndSaturation);
  replayfold::test::RunTest("concurrent_hot_toggle_and_stop_race",
                            TestConcurrentHotToggleAndStopRace);
  replayfold::test::RunTest("thousand_seed_determinism_sweep", TestThousandSeedDeterminismSweep);
  return replayfold::test::SummarizeAndExitCode("test_concurrency_chaos");
}
