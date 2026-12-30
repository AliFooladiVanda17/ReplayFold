#include "pal.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/flight_recorder.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/proof_bundle.hpp"
#include "replayfold/rfspec.hpp"
#include "replayfold/shm_ring.hpp"
#include "replayfold/types.hpp"
#include "safe_io.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

bool ParseStrictU64(std::string_view s, std::uint64_t& out) noexcept {
  if (s.empty()) {
    return false;
  }
  std::uint64_t v = 0ULL;
  for (const char ch : s) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    const std::uint64_t d = static_cast<std::uint64_t>(ch - '0');
    if (v > (std::numeric_limits<std::uint64_t>::max() - d) / 10ULL) {
      return false;
    }
    v = v * 10ULL + d;
  }
  out = v;
  return true;
}

volatile std::sig_atomic_t g_stop = 0;

void OnSignal(int /*sig*/) {
  g_stop = 1;
}

struct RingCollector {
  std::string ring_name;
  std::unique_ptr<replayfold::ShmRing> ring;
  replayfold::CpgStreamWriter writer;
  std::vector<replayfold::CpgTraceContextEntry> trace_contexts;
  std::map<replayfold::ActorId, std::uint64_t> last_actor_seq;
  replayfold::EventId next_synthetic_id = 0x8000000000000000ULL;
  std::uint64_t last_seen_dropped_full = 0ULL;
  std::uint64_t last_seen_dropped_oversize = 0ULL;
  std::uint64_t emitted_events = 0ULL;
  std::uint64_t gap_events = 0ULL;
  std::uint64_t crashed_lost_slots = 0ULL;
  std::uint64_t corrupt_slots = 0ULL;
  bool crashed = false;
  bool finished = false;
  bool had_io_error = false;
  std::filesystem::path rftb_path;
  std::filesystem::path rftf_path;
  std::filesystem::path bundle_path;
  replayfold::MonitorStatus monitor_status = replayfold::MonitorStatus::kSatisfied;
  // 24/7 Flight-Recorder state (used only when --flight-recorder is active).
  std::unique_ptr<replayfold::FlightRecorderWindow> fr_window;
  std::unique_ptr<replayfold::HopLatencyTracker> fr_latency;
  std::deque<replayfold::CpgEvent> fr_mon_events;
  std::deque<std::uint64_t> fr_mon_sizes;
  std::uint64_t fr_mon_bytes = 0ULL;
  std::uint64_t fr_last_trigger_epoch = 0ULL;
  bool fr_triggered = false;
  std::size_t fr_tail_remaining = 0U;
  bool fr_dumped = false;
  replayfold::FlightTriggerInfo fr_trigger_info;
  replayfold::FlightDumpSummary fr_dump_summary;
  std::uint64_t fr_actor_seq_overflow = 0ULL;
};

constexpr std::size_t kMaxTraceCtxChunkEntries = 200000U;

struct PosixRingUnlinker {
  std::vector<std::string> names;
  ~PosixRingUnlinker() {
    for (const auto& n : names) {
      replayfold::ShmRing::UnlinkIfPosix(n);
    }
  }
};

void EmitGap(RingCollector& rc, std::uint64_t dropped_count, replayfold::DropReason reason,
             replayfold::Diagnostic& err) {
  if (dropped_count == 0ULL) {
    return;
  }
  // Dedicated synthetic actor keeps ring/crash gaps contiguous without colliding
  // with producer-assigned seq_in_actor streams (which do not advance on drops).
  constexpr replayfold::ActorId kGapActorId = 0xFFFFFF0000000001ULL;
  const replayfold::ActorId actor = kGapActorId;
  const std::uint64_t prev_seq = rc.last_actor_seq[actor];
  const std::uint64_t first_drop = prev_seq + 1ULL;
  const std::uint64_t last_drop = first_drop + dropped_count - 1ULL;
  replayfold::CpgEvent gap;
  gap.event_id = rc.next_synthetic_id++;
  gap.actor_id = actor;
  gap.seq_in_actor = last_drop;
  gap.kind = replayfold::CpgEventKind::kDiscontinuityGap;
  gap.op_descriptor = "shm_gap";
  gap.gap = replayfold::CpgGapMetadata{dropped_count, first_drop, last_drop, reason};
  if (rc.writer.WriteEvent(gap, err) == replayfold::Verdict::kClean) {
    rc.last_actor_seq[actor] = last_drop;
    ++rc.emitted_events;
    ++rc.gap_events;
  } else {
    rc.had_io_error = true;
    std::cerr << "error: failed to write gap event for ring " << rc.ring_name << ": " << err.message
              << "\n";
  }
}

