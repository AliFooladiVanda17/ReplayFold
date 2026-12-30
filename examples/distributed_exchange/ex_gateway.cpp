#include "exchange_common.hpp"

#include <iostream>
#include <string>

int main(int argc, char** argv) {
  const std::string prefix = ex::GetArg(argc, argv, "--prefix", "ex");
  const int order_count = std::stoi(ex::GetArg(argc, argv, "--orders", "4"));

  auto tel = ex::CreateOrOpenRing(ex::RingName(prefix, "gateway"), ex::kNodeGateway, "gateway");
  auto ipc_out = ex::WaitOpenRing(ex::RingName(prefix, "ipc_gw_hub"));
  if (!tel || !ipc_out) {
    std::cerr << "gateway: failed to open SHM rings\n";
    return 1;
  }

  std::uint64_t hlc_ns = 1000000ULL;
  std::uint16_t hlc_log = 0U;
  std::uint64_t seq = 1ULL;

  for (int i = 1; i <= order_count; ++i) {
    replayfold::AdvanceHlc(hlc_ns + static_cast<std::uint64_t>(i) * std::uint64_t{10000}, hlc_ns,
                           hlc_log);
    ex::Packet p;
    p.msg_type = ex::kMsgOrderNew;
    p.side = (i % 2 == 1) ? 0U : 1U;
    p.symbol_id = 1U;
    p.order_id = static_cast<std::uint64_t>(i);
    p.qty = 10;
    p.price = 100;
    p.ctx.trace_id_hi = 0ULL;
    p.ctx.trace_id_lo = static_cast<std::uint64_t>(5000 + i);
    p.ctx.origin_node_id = ex::kNodeGateway;
    p.ctx.origin_event_id = seq;
    p.ctx.hlc_ns = hlc_ns;
    p.ctx.hlc_logical = hlc_log;
    p.ctx.flags = replayfold::kTraceCtxFlagSampled | replayfold::kTraceCtxFlagHasHlc;

    char json_buf[160]{};
    const std::size_t json_len = ex::FormatPacketTelemetryJson(p, json_buf, sizeof(json_buf));
    replayfold::ShmPublishInput ev;
    ev.actor_id = 1ULL;
    ev.seq_in_actor = seq++;
    ev.kind = replayfold::CpgEventKind::kSend;
    ev.op_descriptor = "order_submit";
    ev.input_bytes =
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(json_buf), json_len);
    ev.trace_ctx = &p.ctx;
    (void)tel->TryPublish(ev);

    if (!ex::SendIpcPacket(*ipc_out, p)) {
      std::cerr << "gateway: IPC send failed\n";
      return 1;
    }
  }

  ex::Packet done;
  done.msg_type = ex::kMsgShutdown;
  done.ctx.trace_id_lo = 999999ULL;
  done.ctx.origin_node_id = ex::kNodeGateway;
  done.ctx.origin_event_id = seq;
  done.ctx.hlc_ns = hlc_ns + std::uint64_t{50000};
  done.ctx.flags = replayfold::kTraceCtxFlagSampled | replayfold::kTraceCtxFlagHasHlc;
  (void)ex::SendIpcPacket(*ipc_out, done);

  tel->MarkProducerExit();
  return 0;
}
