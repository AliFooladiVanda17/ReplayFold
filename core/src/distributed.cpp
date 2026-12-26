#include "replayfold/distributed.hpp"

#include "crc32c.hpp"
#include "pal.hpp"

#include <array>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace replayfold {
namespace {

constexpr std::uint8_t kHexInvalid = 0xFFU;
constexpr std::string_view kHexLower = "0123456789abcdef";
constexpr std::string_view kRfVendorPrefix = "rf=v1.";

Verdict Fail(Diagnostic& err, std::string_view code, std::string_view msg,
             Verdict verdict = Verdict::kMalformedInput) noexcept {
  // Never allow std::string allocation failure on error-message formatting to call std::terminate.
  try {
    err.code.assign(code.data(), code.size());
    err.message.assign(msg.data(), msg.size());
  } catch (...) {
  }
  return verdict;
}

std::uint8_t HexNibbleLower(char ch) noexcept {
  if (ch >= '0' && ch <= '9') {
    return static_cast<std::uint8_t>(ch - '0');
  }
  if (ch >= 'a' && ch <= 'f') {
    return static_cast<std::uint8_t>(10 + (ch - 'a'));
  }
  return kHexInvalid;
}

bool ParseHex64Lower(std::string_view s, std::uint64_t& out) noexcept {
  if (s.size() != 16U) {
    return false;
  }
  std::uint64_t v = 0ULL;
  for (char ch : s) {
    const std::uint8_t nib = HexNibbleLower(ch);
    if (nib == kHexInvalid) {
      return false;
    }
    v = (v << 4U) | nib;
  }
  out = v;
  return true;
}

bool ParseHexByteLower(std::string_view s, std::uint8_t& out) noexcept {
  if (s.size() != 2U) {
    return false;
  }
  const std::uint8_t hi = HexNibbleLower(s[0]);
  const std::uint8_t lo = HexNibbleLower(s[1]);
  if (hi == kHexInvalid || lo == kHexInvalid) {
    return false;
  }
  out = static_cast<std::uint8_t>((hi << 4U) | lo);
  return true;
}

void WriteHex64Lower(std::uint64_t v, char* dst) noexcept {
  for (int i = 15; i >= 0; --i) {
    dst[i] = kHexLower[static_cast<std::size_t>(v & 0xFULL)];
    v >>= 4U;
  }
}

void WriteHexByteLower(std::uint8_t b, char* dst) noexcept {
  dst[0] = kHexLower[(b >> 4U) & 0xFU];
  dst[1] = kHexLower[b & 0xFU];
}

std::uint16_t ComputeWire32Crc16(const std::uint8_t* bytes) noexcept {
  std::array<std::uint8_t, 32> zeroed{};
  std::memcpy(zeroed.data(), bytes, 32U);
  zeroed[2] = 0U;
  zeroed[3] = 0U;
  return static_cast<std::uint16_t>(cpg_detail::Crc32cComputeConstexpr(zeroed) & 0xFFFFU);
}

bool HasControlChars(std::string_view sv) noexcept {
  for (char ch : sv) {
    const auto b = static_cast<unsigned char>(ch);
    if (b < 0x20U || b == 0x7FU) {
      return true;
    }
  }
  return false;
}

std::string_view TrimAsciiWs(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1U);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
    sv.remove_suffix(1U);
  }
  return sv;
}

}  // namespace

bool PackHlc64(std::uint64_t hlc_ns, std::uint16_t hlc_logical, std::uint64_t& out) noexcept {
  const std::uint64_t us = hlc_ns / 1000ULL;
  if (us > kHlcMaxUs || static_cast<std::uint64_t>(hlc_logical) > kHlcLogicalMask) {
    return false;
  }
  out = (us << kHlcLogicalBits) | static_cast<std::uint64_t>(hlc_logical);
  return true;
}

void UnpackHlc64(std::uint64_t packed, std::uint64_t& out_hlc_ns,
                 std::uint16_t& out_logical) noexcept {
  const std::uint64_t us = packed >> kHlcLogicalBits;
  out_logical = static_cast<std::uint16_t>(packed & kHlcLogicalMask);
  out_hlc_ns = us * 1000ULL;
}