void EmitConsumed(RingCollector& rc, const replayfold::ShmConsumedEvent& ce,
                  replayfold::Diagnostic& err) {
  // Handle actor sequence regressions or jumps honestly instead of silently emitting invalid order.
  const std::uint64_t prev_seq = rc.last_actor_seq[ce.event.actor_id];
  if (ce.event.seq_in_actor == 0ULL || ce.event.seq_in_actor <= prev_seq) {
    rc.had_io_error = true;
    std::cerr << "error: non-monotonic seq_in_actor (" << ce.event.seq_in_actor
              << " <= " << prev_seq << ") on ring " << rc.ring_name << " actor "
              << ce.event.actor_id << "\n";
    EmitGap(rc, 1ULL, replayfold::DropReason::kConsumerError, err);
    return;
  }
  const std::uint64_t expected_seq = prev_seq + 1ULL;
  if (ce.event.seq_in_actor > expected_seq) {
    const std::uint64_t gap_n = ce.event.seq_in_actor - expected_seq;
    replayfold::CpgEvent gap;
    gap.event_id = rc.next_synthetic_id++;
    gap.actor_id = ce.event.actor_id;
    gap.seq_in_actor = ce.event.seq_in_actor - 1ULL;
    gap.kind = replayfold::CpgEventKind::kDiscontinuityGap;
    gap.op_descriptor = "shm_seq_gap";
    gap.gap = replayfold::CpgGapMetadata{gap_n, expected_seq, ce.event.seq_in_actor - 1ULL,
                                         replayfold::DropReason::kRingFull};
    if (rc.writer.WriteEvent(gap, err) == replayfold::Verdict::kClean) {
      ++rc.emitted_events;
      ++rc.gap_events;
    } else {
      rc.had_io_error = true;
      std::cerr << "error: failed to write seq gap event for ring " << rc.ring_name << ": "
                << err.message << "\n";
    }
  }
  if (rc.writer.WriteEvent(ce.event, err) == replayfold::Verdict::kClean) {
    rc.last_actor_seq[ce.event.actor_id] = ce.event.seq_in_actor;
    ++rc.emitted_events;
    if (ce.trace_ctx.has_value()) {
      rc.trace_contexts.push_back(
          replayfold::CpgTraceContextEntry{ce.event.event_id, *ce.trace_ctx});
    }
  } else {
    rc.had_io_error = true;
    std::cerr << "error: failed to write event for ring " << rc.ring_name << ": " << err.message
              << "\n";
  }
}

void FlushDropDeltas(RingCollector& rc, replayfold::Diagnostic& err) {
  const replayfold::ShmRingStats st = rc.ring->Stats();
  if (st.dropped_full > rc.last_seen_dropped_full) {
    EmitGap(rc, st.dropped_full - rc.last_seen_dropped_full, replayfold::DropReason::kRingFull,
            err);
    rc.last_seen_dropped_full = st.dropped_full;
  }
  if (st.dropped_oversize > rc.last_seen_dropped_oversize) {
    EmitGap(rc, st.dropped_oversize - rc.last_seen_dropped_oversize,
            replayfold::DropReason::kPayloadOversize, err);
    rc.last_seen_dropped_oversize = st.dropped_oversize;
  }
}

