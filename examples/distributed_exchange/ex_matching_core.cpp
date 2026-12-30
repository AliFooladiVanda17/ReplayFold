#include "exchange_common.hpp"
#include "replayfold/stitch.hpp"

#include <iostream>
#include <string>

namespace {

struct BookState {
  std::int64_t resting_buy_qty = 0;
  std::int64_t filled_qty = 0;
  std::int64_t ordered_qty = 20;  // Synthetic total client allocation for demo invariant
  std::uint64_t next_fill_id = 1ULL;
  bool duplicate_order_seen = false;
  std::unordered_set<std::uint64_t> seen_orders;

  std::int64_t ProcessOrder(const ex::Packet& p, ex::Packet& out_fill) {
    if (!seen_orders.insert(p.order_id).second) {
      // Faulty idempotency check: still emits a duplicate fill, driving filled_qty above expected.
      duplicate_order_seen = true;
    }
    std::int64_t matched = 0;
    if (p.side == 0U) {
      resting_buy_qty += p.qty;
    } else {
      matched = (resting_buy_qty >= p.qty) ? p.qty : resting_buy_qty;
      resting_buy_qty -= matched;
      if (matched > 0) {
        filled_qty += matched;
        out_fill = p;
        out_fill.msg_type = ex::kMsgFill;
        out_fill.fill_id = next_fill_id++;
        out_fill.qty = matched;
      }
    }
    return matched;
  }

  std::string SnapshotJson() const {
    return "{\"filled_qty\":" + std::to_string(filled_qty) +
           ",\"ordered_qty\":" + std::to_string(ordered_qty) +
           ",\"position\":" + std::to_string(ordered_qty - filled_qty) +
           ",\"resting_buy\":" + std::to_string(resting_buy_qty) + "}";
  }
};

}  // namespace

int main(int argc, char** argv) {
  const std::string replay_path = ex::GetArg(argc, argv, "--replay");
  if (!replay_path.empty()) {
    // Isolated single-service deterministic replay: no gateway/hub/risk running!
    replayfold::IsolatedServiceReplayer replayer;
    replayfold::Diagnostic err;
    if (replayfold::IsolatedServiceReplayer::LoadFromFile(replayfold::pal::Utf8ToPath(replay_path),
                                                          replayer,
                                                          err) != replayfold::Verdict::kClean) {
      std::cerr << "matching_core replay load failed: " << err.message << "\n";
      return 2;
    }
    BookState book;
    std::size_t replayed = 0U;
    while (const auto* msg = replayer.NextMessage()) {
      ex::Packet p;
      if (!ex::DecodePacketTelemetryJson(msg->payload_bytes, p)) {
        continue;
      }
      ex::Packet fill;
      (void)book.ProcessOrder(p, fill);
      ++replayed;
    }
    const bool violated = (book.filled_qty > book.ordered_qty) || book.duplicate_order_seen;
    std::cout << "{\"service\":\"matching_core\",\"mode\":\"isolated_replay\",\"replayed\":"
              << replayed << ",\"filled_qty\":" << book.filled_qty
              << ",\"ordered_qty\":" << book.ordered_qty
              << ",\"duplicate_order_seen\":" << (book.duplicate_order_seen ? "true" : "false")
              << ",\"violated\":" << (violated ? "true" : "false") << "}\n";
    return violated ? 1 : 0;
  }

  const std::string prefix = ex::GetArg(argc, argv, "--prefix", "ex");
  auto tel = ex::CreateOrOpenRing(ex::RingName(prefix, "matching_core"), ex::kNodeMatching,
                                  "matching_core");
  auto ipc_hub_match =
      ex::CreateOrOpenRing(ex::RingName(prefix, "ipc_hub_match"), ex::kNodeMatching, "ipc");
  auto ipc_match_hub = ex::WaitOpenRing(ex::RingName(prefix, "ipc_match_hub"));
  if (!tel || !ipc_hub_match || !ipc_match_hub) {
    std::cerr << "matching_core: failed to open SHM rings\n";
    return 1;
  }

  BookState book;
  std::uint64_t hlc_ns = 1000000ULL;
  std::uint16_t hlc_log = 0U;
  std::uint64_t seq = 1ULL;
  ex::Packet p;

  while (ex::RecvIpcPacket(*ipc_hub_match, p)) {
    replayfold::AdvanceHlc(hlc_ns + std::uint64_t{10000}, hlc_ns, hlc_log, true, p.ctx.hlc_ns,
                           p.ctx.hlc_logical);
    if (p.msg_type == ex::kMsgShutdown) {
      (void)ex::SendIpcPacket(*ipc_match_hub, p);
      break;
    }
    char rx_json[160]{};
    const std::size_t rx_len = ex::FormatPacketTelemetryJson(p, rx_json, sizeof(rx_json));
    replayfold::ShmPublishInput rx_ev;
    rx_ev.actor_id = 1ULL;
    rx_ev.seq_in_actor = seq++;
    rx_ev.kind = replayfold::CpgEventKind::kRecv;
    rx_ev.op_descriptor = "match_recv_order";
    rx_ev.input_bytes =
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(rx_json), rx_len);
    rx_ev.trace_ctx = &p.ctx;
    (void)tel->TryPublish(rx_ev);

    ex::Packet fill;
    const std::int64_t matched = book.ProcessOrder(p, fill);
    const std::string snap = book.SnapshotJson();
    replayfold::ShmPublishInput cp_ev;
    cp_ev.actor_id = 1ULL;
    cp_ev.seq_in_actor = seq++;
    cp_ev.kind = replayfold::CpgEventKind::kCheckpoint;
    cp_ev.op_descriptor = "match_state";
    cp_ev.state_snapshot_bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(snap.data()), snap.size());
    (void)tel->TryPublish(cp_ev);

    if (matched > 0) {
      fill.ctx = p.ctx;
      fill.ctx.origin_node_id = ex::kNodeMatching;
      fill.ctx.origin_event_id = seq;
      fill.ctx.hlc_ns = hlc_ns;
      fill.ctx.hlc_logical = hlc_log;
      char tx_json[160]{};
      const std::size_t tx_len = ex::FormatPacketTelemetryJson(fill, tx_json, sizeof(tx_json));
      replayfold::ShmPublishInput tx_ev;
      tx_ev.actor_id = 1ULL;
      tx_ev.seq_in_actor = seq++;
      tx_ev.kind = replayfold::CpgEventKind::kSend;
      tx_ev.op_descriptor = "match_send_fill";
      tx_ev.input_bytes =
          std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(tx_json), tx_len);
      tx_ev.trace_ctx = &fill.ctx;
      (void)tel->TryPublish(tx_ev);
      (void)ex::SendIpcPacket(*ipc_match_hub, fill);
    }
  }

  tel->MarkProducerExit();
  return 0;
}