void AdvanceHlc(std::uint64_t wall_ns, std::uint64_t& local_ns, std::uint16_t& local_logical,
                bool has_remote, std::uint64_t remote_ns, std::uint16_t remote_logical) noexcept {
  const std::uint64_t wall_us = (wall_ns / 1000ULL) > kHlcMaxUs ? kHlcMaxUs : (wall_ns / 1000ULL);
  const std::uint64_t loc_us = (local_ns / 1000ULL) > kHlcMaxUs ? kHlcMaxUs : (local_ns / 1000ULL);
  const std::uint64_t rem_us =
      (remote_ns / 1000ULL) > kHlcMaxUs ? kHlcMaxUs : (remote_ns / 1000ULL);

  const std::uint64_t old_us = loc_us;
  const std::uint16_t old_log = local_logical;
  std::uint64_t next_us = wall_us;
  if (old_us > next_us) {
    next_us = old_us;
  }
  if (has_remote && rem_us > next_us) {
    next_us = rem_us;
  }

  std::uint16_t next_log = 0U;
  if (has_remote && next_us == old_us && next_us == rem_us) {
    const std::uint32_t m =
        static_cast<std::uint32_t>(old_log > remote_logical ? old_log : remote_logical) + 1U;
    next_log = static_cast<std::uint16_t>(m <= kHlcLogicalMask ? m : kHlcLogicalMask);
  } else if (next_us == old_us) {
    const std::uint32_t m = static_cast<std::uint32_t>(old_log) + 1U;
    next_log = static_cast<std::uint16_t>(m <= kHlcLogicalMask ? m : kHlcLogicalMask);
  } else if (has_remote && next_us == rem_us) {
    const std::uint32_t m = static_cast<std::uint32_t>(remote_logical) + 1U;
    next_log = static_cast<std::uint16_t>(m <= kHlcLogicalMask ? m : kHlcLogicalMask);
  } else {
    next_log = 0U;
  }
  local_ns = next_us * 1000ULL;
  local_logical = next_log;
}

Verdict EncodeWireHeader32(const TraceContext& ctx, std::span<std::uint8_t, 32> out,
                           Diagnostic& error) noexcept {
  if (ctx.trace_id_hi != 0ULL) {
    return Fail(error, "wire32_trace_id_overflow",
                "compact 32-byte header requires trace_id_hi == 0 (use W3C headers for 128-bit)");
  }
  if (ctx.origin_node_id > static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
    return Fail(error, "wire32_node_id_overflow",
                "compact 32-byte header requires origin_node_id <= UINT32_MAX");
  }
  if ((ctx.flags & ~static_cast<std::uint32_t>(kTraceCtxKnownFlags)) != 0U) {
    return Fail(error, "wire32_unknown_flags", "compact 32-byte header supports flag bits 0x07");
  }
  std::uint64_t hlc_packed = 0ULL;
  if (!PackHlc64(ctx.hlc_ns, ctx.hlc_logical, hlc_packed)) {
    return Fail(error, "wire32_hlc_overflow", "HLC exceeds 52-bit microseconds / 12-bit logical");
  }
  out[0] = kWireHeader32Magic;
  out[1] = static_cast<std::uint8_t>((kWireHeader32Version << 4U) | (ctx.flags & 0x0FU));
  out[2] = 0U;
  out[3] = 0U;
  pal::WriteLe64(out.data() + 4U, ctx.trace_id_lo);
  pal::WriteLe32(out.data() + 12U, static_cast<std::uint32_t>(ctx.origin_node_id));
  pal::WriteLe64(out.data() + 16U, ctx.origin_event_id);
  pal::WriteLe64(out.data() + 24U, hlc_packed);
  const std::uint16_t crc16 = ComputeWire32Crc16(out.data());
  pal::WriteLe16(out.data() + 2U, crc16);
  return Verdict::kClean;
}