void PrintUsage() {
  std::cout << "Usage: replayfold-agent --ring <name> [--ring <name2> ...] --out-dir <dir>\n"
               "                        [--wait-for-rings-ms N] [--duration-ms N]\n"
               "                        [--max-events N] [--idle-exit-ms N]\n"
               "                        [--create-rings] [--fold] [--spec <monitor.json>] "
               "[--bundle] [--force]\n"
               "                        [--flight-recorder [--window-events N] [--window-bytes M]\n"
               "                         [--post-trigger-events K] [--trigger-latency-us U]]\n"
               "Note: --ring accepts <name> or <name>:<node_id>:<service>.\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGINT, OnSignal);
  std::vector<std::string> ring_names;
  std::string out_dir_str;
  std::uint64_t wait_for_rings_ms = 5000ULL;
  std::uint64_t duration_ms = 0ULL;
  std::uint64_t max_events = 0ULL;
  std::uint64_t idle_exit_ms = 10000ULL;
  bool do_fold = false;
  bool do_bundle = false;
  bool force = false;
  bool create_rings = false;
  bool flight_recorder = false;
  replayfold::FlightRecorderConfig fr_cfg;
  std::string spec_path_str;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      PrintUsage();
      return 0;
    } else if (arg == "--ring" && i + 1 < argc) {
      ring_names.emplace_back(argv[++i]);
    } else if (arg == "--out-dir" && i + 1 < argc) {
      out_dir_str = argv[++i];
    } else if (arg == "--wait-for-rings-ms" && i + 1 < argc) {
      wait_for_rings_ms = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--duration-ms" && i + 1 < argc) {
      duration_ms = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--max-events" && i + 1 < argc) {
      max_events = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--idle-exit-ms" && i + 1 < argc) {
      idle_exit_ms = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--spec" && i + 1 < argc) {
      spec_path_str = argv[++i];
    } else if (arg == "--window-events" && i + 1 < argc) {
      std::uint64_t val = 0ULL;
      if (!ParseStrictU64(argv[++i], val) || val == 0ULL) {
        std::cerr << "error: invalid --window-events (must be positive integer)\n";
        return 2;
      }
      fr_cfg.window_events = static_cast<std::size_t>(val);
    } else if (arg == "--window-bytes" && i + 1 < argc) {
      if (!ParseStrictU64(argv[++i], fr_cfg.window_bytes) || fr_cfg.window_bytes < 64ULL) {
        std::cerr << "error: invalid --window-bytes (must be integer >= 64)\n";
        return 2;
      }
    } else if (arg == "--post-trigger-events" && i + 1 < argc) {
      std::uint64_t val = 0ULL;
      if (!ParseStrictU64(argv[++i], val)) {
        std::cerr << "error: invalid --post-trigger-events (must be non-negative integer)\n";
        return 2;
      }
      fr_cfg.post_trigger_events = static_cast<std::size_t>(val);
    } else if (arg == "--trigger-latency-us" && i + 1 < argc) {
      if (!ParseStrictU64(argv[++i], fr_cfg.trigger_latency_us)) {
        std::cerr << "error: invalid --trigger-latency-us (must be non-negative integer)\n";
        return 2;
      }
    } else if (arg == "--flight-recorder") {
      flight_recorder = true;
    } else if (arg == "--fold") {
      do_fold = true;
    } else if (arg == "--bundle") {
      do_bundle = true;
    } else if (arg == "--create-rings") {
      create_rings = true;
    } else if (arg == "--force") {
      force = true;
    } else {
      std::cerr << "error: unknown or incomplete argument: " << arg << "\n";
      PrintUsage();
      return 2;
    }
  }

  if (ring_names.empty() || out_dir_str.empty()) {
    PrintUsage();
    return 2;
  }

  const std::filesystem::path out_dir = replayfold::pal::Utf8ToPath(out_dir_str);
  std::error_code ec;
  std::filesystem::create_directories(out_dir, ec);
  if (ec) {
    std::cerr << "error: cannot create out-dir: " << out_dir_str << "\n";
    return 2;
  }

  replayfold::MonitorSpec monitor_spec;
  bool has_spec = false;
  if (!spec_path_str.empty()) {
    std::vector<std::uint8_t> spec_bytes;
    replayfold::Diagnostic diag;
    if (replayfold::ReadRegularFileSafe(replayfold::pal::Utf8ToPath(spec_path_str), 1024U * 1024U,
                                        spec_bytes, diag) != replayfold::Verdict::kClean) {
      std::cerr << "error: failed to read spec: " << diag.message << "\n";
      return 2;
    }
    if (replayfold::ParseMonitorSpecAuto(
            std::string_view(reinterpret_cast<const char*>(spec_bytes.data()), spec_bytes.size()),
            spec_path_str, monitor_spec, diag) != replayfold::Verdict::kClean) {
      std::cerr << "error: invalid monitor spec: " << diag.message << "\n";
      return 2;
    }
    has_spec = true;
  }

  PosixRingUnlinker posix_unlinker;
  std::vector<std::unique_ptr<RingCollector>> collectors;
  collectors.reserve(ring_names.size());
  for (std::size_t idx = 0U; idx < ring_names.size(); ++idx) {
    std::string spec_item = ring_names[idx];
    std::string name = spec_item;
    std::uint64_t node_id = static_cast<std::uint64_t>(idx + 1U);
    std::string service;
    const std::size_t c1 = spec_item.find(':');
    if (c1 != std::string::npos) {
      name = spec_item.substr(0U, c1);
      const std::size_t c2 = spec_item.find(':', c1 + 1U);
      if (c2 != std::string::npos) {
        const std::string nid_str = spec_item.substr(c1 + 1U, c2 - c1 - 1U);
        const std::uint64_t parsed = std::strtoull(nid_str.c_str(), nullptr, 10);
        if (parsed > 0ULL) {
          node_id = parsed;
        }
        service = spec_item.substr(c2 + 1U);
      } else {
        service = spec_item.substr(c1 + 1U);
      }
    }
    if (!replayfold::ShmRing::IsValidName(name)) {
      std::cerr << "error: invalid ring name: " << name << "\n";
      return 2;
    }
    auto rc = std::make_unique<RingCollector>();
    rc->ring_name = name;
    rc->rftb_path = out_dir / (name + ".rftb");
    rc->rftf_path = out_dir / (name + ".rftf");
    rc->bundle_path = out_dir / (name + ".rfbundle");
    if (flight_recorder) {
      rc->fr_window = std::make_unique<replayfold::FlightRecorderWindow>(fr_cfg);
      rc->fr_latency = std::make_unique<replayfold::HopLatencyTracker>();
    }
    if (create_rings) {
      replayfold::ShmRingConfig cfg;
      cfg.slot_count = 4096U;
      cfg.slot_payload_bytes = 512U;
      cfg.node_id = node_id;
      cfg.service_name = service.empty() ? name : service;
      replayfold::Diagnostic diag;
      if (replayfold::ShmRing::Create(name, cfg, rc->ring, diag) != replayfold::Verdict::kClean) {
        std::cerr << "error: cannot create SHM ring " << name << ": " << diag.message << "\n";
        return 2;
      }
      posix_unlinker.names.push_back(name);
    }
    collectors.push_back(std::move(rc));
  }

  auto OpenWriterForCollector = [&](RingCollector& rc) -> bool {
    if (flight_recorder) {
      // Zero steady-state disk writes: open RFTB file only upon freeze-and-dump trigger.
      rc.fr_last_trigger_epoch = rc.ring->PollDumpTrigger().epoch;
      return true;
    }
    replayfold::Diagnostic diag;
    replayfold::CpgWriterOptions wopts;
    wopts.header.trace_id = rc.ring->NodeId();
    wopts.header.created_unix_ns = 0ULL;
    wopts.force_overwrite = force;
    wopts.write_index = true;
    if (rc.writer.OpenFile(rc.rftb_path, wopts, diag) != replayfold::Verdict::kClean) {
      std::cerr << "error: cannot open output " << rc.rftb_path << ": " << diag.message << "\n";
      return false;
    }
    const std::string node_str = std::to_string(rc.ring->NodeId());
    if (rc.writer.WriteMetadataEntry(
            replayfold::CpgMetadataEntry{
                "node_id", std::vector<std::uint8_t>(node_str.begin(), node_str.end())},
            diag) != replayfold::Verdict::kClean) {
      std::cerr << "error: cannot write node_id metadata for " << rc.ring_name << ": "
                << diag.message << "\n";
      return false;
    }
    const std::string_view svc = rc.ring->ServiceName();
    if (!svc.empty()) {
      if (rc.writer.WriteMetadataEntry(
              replayfold::CpgMetadataEntry{"service",
                                           std::vector<std::uint8_t>(svc.begin(), svc.end())},
              diag) != replayfold::Verdict::kClean) {
        std::cerr << "error: cannot write service metadata for " << rc.ring_name << ": "
                  << diag.message << "\n";
        return false;
      }
    }
    return true;
  };

  if (create_rings) {
    for (auto& rc : collectors) {
      if (!OpenWriterForCollector(*rc)) {
        return 2;
      }
    }
    std::cerr << "READY\n" << std::flush;
  }

  // Wait for any rings not created upfront.
  const auto start_tp = std::chrono::steady_clock::now();
  const auto wait_deadline = start_tp + std::chrono::milliseconds(wait_for_rings_ms);
  while (g_stop == 0 && !create_rings) {
    bool all_open = true;
    for (auto& rc : collectors) {
      if (rc->ring) {
        continue;
      }
      replayfold::Diagnostic diag;
      if (replayfold::ShmRing::Open(rc->ring_name, rc->ring, diag) == replayfold::Verdict::kClean) {
        if (!OpenWriterForCollector(*rc)) {
          return 2;
        }
      } else {
        all_open = false;
      }
    }
    if (all_open) {
      break;
    }
    if (std::chrono::steady_clock::now() >= wait_deadline) {
      std::cerr << "error: timed out waiting for SHM rings\n";
      return 3;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  auto FireTrigger = [&](RingCollector& rc, replayfold::ShmTriggerReason reason,
                         replayfold::EventId eid, std::uint64_t lat_us) {
    if (rc.fr_triggered) {
      return;
    }
    rc.fr_triggered = true;
    rc.fr_tail_remaining = fr_cfg.post_trigger_events;
    rc.fr_trigger_info =
        replayfold::FlightTriggerInfo{reason, eid, lat_us, fr_cfg.trigger_latency_us,
                                      std::string(replayfold::TriggerReasonToString(reason))};
  };

  auto ProcessFrEvent = [&](RingCollector& rc, const replayfold::ShmConsumedEvent& ce) {
    const std::uint64_t prev_seq = rc.last_actor_seq[ce.event.actor_id];
    if (ce.event.seq_in_actor > prev_seq) {
      rc.last_actor_seq[ce.event.actor_id] = ce.event.seq_in_actor;
    }
    rc.fr_window->Push(ce.event, ce.trace_ctx);
    ++rc.emitted_events;
    if (ce.event.kind == replayfold::CpgEventKind::kTrigger) {
      FireTrigger(rc, replayfold::ShmTriggerReason::kHostApi, ce.event.event_id, 0ULL);
    }
    if (fr_cfg.trigger_latency_us > 0ULL && !rc.fr_triggered) {
      const auto lat = rc.fr_latency->Observe(ce.event, ce.trace_ctx);
      if (lat.has_value() && *lat > fr_cfg.trigger_latency_us) {
        FireTrigger(rc, replayfold::ShmTriggerReason::kLatencySpike, ce.event.event_id, *lat);
      }
    }
    if (has_spec && !rc.fr_triggered) {
      // Mirror fr_window's event and byte budgets (capped at 512 events to bound per-event
      // drain CPU and prevent ring backpressure) while catching both snapshot and action rules.
      constexpr std::size_t kMaxOnlineTriggerEvents = 512U;
      const std::size_t max_mon_ev = std::min<std::size_t>(
          std::max<std::size_t>(1U, fr_cfg.window_events), kMaxOnlineTriggerEvents);
      const std::uint64_t ev_bytes =
          replayfold::FlightRecorderWindow::EstimateEventBytes(ce.event, ce.trace_ctx);
      rc.fr_mon_events.push_back(ce.event);
      rc.fr_mon_sizes.push_back(ev_bytes);
      const std::uint64_t avail = std::numeric_limits<std::uint64_t>::max() - rc.fr_mon_bytes;
      rc.fr_mon_bytes += std::min(ev_bytes, avail);
      while (rc.fr_mon_events.size() > max_mon_ev ||
             (rc.fr_mon_events.size() > 1U && rc.fr_mon_bytes > fr_cfg.window_bytes)) {
        const std::uint64_t old_b = rc.fr_mon_sizes.front();
        rc.fr_mon_bytes = (rc.fr_mon_bytes >= old_b) ? (rc.fr_mon_bytes - old_b) : 0ULL;
        rc.fr_mon_sizes.pop_front();
        rc.fr_mon_events.pop_front();
      }
      const bool should_check =
          (ce.event.kind == replayfold::CpgEventKind::kCheckpoint ||
           !ce.event.state_snapshot_bytes.empty() || rc.fr_mon_events.size() <= 64U ||
           (rc.emitted_events & 15ULL) == 0ULL);
      if (should_check) {
        std::vector<replayfold::CpgEvent> mon_slice(rc.fr_mon_events.begin(),
                                                    rc.fr_mon_events.end());
        replayfold::MonitorReport mrep;
        replayfold::Diagnostic mdiag;
        if (replayfold::CheckTraceWithMonitor(mon_slice, monitor_spec, {}, mrep, mdiag) ==
                replayfold::Verdict::kClean &&
            mrep.status == replayfold::MonitorStatus::kViolated) {
          FireTrigger(rc, replayfold::ShmTriggerReason::kMonitorViolated,
                      mrep.first_violating_event_id != 0ULL ? mrep.first_violating_event_id
                                                            : ce.event.event_id,
                      0ULL);
        }
      }
    }
    if (rc.fr_triggered) {
      if (rc.fr_tail_remaining == 0U) {
        rc.finished = true;
      } else {
        --rc.fr_tail_remaining;
      }
    }
  };

  auto HandleConsumed = [&](RingCollector& rc, const replayfold::ShmConsumedEvent& ce,
                            replayfold::Diagnostic& err) {
    if (flight_recorder) {
      ProcessFrEvent(rc, ce);
    } else {
      EmitConsumed(rc, ce, err);
    }
  };

  auto HandleGap = [&](RingCollector& rc, std::uint64_t count, replayfold::DropReason reason,
                       replayfold::Diagnostic& err) {
    if (count == 0ULL) {
      return;
    }
    if (flight_recorder) {
      // Dedicated synthetic actor distinct from FreezeToRftb's kWindowWrapGapActorId
      // (0xFFFFFF0000000001ULL) so wrap_gap and shm_gap streams never collide or reorder.
      constexpr replayfold::ActorId kShmGapActorId = 0xFFFFFF0000000002ULL;
      const std::uint64_t prev_seq = rc.fr_actor_seq_overflow;
      if (prev_seq == std::numeric_limits<std::uint64_t>::max()) {
        return;
      }
      const std::uint64_t first_drop = prev_seq + 1ULL;
      const std::uint64_t max_span = std::numeric_limits<std::uint64_t>::max() - first_drop;
      const std::uint64_t clamped = std::min<std::uint64_t>(count - std::uint64_t{1}, max_span);
      const std::uint64_t last_drop = first_drop + clamped;
      replayfold::CpgEvent gap;
      gap.event_id = rc.next_synthetic_id++;
      gap.actor_id = kShmGapActorId;
      gap.seq_in_actor = last_drop;
      gap.kind = replayfold::CpgEventKind::kDiscontinuityGap;
      gap.op_descriptor = "shm_gap";
      gap.gap = replayfold::CpgGapMetadata{clamped + 1ULL, first_drop, last_drop, reason};
      rc.fr_actor_seq_overflow = last_drop;
      rc.fr_window->Push(gap, std::nullopt);
      ++rc.gap_events;
    } else {
      EmitGap(rc, count, reason, err);
    }
  };

  auto HandleDropDeltas = [&](RingCollector& rc, replayfold::Diagnostic& err) {
    if (flight_recorder) {
      const replayfold::ShmRingStats st = rc.ring->Stats();
      if (st.dropped_full > rc.last_seen_dropped_full) {
        HandleGap(rc, st.dropped_full - rc.last_seen_dropped_full,
                  replayfold::DropReason::kRingFull, err);
        rc.last_seen_dropped_full = st.dropped_full;
      }
      if (st.dropped_oversize > rc.last_seen_dropped_oversize) {
        HandleGap(rc, st.dropped_oversize - rc.last_seen_dropped_oversize,
                  replayfold::DropReason::kPayloadOversize, err);
        rc.last_seen_dropped_oversize = st.dropped_oversize;
      }
    } else {
      FlushDropDeltas(rc, err);
    }
  };

  // Drain loop.
  auto last_progress = std::chrono::steady_clock::now();
  std::uint64_t total_consumed = 0ULL;
  while (g_stop == 0) {
    bool did_work = false;
    bool any_active = false;
    for (auto& rc : collectors) {
      if (rc->finished) {
        continue;
      }
      replayfold::Diagnostic err;
      replayfold::ShmConsumedEvent ce;
      for (int batch = 0; batch < 1024; ++batch) {
        const replayfold::ShmPollStatus ps = rc->ring->TryConsume(ce);
        if (ps == replayfold::ShmPollStatus::kEmpty) {
          break;
        }
        did_work = true;
        if (ps == replayfold::ShmPollStatus::kCorruptSlot) {
          ++rc->corrupt_slots;
          HandleGap(*rc, 1ULL, replayfold::DropReason::kConsumerError, err);
        } else {
          HandleConsumed(*rc, ce, err);
          ++total_consumed;
        }
        if (rc->finished) {
          break;
        }
      }
      HandleDropDeltas(*rc, err);
      if (flight_recorder && !rc->fr_triggered) {
        const replayfold::ShmTriggerSignal sig = rc->ring->PollDumpTrigger();
        if (sig.epoch > rc->fr_last_trigger_epoch) {
          rc->fr_last_trigger_epoch = sig.epoch;
          const auto reason = (sig.reason >= 1U && sig.reason <= 4U)
                                  ? static_cast<replayfold::ShmTriggerReason>(sig.reason)
                                  : replayfold::ShmTriggerReason::kOperator;
          FireTrigger(*rc, reason, 0ULL, 0ULL);
          if (fr_cfg.post_trigger_events == 0U) {
            rc->finished = true;
          }
        }
      }

      if (rc->finished) {
        continue;
      }
      const replayfold::ShmRingStats st = rc->ring->Stats();
      if (st.producer_state == replayfold::ShmProducerState::kCleanExit) {
        // Drain all remaining slots before clean exit, handling corrupt slots without stopping.
        while (!rc->finished) {
          const replayfold::ShmPollStatus ps = rc->ring->TryConsume(ce);
          if (ps == replayfold::ShmPollStatus::kEmpty) {
            break;
          }
          did_work = true;
          if (ps == replayfold::ShmPollStatus::kCorruptSlot) {
            ++rc->corrupt_slots;
            HandleGap(*rc, 1ULL, replayfold::DropReason::kConsumerError, err);
          } else {
            HandleConsumed(*rc, ce, err);
            ++total_consumed;
          }
        }
        HandleDropDeltas(*rc, err);
        rc->finished = true;
      } else if (st.producer_state == replayfold::ShmProducerState::kActive && !st.producer_alive) {
        std::vector<replayfold::ShmConsumedEvent> recovered;
        const std::uint64_t lost = rc->ring->RecoverAfterCrash(recovered);
        for (const auto& rce : recovered) {
          HandleConsumed(*rc, rce, err);
          ++total_consumed;
          if (rc->finished) {
            break;
          }
        }
        HandleDropDeltas(*rc, err);
        if (lost > 0ULL) {
          rc->crashed_lost_slots += lost;
          HandleGap(*rc, lost, replayfold::DropReason::kConsumerError, err);
        } else {
          HandleGap(*rc, 1ULL, replayfold::DropReason::kShutdownFlush, err);
        }
        rc->crashed = true;
        rc->finished = true;
      } else {
        any_active = true;
      }
    }

    if (did_work) {
      last_progress = std::chrono::steady_clock::now();
    }
    if (!any_active) {
      break;
    }
    if (max_events > 0ULL && total_consumed >= max_events) {
      break;
    }
    const auto now = std::chrono::steady_clock::now();
    if (duration_ms > 0ULL &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - start_tp).count() >=
            static_cast<std::int64_t>(duration_ms)) {
      break;
    }
    if (!did_work) {
      if (idle_exit_ms > 0ULL &&
          std::chrono::duration_cast<std::chrono::milliseconds>(now - last_progress).count() >=
              static_cast<std::int64_t>(idle_exit_ms)) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
  }

  // Finalize all RFTB files (writing optional kTraceContextTable chunk 0x0005 before EOF).
  std::cout << "{\"rings\":[";
  bool first_out = true;
  std::uint64_t sum_events = 0ULL;
  std::uint64_t sum_gaps = 0ULL;
  std::uint64_t sum_dropped_full = 0ULL;
  std::uint64_t sum_dropped_oversize = 0ULL;
  std::uint64_t crashed_rings = 0ULL;

  bool any_error = false;
  for (auto& rc : collectors) {
    replayfold::Diagnostic diag;
    bool should_process_file = true;
    if (flight_recorder) {
      if (rc->crashed) {
        ++crashed_rings;
      }
      if (!rc->fr_triggered) {
        should_process_file = false;
      } else {
        if (rc->fr_window->FreezeToRftb(rc->rftb_path, rc->ring->NodeId(), rc->ring->ServiceName(),
                                        rc->fr_trigger_info, force, rc->fr_dump_summary,
                                        diag) != replayfold::Verdict::kClean) {
          rc->had_io_error = true;
          should_process_file = false;
          std::cerr << "error: failed to freeze flight-recorder window for " << rc->ring_name
                    << ": " << diag.message << "\n";
        } else {
          rc->fr_dumped = true;
        }
      }
    } else {
      if (!rc->trace_contexts.empty()) {
        for (std::size_t off = 0U; off < rc->trace_contexts.size();
             off += kMaxTraceCtxChunkEntries) {
          const std::size_t cnt =
              std::min<std::size_t>(kMaxTraceCtxChunkEntries, rc->trace_contexts.size() - off);
          std::vector<std::uint8_t> tc_payload;
          if (replayfold::EncodeTraceContextTable(std::span<const replayfold::CpgTraceContextEntry>(
                                                      rc->trace_contexts.data() + off, cnt),
                                                  tc_payload,
                                                  diag) != replayfold::Verdict::kClean) {
            rc->had_io_error = true;
            std::cerr << "error: failed to encode trace contexts for " << rc->ring_name << ": "
                      << diag.message << "\n";
            break;
          }
          if (rc->writer.WriteRawChunk(
                  static_cast<std::uint16_t>(replayfold::CpgChunkType::kTraceContextTable),
                  replayfold::kRftbChunkFlagOptional, static_cast<std::uint32_t>(cnt), tc_payload,
                  diag) != replayfold::Verdict::kClean) {
            rc->had_io_error = true;
            std::cerr << "error: failed to write trace context chunk for " << rc->ring_name << ": "
                      << diag.message << "\n";
            break;
          }
        }
      }
      if (rc->crashed) {
        if (rc->writer.WriteMetadataEntry(replayfold::CpgMetadataEntry{"producer_crashed", {'1'}},
                                          diag) != replayfold::Verdict::kClean) {
          rc->had_io_error = true;
          std::cerr << "error: failed to write crash metadata for " << rc->ring_name << ": "
                    << diag.message << "\n";
        }
        ++crashed_rings;
      }
      if (rc->writer.Finalize(true, diag) != replayfold::Verdict::kClean) {
        rc->had_io_error = true;
        std::cerr << "error: failed to finalize " << rc->ring_name << ": " << diag.message << "\n";
      }
    }

    bool folded_ok = false;
    bool bundle_ok = false;
    if (should_process_file && (do_fold || do_bundle)) {
      replayfold::CpgStreamReader reader;
      if (reader.OpenFile(rc->rftb_path, {}, false, &diag) == replayfold::Verdict::kClean) {
        replayfold::FoldedTrace folded;
        replayfold::FoldOptions fopts;
        fopts.trace_id = rc->ring->NodeId();
        fopts.force_overwrite = force;
        if (replayfold::FoldedTrace::FoldFromReader(reader, fopts, folded, diag) ==
            replayfold::Verdict::kClean) {
          folded_ok = (folded.WriteFile(rc->rftf_path, force, diag) == replayfold::Verdict::kClean);
        }
      }
      if (!folded_ok) {
        rc->had_io_error = true;
        std::cerr << "error: failed to fold " << rc->ring_name << ": " << diag.message << "\n";
      }
    }
    if (should_process_file && has_spec) {
      replayfold::CpgStreamReader reader;
      if (reader.OpenFile(rc->rftb_path, {}, false, &diag) == replayfold::Verdict::kClean) {
        replayfold::MonitorReport rep;
        if (replayfold::CheckCpgReaderWithMonitor(reader, monitor_spec, {}, rep, diag) ==
            replayfold::Verdict::kClean) {
          rc->monitor_status = rep.status;
        } else {
          rc->had_io_error = true;
          std::cerr << "error: monitor check failed for " << rc->ring_name << ": " << diag.message
                    << "\n";
        }
      } else {
        rc->had_io_error = true;
        std::cerr << "error: failed to re-open trace for monitor check on " << rc->ring_name << ": "
                  << diag.message << "\n";
      }
    }
    if (should_process_file && do_bundle && has_spec) {
      std::vector<std::uint8_t> raw;
      if (replayfold::ReadRegularFileSafe(rc->rftb_path, 512ULL * 1024ULL * 1024ULL, raw, diag) ==
          replayfold::Verdict::kClean) {
        replayfold::ProofBundleCreateOptions bopts;
        bopts.trace_format = replayfold::RfbdTraceFormat::kRftb;
        bopts.trace_bytes = raw;
        bopts.spec = monitor_spec;
        bopts.trace_id = rc->ring->NodeId();
        bopts.monitor_options.enforce_causal_order = false;
        std::vector<std::uint8_t> bbytes;
        replayfold::ProofBundleSummary bsum;
        if (replayfold::CreateProofBundleBytes(bopts, bbytes, bsum, diag) ==
            replayfold::Verdict::kClean) {
          bundle_ok = (replayfold::WriteProofBundleFile(rc->bundle_path, bbytes, force, diag) ==
                       replayfold::Verdict::kClean);
        }
      }
      if (!bundle_ok) {
        rc->had_io_error = true;
        std::cerr << "error: failed to create bundle for " << rc->ring_name << ": " << diag.message
                  << "\n";
      }
    }
    if (rc->had_io_error) {
      any_error = true;
    }

    const replayfold::ShmRingStats st = rc->ring->Stats();
    sum_events += rc->emitted_events;
    sum_gaps += rc->gap_events;
    sum_dropped_full += st.dropped_full;
    sum_dropped_oversize += st.dropped_oversize;

    if (!first_out) {
      std::cout << ",";
    }
    first_out = false;
    std::cout << "{\"ring\":\"" << replayfold::JsonEscapeString(rc->ring_name)
              << "\",\"node_id\":\"" << st.node_id << "\",\"service\":\""
              << replayfold::JsonEscapeString(st.service_name)
              << "\",\"events\":" << rc->emitted_events << ",\"gap_events\":" << rc->gap_events
              << ",\"dropped_full\":" << st.dropped_full
              << ",\"dropped_oversize\":" << st.dropped_oversize
              << ",\"corrupt_slots\":" << rc->corrupt_slots
              << ",\"crashed_lost_slots\":" << rc->crashed_lost_slots
              << ",\"crashed\":" << (rc->crashed ? "true" : "false")
              << ",\"io_error\":" << (rc->had_io_error ? "true" : "false")
              << ",\"trace_contexts\":" << rc->trace_contexts.size()
              << ",\"folded\":" << (folded_ok ? "true" : "false")
              << ",\"bundled\":" << (bundle_ok ? "true" : "false");
    if (flight_recorder) {
      std::cout << ",\"flight_recorder\":true,\"dumped\":" << (rc->fr_dumped ? "true" : "false")
                << ",\"window_wrapped\":" << (rc->fr_window->WindowWrapped() ? "true" : "false")
                << ",\"evicted_events\":" << rc->fr_window->EvictedEvents()
                << ",\"retained_events\":" << rc->fr_window->RetainedEvents()
                << ",\"trigger_reason\":\""
                << replayfold::JsonEscapeString(
                       replayfold::TriggerReasonToString(rc->fr_trigger_info.reason))
                << "\",\"trigger_event_id\":\"" << rc->fr_trigger_info.trigger_event_id
                << "\",\"trigger_latency_us\":" << rc->fr_trigger_info.observed_latency_us;
    }
    if (has_spec) {
      std::cout << ",\"monitor_status\":\""
                << replayfold::JsonEscapeString(replayfold::ToString(rc->monitor_status)) << "\"";
    }
    std::cout << "}";
  }

  std::cout << "],\"total_events\":" << sum_events << ",\"total_gaps\":" << sum_gaps
            << ",\"total_dropped_full\":" << sum_dropped_full
            << ",\"total_dropped_oversize\":" << sum_dropped_oversize
            << ",\"crashed_rings\":" << crashed_rings
            << ",\"had_error\":" << (any_error ? "true" : "false") << "}\n";
  return any_error ? 1 : 0;
}
