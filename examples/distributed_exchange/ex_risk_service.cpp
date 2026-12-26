#include "exchange_common.hpp"

#include <iostream>
#include <string>

int main(int argc, char** argv) {
  const std::string prefix = ex::GetArg(argc, argv, "--prefix", "ex");

  auto tel =
      ex::CreateOrOpenRing(ex::RingName(prefix, "risk_service"), ex::kNodeRisk, "risk_service");
  auto ipc_hub_risk =
      ex::CreateOrOpenRing(ex::RingName(prefix, "ipc_hub_risk"), ex::kNodeRisk, "ipc");
  if (!tel || !ipc_hub_risk) {
    std::cerr << "risk_service: failed to open SHM rings\n";
    return 1;
  }

  std::int64_t position = 20;  // Starting allowed exposure budget
  std::int64_t filled_qty = 0;
  const std::int64_t ordered_qty = 20;
  std::uint64_t seq = 1ULL;
  ex::Packet p;

  while (ex::RecvIpcPacket(*ipc_hub_risk, p)) {
    if (p.msg_type == ex::kMsgShutdown) {
      break;
    }
    char rx_json[160]{};
    const std::size_t rx_len = ex::FormatPacketTelemetryJson(p, rx_json, sizeof(rx_json));
    replayfold::ShmPublishInput rx_ev;
    rx_ev.actor_id = 1ULL;
    rx_ev.seq_in_actor = seq++;
    rx_ev.kind = replayfold::CpgEventKind::kRecv;
    rx_ev.op_descriptor = "risk_recv_fill";
    rx_ev.input_bytes =
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(rx_json), rx_len);
    rx_ev.trace_ctx = &p.ctx;
    (void)tel->TryPublish(rx_ev);

    filled_qty += p.qty;
    position = ordered_qty - filled_qty;
    const std::string snap = "{\"filled_qty\":" + std::to_string(filled_qty) +
                             ",\"ordered_qty\":" + std::to_string(ordered_qty) +
                             ",\"position\":" + std::to_string(position) + "}";
    replayfold::ShmPublishInput cp_ev;
    cp_ev.actor_id = 1ULL;
    cp_ev.seq_in_actor = seq++;
    cp_ev.kind = replayfold::CpgEventKind::kCheckpoint;
    cp_ev.op_descriptor = "risk_state";
    cp_ev.state_snapshot_bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(snap.data()), snap.size());
    (void)tel->TryPublish(cp_ev);
  }

  tel->MarkProducerExit();
  return 0;
}