Verdict DecodeWireHeader32(std::span<const std::uint8_t, 32> bytes, TraceContext& out,
                           Diagnostic& error) noexcept {
  if (bytes[0] != kWireHeader32Magic) {
    return Fail(error, "wire32_bad_magic", "invalid 32-byte wire header magic");
  }
  const std::uint8_t ver = static_cast<std::uint8_t>(bytes[1] >> 4U);
  if (ver != kWireHeader32Version) {
    return Fail(error, "wire32_bad_version", "unsupported 32-byte wire header version");
  }
  const std::uint16_t stored_crc = pal::ReadLe16(bytes.data() + 2U);
  const std::uint16_t calc_crc = ComputeWire32Crc16(bytes.data());
  if (stored_crc != calc_crc) {
    return Fail(error, "wire32_crc_mismatch", "32-byte wire header checksum mismatch");
  }
  TraceContext parsed;
  parsed.trace_id_hi = 0ULL;
  parsed.trace_id_lo = pal::ReadLe64(bytes.data() + 4U);
  parsed.origin_node_id = static_cast<std::uint64_t>(pal::ReadLe32(bytes.data() + 12U));
  parsed.origin_event_id = pal::ReadLe64(bytes.data() + 16U);
  const std::uint64_t hlc_packed = pal::ReadLe64(bytes.data() + 24U);
  UnpackHlc64(hlc_packed, parsed.hlc_ns, parsed.hlc_logical);
  parsed.flags = static_cast<std::uint32_t>(bytes[1] & 0x0FU);
  out = parsed;
  return Verdict::kClean;
}

Verdict FormatW3cTraceHeaders(const TraceContext& ctx, char* tp_buf, std::size_t tp_cap,
                              std::size_t* tp_len, char* ts_buf, std::size_t ts_cap,
                              std::size_t* ts_len, Diagnostic& error) noexcept {
  if (ctx.trace_id_hi == 0ULL && ctx.trace_id_lo == 0ULL) {
    return Fail(error, "w3c_zero_trace_id", "W3C traceparent forbids an all-zero trace-id");
  }
  const std::uint64_t parent_id = ctx.origin_event_id != 0ULL
                                      ? ctx.origin_event_id
                                      : (ctx.origin_node_id != 0ULL ? ctx.origin_node_id : 1ULL);
  std::uint64_t hlc_packed = 0ULL;
  if (!PackHlc64(ctx.hlc_ns, ctx.hlc_logical, hlc_packed)) {
    return Fail(error, "w3c_hlc_overflow", "HLC exceeds 52-bit microseconds / 12-bit logical");
  }

  // Exact traceparent: "00-" (3) + hi (16) + lo (16) + "-" (1) + parent (16) + "-" (1) + fl (2) =
  // 55
  if (tp_buf == nullptr || tp_cap < (kW3cTraceparentLen + 1U)) {
    return Fail(error, "buffer_too_small", "traceparent buffer requires at least 56 bytes",
                Verdict::kResourceExhaustion);
  }
  std::array<char, 56> tp{};
  tp[0] = '0';
  tp[1] = '0';
  tp[2] = '-';
  WriteHex64Lower(ctx.trace_id_hi, tp.data() + 3U);
  WriteHex64Lower(ctx.trace_id_lo, tp.data() + 19U);
  tp[35] = '-';
  WriteHex64Lower(parent_id, tp.data() + 36U);
  tp[52] = '-';
  WriteHexByteLower(static_cast<std::uint8_t>(ctx.flags & 0xFFU), tp.data() + 53U);
  tp[55] = '\0';
  std::memcpy(tp_buf, tp.data(), 56U);
  if (tp_len != nullptr) {
    *tp_len = kW3cTraceparentLen;
  }

  // tracestate: "rf=v1.<16hex node>.<16hex event>.<16hex hlc>" = 6 + 16 + 1 + 16 + 1 + 16 = 56
  constexpr std::size_t kTsLen = 56U;
  if (ts_buf != nullptr) {
    if (ts_cap < (kTsLen + 1U)) {
      return Fail(error, "buffer_too_small", "tracestate buffer requires at least 57 bytes",
                  Verdict::kResourceExhaustion);
    }
    std::array<char, 57> ts{};
    std::memcpy(ts.data(), kRfVendorPrefix.data(), kRfVendorPrefix.size());
    WriteHex64Lower(ctx.origin_node_id, ts.data() + 6U);
    ts[22] = '.';
    WriteHex64Lower(ctx.origin_event_id, ts.data() + 23U);
    ts[39] = '.';
    WriteHex64Lower(hlc_packed, ts.data() + 40U);
    ts[56] = '\0';
    std::memcpy(ts_buf, ts.data(), 57U);
  }
  if (ts_len != nullptr) {
    *ts_len = kTsLen;
  }
  return Verdict::kClean;
}

