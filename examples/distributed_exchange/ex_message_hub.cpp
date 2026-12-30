#include "exchange_common.hpp"

#include <iostream>
#include <string>

int main(int argc, char** argv) {
  const std::string prefix = ex::GetArg(argc, argv, "--prefix", "ex");
  const bool dup_fault = ex::GetArg(argc, argv, "--inject-fault") == "duplicate-fill";

  auto tel = ex::CreateOrOpenRing(ex::RingName(prefix, "message_hub"), ex::kNodeHub, "message_hub");
  auto ipc_gw_hub = ex::CreateOrOpenRing(ex::RingName(prefix, "ipc_gw_hub"), ex::kNodeHub, "ipc");
  auto ipc_match_hub =
      ex::CreateOrOpenRing(ex::RingName(prefix, "ipc_match_hub"), ex::kNodeHub, "ipc");
  auto ipc_hub_match = ex::WaitOpenRing(ex::RingName(prefix, "ipc_hub_match"));
  auto ipc_hub_risk = ex::WaitOpenRing(ex::RingName(prefix, "ipc_hub_risk"));
  if (!tel || !ipc_gw_hub || !ipc_match_hub || !ipc_hub_match || !ipc_hub_risk) {
    std::cerr << "message_hub: failed to open SHM rings\n";
    return 1;
  }

  std::uint64_t hlc_ns = 1000000ULL;
  std::uint16_t hlc_log = 0U;
  std::uint64_t seq = 1ULL;
  bool injected_once = false;

  // Phase 1: forward client orders gateway -> matching_core (optionally duplicating order #1).
  ex::Packet p;
  while (ex::RecvIpcPacket(*ipc_gw_hub, p)) {
    replayfold::AdvanceHlc(hlc_ns + std::uint64_t{10000}, hlc_ns, hlc_log, true, p.ctx.hlc_ns,
                           p.ctx.hlc_logical);
    if (p.msg_type == ex::kMsgShutdown) {
      (void)ex::SendIpcPacket(*ipc_hub_match, p);
      break;
    }
    char rx_json[160]{};
    const std::size_t rx_len = ex::FormatPacketTelemetryJson(p, rx_json, sizeof(rx_json));
    replayfold::ShmPublishInput rx_ev;
    rx_ev.actor_id = 1ULL;
    rx_ev.seq_in_actor = seq++;
    rx_ev.kind = replayfold::CpgEventKind::kRecv;
    rx_ev.op_descriptor = "hub_recv_order";
    rx_ev.input_bytes =
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(rx_json), rx_len);
    rx_ev.trace_ctx = &p.ctx;
    (void)tel->TryPublish(rx_ev);

    // Emit SEND edge from hub with updated origin (node=hub, event=seq) carrying same trace_id.
    ex::Packet fwd = p;
    fwd.ctx.origin_node_id = ex::kNodeHub;
    fwd.ctx.origin_event_id = seq;
    fwd.ctx.hlc_ns = hlc_ns;
    fwd.ctx.hlc_logical = hlc_log;
    char tx_json[160]{};
    const std::size_t tx_len = ex::FormatPacketTelemetryJson(fwd, tx_json, sizeof(tx_json));
    replayfold::ShmPublishInput tx_ev;
    tx_ev.actor_id = 1ULL;
    tx_ev.seq_in_actor = seq++;
    tx_ev.kind = replayfold::CpgEventKind::kSend;
    tx_ev.op_descriptor = "hub_fwd_order";
    tx_ev.input_bytes =
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(tx_json), tx_len);
    tx_ev.trace_ctx = &fwd.ctx;
    (void)tel->TryPublish(tx_ev);
    (void)ex::SendIpcPacket(*ipc_hub_match, fwd);

    if (dup_fault && !injected_once && p.order_id == 1ULL) {
      // Fault 1: broker redelivers the exact same order wire header to matching_core.
      injected_once = true;
      (void)ex::SendIpcPacket(*ipc_hub_match, fwd);
    }
  }

  bool dup_fill_once = false;
  // Phase 2: forward fills matching_core -> risk_service.
  while (ex::RecvIpcPacket(*ipc_match_hub, p)) {
    replayfold::AdvanceHlc(hlc_ns + std::uint64_t{10000}, hlc_ns, hlc_log, true, p.ctx.hlc_ns,
                           p.ctx.hlc_logical);
    if (p.msg_type == ex::kMsgShutdown) {
      (void)ex::SendIpcPacket(*ipc_hub_risk, p);
      break;
    }
    char rx_json[160]{};
    const std::size_t rx_len = ex::FormatPacketTelemetryJson(p, rx_json, sizeof(rx_json));
    replayfold::ShmPublishInput rx_ev;
    rx_ev.actor_id = 1ULL;
    rx_ev.seq_in_actor = seq++;
    rx_ev.kind = replayfold::CpgEventKind::kRecv;
    rx_ev.op_descriptor = "hub_recv_fill";
    rx_ev.input_bytes =
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(rx_json), rx_len);
    rx_ev.trace_ctx = &p.ctx;
    (void)tel->TryPublish(rx_ev);

    ex::Packet fwd = p;
    fwd.ctx.origin_node_id = ex::kNodeHub;
    fwd.ctx.origin_event_id = seq;
    fwd.ctx.hlc_ns = hlc_ns;
    fwd.ctx.hlc_logical = hlc_log;
    char tx_json[160]{};
    const std::size_t tx_len = ex::FormatPacketTelemetryJson(fwd, tx_json, sizeof(tx_json));
    replayfold::ShmPublishInput tx_ev;
    tx_ev.actor_id = 1ULL;
    tx_ev.seq_in_actor = seq++;
    tx_ev.kind = replayfold::CpgEventKind::kSend;
    tx_ev.op_descriptor = "hub_fwd_fill";
    tx_ev.input_bytes =
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(tx_json), tx_len);
    tx_ev.trace_ctx = &fwd.ctx;
    (void)tel->TryPublish(tx_ev);
    (void)ex::SendIpcPacket(*ipc_hub_risk, fwd);

    if (dup_fault && !dup_fill_once) {
      // Fault 2: broker redelivers the exact same fill wire header to risk_service.
      dup_fill_once = true;
      (void)ex::SendIpcPacket(*ipc_hub_risk, fwd);
    }
  }

  tel->MarkProducerExit();
  return 0;
}
