#pragma once

#include "pal.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/shm_ring.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

namespace ex {

inline constexpr std::uint64_t kNodeGateway = 1001ULL;
inline constexpr std::uint64_t kNodeHub = 1002ULL;
inline constexpr std::uint64_t kNodeMatching = 1003ULL;
inline constexpr std::uint64_t kNodeRisk = 1004ULL;

inline constexpr std::uint8_t kMsgOrderNew = 1U;
inline constexpr std::uint8_t kMsgFill = 2U;
inline constexpr std::uint8_t kMsgShutdown = 9U;

// Generic synthetic wire packet carrying the compact 32-byte ReplayFold header.
inline constexpr std::size_t kPacketBytes = 72U;

struct Packet {
  replayfold::TraceContext ctx{};
  std::uint8_t msg_type = 0U;
  std::uint8_t side = 0U;  // 0 = buy, 1 = sell
  std::uint16_t reserved = 0U;
  std::uint32_t symbol_id = 1U;
  std::uint64_t order_id = 0ULL;
  std::uint64_t fill_id = 0ULL;
  std::int64_t qty = 0;
  std::int64_t price = 0;
};

inline bool EncodePacket(const Packet& p, std::array<std::uint8_t, kPacketBytes>& out) noexcept {
  replayfold::Diagnostic err;
  if (replayfold::EncodeWireHeader32(p.ctx, std::span<std::uint8_t, 32>(out.data(), 32U), err) !=
      replayfold::Verdict::kClean) {
    return false;
  }
  out[32] = p.msg_type;
  out[33] = p.side;
  replayfold::pal::WriteLe16(out.data() + 34U, 0U);
  replayfold::pal::WriteLe32(out.data() + 36U, p.symbol_id);
  replayfold::pal::WriteLe64(out.data() + 40U, p.order_id);
  replayfold::pal::WriteLe64(out.data() + 48U, p.fill_id);
  replayfold::pal::WriteLe64(out.data() + 56U, static_cast<std::uint64_t>(p.qty));
  replayfold::pal::WriteLe64(out.data() + 64U, static_cast<std::uint64_t>(p.price));
  return true;
}

inline std::size_t FormatPacketTelemetryJson(const Packet& p, char* buf, std::size_t cap) noexcept {
  const int n = std::snprintf(
      buf, cap,
      "{\"msg\":%u,\"side\":%u,\"sym\":%u,\"oid\":%llu,\"fid\":%llu,\"qty\":%lld,\"px\":%lld}",
      static_cast<unsigned>(p.msg_type), static_cast<unsigned>(p.side),
      static_cast<unsigned>(p.symbol_id), static_cast<unsigned long long>(p.order_id),
      static_cast<unsigned long long>(p.fill_id), static_cast<long long>(p.qty),
      static_cast<long long>(p.price));
  return (n > 0 && static_cast<std::size_t>(n) < cap) ? static_cast<std::size_t>(n) : 0U;
}

inline bool ParseJsonIntField(std::string_view json, std::string_view key,
                              std::int64_t& out) noexcept {
  const std::size_t kpos = json.find(key);
  if (kpos == std::string_view::npos) {
    return false;
  }
  std::size_t p = kpos + key.size();
  while (p < json.size() && (json[p] == ':' || json[p] == ' ')) {
    ++p;
  }
  if (p >= json.size()) {
    return false;
  }
  bool neg = false;
  if (json[p] == '-') {
    neg = true;
    ++p;
  }
  if (p >= json.size() || json[p] < '0' || json[p] > '9') {
    return false;
  }
  std::int64_t v = 0;
  while (p < json.size() && json[p] >= '0' && json[p] <= '9') {
    v = v * 10 + (json[p] - '0');
    ++p;
  }
  out = neg ? -v : v;
  return true;
}

inline bool DecodePacketTelemetryJson(std::span<const std::uint8_t> bytes, Packet& out) noexcept {
  const std::string_view sv(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  std::int64_t msg = 0;
  std::int64_t side = 0;
  std::int64_t sym = 0;
  std::int64_t oid = 0;
  std::int64_t fid = 0;
  if (!ParseJsonIntField(sv, "\"msg\"", msg) || !ParseJsonIntField(sv, "\"side\"", side) ||
      !ParseJsonIntField(sv, "\"sym\"", sym) || !ParseJsonIntField(sv, "\"oid\"", oid) ||
      !ParseJsonIntField(sv, "\"fid\"", fid) || !ParseJsonIntField(sv, "\"qty\"", out.qty) ||
      !ParseJsonIntField(sv, "\"px\"", out.price)) {
    return false;
  }
  out.msg_type = static_cast<std::uint8_t>(msg);
  out.side = static_cast<std::uint8_t>(side);
  out.symbol_id = static_cast<std::uint32_t>(sym);
  out.order_id = static_cast<std::uint64_t>(oid);
  out.fill_id = static_cast<std::uint64_t>(fid);
  return true;
}

inline bool DecodePacket(std::span<const std::uint8_t> bytes, Packet& out) noexcept {
  if (bytes.size() != kPacketBytes) {
    return false;
  }
  replayfold::Diagnostic err;
  if (replayfold::DecodeWireHeader32(std::span<const std::uint8_t, 32>(bytes.data(), 32U), out.ctx,
                                     err) != replayfold::Verdict::kClean) {
    return false;
  }
  out.msg_type = bytes[32];
  out.side = bytes[33];
  out.reserved = replayfold::pal::ReadLe16(bytes.data() + 34U);
  out.symbol_id = replayfold::pal::ReadLe32(bytes.data() + 36U);
  out.order_id = replayfold::pal::ReadLe64(bytes.data() + 40U);
  out.fill_id = replayfold::pal::ReadLe64(bytes.data() + 48U);
  out.qty = static_cast<std::int64_t>(replayfold::pal::ReadLe64(bytes.data() + 56U));
  out.price = static_cast<std::int64_t>(replayfold::pal::ReadLe64(bytes.data() + 64U));
  return out.reserved == 0U;
}

inline std::unique_ptr<replayfold::ShmRing> CreateOrOpenRing(std::string_view name,
                                                             std::uint64_t node_id,
                                                             std::string_view svc,
                                                             std::size_t slots = 256U) {
  replayfold::Diagnostic err;
  std::unique_ptr<replayfold::ShmRing> r;
  // Prefer attaching to a collector-owned ring so mappings outlive fast/crashed producers.
  if (replayfold::ShmRing::Open(name, r, err) == replayfold::Verdict::kClean) {
    r->AttachProducer();
    return r;
  }
  replayfold::ShmRingConfig cfg;
  cfg.slot_count = slots;
  cfg.slot_payload_bytes = 512U;
  cfg.node_id = node_id;
  cfg.service_name = std::string(svc);
  if (replayfold::ShmRing::Create(name, cfg, r, err) != replayfold::Verdict::kClean) {
    return nullptr;
  }
  r->AttachProducer();
  return r;
}

inline std::unique_ptr<replayfold::ShmRing> WaitOpenRing(std::string_view name,
                                                         int timeout_ms = 5000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    std::unique_ptr<replayfold::ShmRing> r;
    replayfold::Diagnostic err;
    if (replayfold::ShmRing::Open(name, r, err) == replayfold::Verdict::kClean) {
      return r;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return nullptr;
}

inline bool SendIpcPacket(replayfold::ShmRing& ipc, const Packet& p) {
  std::array<std::uint8_t, kPacketBytes> buf{};
  if (!EncodePacket(p, buf)) {
    return false;
  }
  replayfold::ShmPublishInput in;
  in.actor_id = 1ULL;
  in.kind = replayfold::CpgEventKind::kSend;
  in.op_descriptor = "ipc";
  in.input_bytes = buf;
  in.trace_ctx = &p.ctx;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
  while (std::chrono::steady_clock::now() < deadline) {
    if (ipc.TryPublish(in) == replayfold::RecordStatus::kOk) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return false;
}

inline bool RecvIpcPacket(replayfold::ShmRing& ipc, Packet& out, int timeout_ms = 5000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  replayfold::ShmConsumedEvent ce;
  while (std::chrono::steady_clock::now() < deadline) {
    if (ipc.TryConsume(ce) == replayfold::ShmPollStatus::kEvent) {
      return DecodePacket(ce.event.input_bytes, out);
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return false;
}

inline std::string GetArg(int argc, char** argv, std::string_view key, std::string_view def = "") {
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string_view(argv[i]) == key) {
      return std::string(argv[i + 1]);
    }
  }
  return std::string(def);
}

inline bool HasFlag(int argc, char** argv, std::string_view key) {
  for (int i = 1; i < argc; ++i) {
    if (std::string_view(argv[i]) == key) {
      return true;
    }
  }
  return false;
}

inline std::string RingName(std::string_view prefix, std::string_view suffix) {
  return std::string(prefix) + "_" + std::string(suffix);
}

}  // namespace ex