Verdict ParseW3cTraceHeaders(std::string_view traceparent, std::string_view tracestate,
                             TraceContext& out, Diagnostic& error) noexcept {
  traceparent = TrimAsciiWs(traceparent);
  if (traceparent.size() != kW3cTraceparentLen || HasControlChars(traceparent)) {
    return Fail(error, "w3c_bad_length", "traceparent must be exactly 55 printable ASCII bytes");
  }
  if (traceparent[0] != '0' || traceparent[1] != '0' || traceparent[2] != '-' ||
      traceparent[35] != '-' || traceparent[52] != '-') {
    return Fail(error, "w3c_bad_format", "traceparent must match 00-<32hex>-<16hex>-<2hex>");
  }
  std::uint64_t tid_hi = 0ULL;
  std::uint64_t tid_lo = 0ULL;
  std::uint64_t parent_id = 0ULL;
  std::uint8_t flags = 0U;
  if (!ParseHex64Lower(traceparent.substr(3U, 16U), tid_hi) ||
      !ParseHex64Lower(traceparent.substr(19U, 16U), tid_lo) ||
      !ParseHex64Lower(traceparent.substr(36U, 16U), parent_id) ||
      !ParseHexByteLower(traceparent.substr(53U, 2U), flags)) {
    return Fail(error, "w3c_bad_hex", "traceparent fields must be lowercase hex");
  }
  if ((tid_hi == 0ULL && tid_lo == 0ULL) || parent_id == 0ULL) {
    return Fail(error, "w3c_zero_id", "traceparent forbids all-zero trace-id or parent-id");
  }

  TraceContext parsed;
  parsed.trace_id_hi = tid_hi;
  parsed.trace_id_lo = tid_lo;
  parsed.origin_node_id = 0ULL;
  parsed.origin_event_id = parent_id;
  parsed.hlc_ns = 0ULL;
  parsed.hlc_logical = 0U;
  parsed.flags = static_cast<std::uint32_t>(flags);

  if (!tracestate.empty()) {
    if (tracestate.size() > kW3cTracestateMaxBytes || HasControlChars(tracestate)) {
      return Fail(error, "w3c_bad_tracestate", "tracestate oversized or contains control bytes");
    }
    bool saw_rf = false;
    std::size_t pos = 0U;
    while (pos <= tracestate.size()) {
      const std::size_t comma = tracestate.find(',', pos);
      const std::string_view item = TrimAsciiWs(tracestate.substr(
          pos, comma == std::string_view::npos ? tracestate.size() - pos : comma - pos));
      if (item.starts_with(kRfVendorPrefix)) {
        if (saw_rf) {
          return Fail(error, "w3c_duplicate_rf_state",
                      "tracestate must not contain duplicate rf=v1 entries");
        }
        saw_rf = true;
        const std::string_view rest = item.substr(kRfVendorPrefix.size());
        if (rest.size() != 50U || rest[16] != '.' || rest[33] != '.') {
          return Fail(error, "w3c_bad_rf_state",
                      "rf tracestate entry must match rf=v1.<16hex>.<16hex>.<16hex>");
        }
        std::uint64_t node_id = 0ULL;
        std::uint64_t ev_id = 0ULL;
        std::uint64_t hlc_packed = 0ULL;
        if (!ParseHex64Lower(rest.substr(0U, 16U), node_id) ||
            !ParseHex64Lower(rest.substr(17U, 16U), ev_id) ||
            !ParseHex64Lower(rest.substr(34U, 16U), hlc_packed)) {
          return Fail(error, "w3c_bad_rf_hex", "rf tracestate fields must be lowercase hex");
        }
        if (ev_id == 0ULL) {
          return Fail(error, "w3c_zero_rf_event_id", "rf tracestate origin_event_id must be >= 1");
        }
        parsed.origin_node_id = node_id;
        parsed.origin_event_id = ev_id;
        UnpackHlc64(hlc_packed, parsed.hlc_ns, parsed.hlc_logical);
      }
      if (comma == std::string_view::npos) {
        break;
      }
      pos = comma + 1U;
    }
  }
  out = parsed;
  return Verdict::kClean;
}

Verdict EncodeTraceContextTable(std::span<const CpgTraceContextEntry> entries,
                                std::vector<std::uint8_t>& out, Diagnostic& error) {
  out.clear();
  if (entries.size() > (std::numeric_limits<std::size_t>::max() / kTraceContextEntryBytes)) {
    error = Diagnostic{"trace_ctx_overflow", "trace context table size overflow", 0U, 0U, 0U};
    return Verdict::kResourceExhaustion;
  }
  out.resize(entries.size() * kTraceContextEntryBytes, 0U);
  std::size_t off = 0U;
  for (const auto& e : entries) {
    if (e.event_id == 0ULL) {
      error =
          Diagnostic{"invalid_event_id", "trace context entry event_id must be >= 1", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    std::uint64_t hlc_packed = 0ULL;
    if (!PackHlc64(e.ctx.hlc_ns, e.ctx.hlc_logical, hlc_packed)) {
      error = Diagnostic{"hlc_overflow", "HLC exceeds 52-bit microseconds / 12-bit logical", 0U, 0U,
                         e.event_id};
      return Verdict::kMalformedInput;
    }
    pal::WriteLe64(out.data() + off, e.event_id);
    pal::WriteLe64(out.data() + off + 8U, e.ctx.trace_id_hi);
    pal::WriteLe64(out.data() + off + 16U, e.ctx.trace_id_lo);
    pal::WriteLe64(out.data() + off + 24U, e.ctx.origin_node_id);
    pal::WriteLe64(out.data() + off + 32U, e.ctx.origin_event_id);
    pal::WriteLe64(out.data() + off + 40U, hlc_packed);
    pal::WriteLe32(out.data() + off + 48U, e.ctx.flags);
    pal::WriteLe32(out.data() + off + 52U, 0U);
    off += kTraceContextEntryBytes;
  }
  return Verdict::kClean;
}

Verdict DecodeTraceContextTable(std::span<const std::uint8_t> payload, std::uint32_t record_count,
                                std::size_t max_entries, std::vector<CpgTraceContextEntry>& out,
                                Diagnostic& error) {
  if (static_cast<std::size_t>(record_count) > max_entries) {
    error =
        Diagnostic{"max_trace_ctx_exceeded", "trace context table exceeds max_entries", 0U, 0U, 0U};
    return Verdict::kResourceExhaustion;
  }
  if ((payload.size() % kTraceContextEntryBytes) != 0U ||
      (payload.size() / kTraceContextEntryBytes) != static_cast<std::size_t>(record_count)) {
    error = Diagnostic{"invalid_trace_ctx_size",
                       "trace context chunk payload_len != record_count * 56", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  out.reserve(out.size() + record_count);
  std::unordered_set<EventId> seen;
  seen.reserve(record_count);
  for (std::uint32_t i = 0U; i < record_count; ++i) {
    const std::size_t off = static_cast<std::size_t>(i) * kTraceContextEntryBytes;
    const EventId ev_id = pal::ReadLe64(payload.data() + off);
    const std::uint32_t reserved = pal::ReadLe32(payload.data() + off + 52U);
    if (ev_id == 0ULL) {
      error =
          Diagnostic{"invalid_event_id", "trace context entry event_id must be >= 1", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    if (reserved != 0U) {
      error = Diagnostic{"nonzero_trace_ctx_reserved", "trace context entry reserved must be 0", 0U,
                         0U, ev_id};
      return Verdict::kMalformedInput;
    }
    if (!seen.insert(ev_id).second) {
      error = Diagnostic{"duplicate_trace_ctx_event", "duplicate event_id in trace context table",
                         0U, 0U, ev_id};
      return Verdict::kMalformedInput;
    }
    CpgTraceContextEntry entry;
    entry.event_id = ev_id;
    entry.ctx.trace_id_hi = pal::ReadLe64(payload.data() + off + 8U);
    entry.ctx.trace_id_lo = pal::ReadLe64(payload.data() + off + 16U);
    entry.ctx.origin_node_id = pal::ReadLe64(payload.data() + off + 24U);
    entry.ctx.origin_event_id = pal::ReadLe64(payload.data() + off + 32U);
    const std::uint64_t hlc_packed = pal::ReadLe64(payload.data() + off + 40U);
    UnpackHlc64(hlc_packed, entry.ctx.hlc_ns, entry.ctx.hlc_logical);
    entry.ctx.flags = pal::ReadLe32(payload.data() + off + 48U);
    out.push_back(entry);
  }
  return Verdict::kClean;
}

}  // namespace replayfold
