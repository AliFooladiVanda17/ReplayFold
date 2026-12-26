#include "replayfold/proof_bundle.hpp"

#include "crc32c.hpp"
#include "json_strict.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/formal_export.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "safe_io.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {
namespace {

Verdict SetBundleErr(Verdict v, Diagnostic& error, std::string code, std::string msg) {
  error.code = std::move(code);
  error.message = std::move(msg);
  error.line = 0U;
  error.col = 0U;
  error.event_id = 0ULL;
  return v;
}

std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                    (static_cast<std::uint16_t>(p[1]) << 8U));
}

std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

std::uint64_t ReadLe64(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0ULL;
  for (std::size_t i = 0U; i < 8U; ++i) {
    v |= (static_cast<std::uint64_t>(p[i]) << (i * 8U));
  }
  return v;
}

void WriteLe16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
}

void WriteLe32(std::uint8_t* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFFU);
  p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
  p[2] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
  p[3] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
}

void WriteLe64(std::uint8_t* p, std::uint64_t v) noexcept {
  for (std::size_t i = 0U; i < 8U; ++i) {
    p[i] = static_cast<std::uint8_t>((v >> (i * 8U)) & 0xFFU);
  }
}

void AppendChunk(std::uint16_t ctype, std::uint16_t cflags, std::uint32_t rcount,
                 std::span<const std::uint8_t> payload, std::vector<std::uint8_t>& out) {
  std::uint8_t ch[kRftbChunkHeaderBytes];
  WriteLe16(ch + 0U, ctype);
  WriteLe16(ch + 2U, cflags);
  WriteLe32(ch + 4U, static_cast<std::uint32_t>(payload.size()));
  WriteLe32(ch + 8U, rcount);
  WriteLe32(ch + 12U, 0U);
  out.insert(out.end(), ch, ch + kRftbChunkHeaderBytes);
  out.insert(out.end(), payload.begin(), payload.end());
  std::uint32_t crc = CpgUpdateCrc32c(0U, ch);
  crc = CpgUpdateCrc32c(crc, payload);
  std::uint8_t cb[4];
  WriteLe32(cb, crc);
  out.insert(out.end(), cb, cb + 4U);
}

Digest256 ComputeBindingHash(const Digest256& manifest_hash, const Digest256& trace_payload_hash,
                             const Digest256& trace_merkle_root, const Digest256& spec_hash,
                             const Digest256& report_hash) noexcept {
  Sha256Hasher h;
  h.UpdateByte(kDomainProofBundle);
  h.Update(manifest_hash);
  h.Update(trace_payload_hash);
  h.Update(trace_merkle_root);
  h.Update(spec_hash);
  h.Update(report_hash);
  return h.Finalize();
}

Digest256 Sha256String(std::string_view s) noexcept {
  return Sha256(
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
}

Verdict DecodeTracePayload(RfbdTraceFormat fmt, std::span<const std::uint8_t> trace_bytes,
                           const ProofBundleLimits& limits, std::vector<CpgEvent>& out_events,
                           Digest256& out_root, Diagnostic& error) {
  out_events.clear();
  if (fmt == RfbdTraceFormat::kRftb) {
    const std::string bytes_str(reinterpret_cast<const char*>(trace_bytes.data()),
                                trace_bytes.size());
    std::istringstream iss(bytes_str, std::ios::binary);
    CpgStreamReader reader;
    const Verdict ov = reader.OpenStream(iss, limits.fold_limits.cpg_limits, false, &error);
    if (ov != Verdict::kClean) {
      return ov;
    }
    CpgEvent ev;
    for (;;) {
      CpgReadStatus st = CpgReadStatus::kEvent;
      const Verdict rv = reader.NextEvent(ev, st, error);
      if (rv != Verdict::kClean) {
        return rv;
      }
      if (st == CpgReadStatus::kEndOfFile) {
        break;
      }
      if (out_events.size() >= limits.max_events) {
        return SetBundleErr(Verdict::kResourceExhaustion, error, "max_events_exceeded",
                            "bundle trace exceeds limits.max_events");
      }
      out_events.push_back(std::move(ev));
    }
    if (reader.EofStatus() != CpgEofStatus::kEofComplete) {
      return SetBundleErr(Verdict::kMalformedInput, error, "incomplete_rftb_trace",
                          "embedded RFTB trace is truncated or missing EOF trailer");
    }
    MerkleTree mt;
    const Verdict mv = MerkleTree::BuildFromEvents(out_events, mt, error);
    if (mv != Verdict::kClean) {
      return mv;
    }
    out_root = mt.Root();
    return Verdict::kClean;
  }
  if (fmt == RfbdTraceFormat::kRftf) {
    FoldedTrace folded;
    const Verdict dv =
        FoldedTrace::DecodeBytes(trace_bytes, limits.fold_limits, true, folded, error);
    if (dv != Verdict::kClean) {
      return dv;
    }
    constexpr std::uint32_t kLossyFlags =
        kFoldFlagLossyCanonicalized | kFoldFlagDropMetadata | kFoldFlagDropSnapshots;
    if ((folded.FeatureFlags() & kLossyFlags) != 0U || folded.Mode() != FoldMode::kBitIdentical) {
      return SetBundleErr(Verdict::kMalformedInput, error, "lossy_folded_trace",
                          "cannot certify proof bundle over lossy RFTF trace; fold with "
                          "kBitIdentical");
    }
    if (folded.EventCount() > limits.max_events) {
      return SetBundleErr(Verdict::kResourceExhaustion, error, "max_events_exceeded",
                          "bundle folded trace exceeds limits.max_events");
    }
    const Verdict uv = folded.Unfold(out_events, error);
    if (uv != Verdict::kClean) {
      return uv;
    }
    out_root = folded.MerkleRoot();
    return Verdict::kClean;
  }
  return SetBundleErr(Verdict::kMalformedInput, error, "invalid_trace_format",
                      "unsupported RfbdTraceFormat");
}

std::string BuildManifestJson(const ProofBundleCreateOptions& options, const MonitorReport& report,
                              const Digest256& trace_merkle_root,
                              const Digest256& trace_payload_hash, const Digest256& spec_hash,
                              const Digest256& report_hash, std::string_view tla_sha256_hex,
                              std::string_view smt_sha256_hex) {
  std::string m;
  m.reserve(640U);
  m += "{\"bundle_format_version\":1,\"tool_version\":\"";
  m += JsonEscapeString(kToolVersion);
  m += "\",\"build_config\":\"";
  m += JsonEscapeString(options.build_config);
  m += "\",\"trace_format\":\"";
  m += (options.trace_format == RfbdTraceFormat::kRftb ? "rftb" : "rftf");
  m += "\",\"trace_id\":\"";
  m += Uint64ToDecimal(options.trace_id);
  m += "\",\"trace_event_count\":\"";
  m += Uint64ToDecimal(report.total_events);
  m += "\",\"trace_payload_sha256\":\"";
  m += DigestToHex(trace_payload_hash);
  m += "\",\"trace_merkle_root\":\"";
  m += DigestToHex(trace_merkle_root);
  m += "\",\"spec_id\":\"";
  m += JsonEscapeString(options.spec.spec_id);
  m += "\",\"spec_hash\":\"";
  m += DigestToHex(spec_hash);
  m += "\",\"report_sha256\":\"";
  m += DigestToHex(report_hash);
  m += "\",\"verdict\":\"";
  m += ToString(report.status);
  m += "\",\"first_violating_rule_id\":\"";
  m += JsonEscapeString(report.first_violating_rule_id);
  m += "\",\"first_violating_event_id\":\"";
  m += Uint64ToDecimal(report.first_violating_event_id);
  m += "\",\"saw_gap\":";
  m += (report.saw_gap ? "true" : "false");
  m += ",\"saw_truncation\":";
  m += (report.saw_truncation ? "true" : "false");
  m += ",\"causal_order_checked\":";
  m += (report.causal_order_checked ? "true" : "false");
  m += ",\"minimized\":";
  m += (options.minimized ? "true" : "false");
  m += ",\"original_merkle_root\":\"";
  if (options.original_merkle_root.has_value()) {
    m += DigestToHex(*options.original_merkle_root);
  }
  m += "\",\"tla_attached\":";
  m += (options.include_tla ? "true" : "false");
  m += ",\"tla_sha256\":\"";
  m += tla_sha256_hex;
  m += "\",\"smt_attached\":";
  m += (options.include_smt ? "true" : "false");
  m += ",\"smt_sha256\":\"";
  m += smt_sha256_hex;
  m += "\"}";
  return m;
}

}  // namespace

Verdict CreateProofBundleBytes(const ProofBundleCreateOptions& options,
                               std::vector<std::uint8_t>& out_bytes,
                               ProofBundleSummary& out_summary, Diagnostic& error) {
  out_bytes.clear();
  out_summary = ProofBundleSummary{};
  if (options.trace_bytes.size() > options.limits.max_chunk_payload_bytes) {
    return SetBundleErr(Verdict::kResourceExhaustion, error, "trace_too_large",
                        "trace payload exceeds max_chunk_payload_bytes");
  }

  std::vector<CpgEvent> events;
  Digest256 trace_root{};
  Verdict v = DecodeTracePayload(options.trace_format, options.trace_bytes, options.limits, events,
                                 trace_root, error);
  if (v != Verdict::kClean) {
    return v;
  }

  MonitorReport report;
  v = CheckTraceWithMonitor(events, options.spec, options.monitor_options, report, error);
  if (v != Verdict::kClean) {
    return v;
  }

  if (options.build_config.size() > 4096U) {
    return SetBundleErr(Verdict::kResourceExhaustion, error, "build_config_too_large",
                        "build_config exceeds 4096 bytes");
  }
  const std::string spec_json = SerializeMonitorSpecCanonicalJson(options.spec);
  if (spec_json.size() > options.limits.max_chunk_payload_bytes) {
    return SetBundleErr(Verdict::kResourceExhaustion, error, "spec_too_large",
                        "canonical monitor spec exceeds max_chunk_payload_bytes");
  }
  const Digest256 spec_hash = ComputeMonitorSpecHash(options.spec);
  const std::string report_json = SerializeMonitorReportCanonicalJson(report);
  if (report_json.size() > options.limits.max_chunk_payload_bytes) {
    return SetBundleErr(Verdict::kResourceExhaustion, error, "report_too_large",
                        "canonical monitor report exceeds max_chunk_payload_bytes");
  }
  const Digest256 report_hash = Sha256String(report_json);
  const Digest256 trace_payload_hash = Sha256(options.trace_bytes);

  std::string tla_combined;
  std::string tla_sha256_hex;
  if (options.include_tla) {
    TlaExportArtifacts tla;
    v = ExportTlaTrace(events, &options.spec, "BundleTraceSpec", tla, error);
    if (v != Verdict::kClean) {
      return v;
    }
    tla_combined += "=== trace.ndjson ===\n" + tla.ndjson_trace;
    tla_combined += "=== TraceSpec.tla ===\n" + tla.tla_module;
    tla_combined += "=== TraceSpec.cfg ===\n" + tla.tla_cfg;
    if (tla_combined.size() > options.limits.max_chunk_payload_bytes) {
      return SetBundleErr(Verdict::kResourceExhaustion, error, "tla_export_too_large",
                          "TLA+ export exceeds max_chunk_payload_bytes");
    }
    tla_sha256_hex = DigestToHex(Sha256String(tla_combined));
  }

  std::string smt_script;
  std::string smt_sha256_hex;
  if (options.include_smt) {
    SmtExportArtifact smt;
    v = ExportSmtLib2(events, options.spec, smt, error);
    if (v != Verdict::kClean) {
      return v;
    }
    smt_script = std::move(smt.smt2_script);
    if (smt_script.size() > options.limits.max_chunk_payload_bytes) {
      return SetBundleErr(Verdict::kResourceExhaustion, error, "smt_export_too_large",
                          "SMT-LIB2 export exceeds max_chunk_payload_bytes");
    }
    smt_sha256_hex = DigestToHex(Sha256String(smt_script));
  }

  const std::string manifest_json =
      BuildManifestJson(options, report, trace_root, trace_payload_hash, spec_hash, report_hash,
                        tla_sha256_hex, smt_sha256_hex);
  if (manifest_json.size() > options.limits.max_chunk_payload_bytes) {
    return SetBundleErr(Verdict::kResourceExhaustion, error, "manifest_too_large",
                        "bundle manifest exceeds max_chunk_payload_bytes");
  }
  const Digest256 manifest_hash = Sha256String(manifest_json);
  const Digest256 binding_hash =
      ComputeBindingHash(manifest_hash, trace_payload_hash, trace_root, spec_hash, report_hash);

  std::uint32_t feat = 0U;
  if (options.include_tla) {
    feat |= kRfbdOptHasTla;
  }
  if (options.include_smt) {
    feat |= kRfbdOptHasSmt;
  }
  if (options.minimized) {
    feat |= kRfbdOptMinimized;
  }

  std::uint8_t hdr[kRfbdHeaderBytes]{};
  std::memcpy(hdr, kRfbdMagic.data(), 4U);
  WriteLe16(hdr + 4U, kRfbdFormatMajor);
  WriteLe16(hdr + 6U, kRfbdFormatMinor);
  WriteLe16(hdr + 8U, kRfbdSchemaMajor);
  WriteLe16(hdr + 10U, kRfbdSchemaMinor);
  WriteLe16(hdr + 12U, static_cast<std::uint16_t>(kRfbdHeaderBytes));
  WriteLe16(hdr + 14U, kRftbChecksumCrc32c);
  WriteLe16(hdr + 16U, kRftfHashSha256);
  WriteLe16(hdr + 18U, 0U);
  WriteLe32(hdr + 20U, feat);
  hdr[24] = static_cast<std::uint8_t>(options.trace_format);
  hdr[25] = static_cast<std::uint8_t>(report.status);
  WriteLe64(hdr + 32U, options.trace_id);
  const std::uint32_t hcrc = CpgComputeCrc32c(std::span<const std::uint8_t>(hdr, 60U));
  WriteLe32(hdr + 60U, hcrc);

  out_bytes.insert(out_bytes.end(), hdr, hdr + kRfbdHeaderBytes);
  std::uint64_t chunk_count = 0ULL;

  auto to_span = [](std::string_view s) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
  };

  AppendChunk(static_cast<std::uint16_t>(RfbdChunkType::kManifest), 0U, 1U, to_span(manifest_json),
              out_bytes);
  ++chunk_count;
  AppendChunk(static_cast<std::uint16_t>(RfbdChunkType::kTracePayload), 0U, 1U, options.trace_bytes,
              out_bytes);
  ++chunk_count;
  AppendChunk(static_cast<std::uint16_t>(RfbdChunkType::kMonitorSpec), 0U, 1U, to_span(spec_json),
              out_bytes);
  ++chunk_count;
  AppendChunk(static_cast<std::uint16_t>(RfbdChunkType::kVerdictReport), 0U, 1U,
              to_span(report_json), out_bytes);
  ++chunk_count;

  if (options.include_tla) {
    AppendChunk(static_cast<std::uint16_t>(RfbdChunkType::kTlaExport), kRftbChunkFlagOptional, 1U,
                to_span(tla_combined), out_bytes);
    ++chunk_count;
  }

  if (options.include_smt) {
    AppendChunk(static_cast<std::uint16_t>(RfbdChunkType::kSmtExport), kRftbChunkFlagOptional, 1U,
                to_span(smt_script), out_bytes);
    ++chunk_count;
  }

  const std::uint64_t trailer_offset = static_cast<std::uint64_t>(out_bytes.size());
  std::array<std::uint8_t, kRfbdTrailerPayloadBytes> tp{};
  WriteLe64(tp.data() + 0U, chunk_count);
  std::memcpy(tp.data() + 8U, manifest_hash.data(), 32U);
  std::memcpy(tp.data() + 40U, trace_root.data(), 32U);
  std::memcpy(tp.data() + 72U, spec_hash.data(), 32U);
  std::memcpy(tp.data() + 104U, binding_hash.data(), 32U);
  WriteLe64(tp.data() + 136U, trailer_offset);
  std::memcpy(tp.data() + 144U, kRfbdEofMagic.data(), 4U);
  AppendChunk(static_cast<std::uint16_t>(RfbdChunkType::kEofTrailer), 0U, 0U, tp, out_bytes);

  if (out_bytes.size() > options.limits.max_bundle_bytes) {
    out_bytes.clear();
    return SetBundleErr(Verdict::kResourceExhaustion, error, "bundle_too_large",
                        "encoded .rfbundle exceeds max_bundle_bytes");
  }

  out_summary.trace_format = options.trace_format;
  out_summary.verdict = report.status;
  out_summary.trace_id = options.trace_id;
  out_summary.trace_event_count = report.total_events;
  out_summary.trace_merkle_root = trace_root;
  out_summary.spec_id = options.spec.spec_id;
  out_summary.spec_hash = spec_hash;
  out_summary.manifest_hash = manifest_hash;
  out_summary.binding_hash = binding_hash;
  out_summary.saw_gap = report.saw_gap;
  out_summary.saw_truncation = report.saw_truncation;
  out_summary.causal_order_checked = report.causal_order_checked;
  out_summary.minimized = options.minimized;
  out_summary.original_merkle_root_hex =
      options.original_merkle_root.has_value() ? DigestToHex(*options.original_merkle_root) : "";
  out_summary.has_tla = options.include_tla;
  out_summary.has_smt = options.include_smt;
  out_summary.monitor_rechecked = true;
  out_summary.first_violating_rule_id = report.first_violating_rule_id;
  out_summary.first_violating_event_id = report.first_violating_event_id;
  out_summary.manifest_json = manifest_json;
  out_summary.report_json = report_json;
  return Verdict::kClean;
}

Verdict VerifyProofBundleBytes(std::span<const std::uint8_t> bytes,
                               const ProofBundleVerifyOptions& options,
                               ProofBundleSummary& out_summary, Diagnostic& error) {
  out_summary = ProofBundleSummary{};
  if (bytes.size() > options.limits.max_bundle_bytes) {
    return SetBundleErr(Verdict::kResourceExhaustion, error, "bundle_too_large",
                        "bundle exceeds max_bundle_bytes");
  }
  if (bytes.size() < kRfbdHeaderBytes + kRfbdTrailerBytes) {
    return SetBundleErr(Verdict::kMalformedInput, error, "truncated_rfbd_header",
                        "bundle shorter than minimum header + EOF trailer");
  }
  if (std::memcmp(bytes.data(), kRfbdMagic.data(), 4U) != 0) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_magic",
                        "missing RFBD magic header");
  }
  const std::uint16_t format_major = ReadLe16(bytes.data() + 4U);
  const std::uint16_t format_minor = ReadLe16(bytes.data() + 6U);
  const std::uint16_t schema_major = ReadLe16(bytes.data() + 8U);
  const std::uint16_t header_len = ReadLe16(bytes.data() + 12U);
  const std::uint16_t checksum_algo = ReadLe16(bytes.data() + 14U);
  const std::uint16_t hash_algo = ReadLe16(bytes.data() + 16U);
  const std::uint16_t reserved0 = ReadLe16(bytes.data() + 18U);
  const std::uint32_t feature_flags = ReadLe32(bytes.data() + 20U);
  const std::uint8_t raw_fmt = bytes[24];
  const std::uint8_t raw_verdict = bytes[25];
  const std::uint64_t trace_id = ReadLe64(bytes.data() + 32U);

  if (format_major != kRfbdFormatMajor || schema_major != kRfbdSchemaMajor) {
    return SetBundleErr(Verdict::kMalformedInput, error, "unsupported_rfbd_version",
                        "unsupported RFBD format or schema major version");
  }
  if (format_minor == 0U && header_len != kRfbdHeaderBytes) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_header_len",
                        "RFBD v1.0 requires header_len == 64");
  }
  if (header_len < kRfbdHeaderBytes || header_len > bytes.size()) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_header_len",
                        "RFBD header_len out of bounds");
  }
  if (checksum_algo != kRftbChecksumCrc32c || hash_algo != kRftfHashSha256) {
    return SetBundleErr(Verdict::kMalformedInput, error, "unsupported_rfbd_algo",
                        "unsupported RFBD checksum or hash algorithm");
  }
  if (format_minor == 0U) {
    if (reserved0 != 0U || bytes[26] != 0U || bytes[27] != 0U ||
        ReadLe32(bytes.data() + 28U) != 0U) {
      return SetBundleErr(Verdict::kMalformedInput, error, "nonzero_rfbd_reserved",
                          "RFBD v1.0 reserved header bytes must be 0");
    }
    for (std::size_t i = 40U; i < 60U; ++i) {
      if (bytes[i] != 0U) {
        return SetBundleErr(Verdict::kMalformedInput, error, "nonzero_rfbd_reserved",
                            "RFBD v1.0 reserved header bytes must be 0");
      }
    }
  }
  if ((feature_flags & kRfbdMandatoryFeatureMask) != 0U) {
    return SetBundleErr(Verdict::kMalformedInput, error, "unknown_mandatory_feature",
                        "RFBD contains unknown mandatory feature flags");
  }
  if (raw_fmt != 1U && raw_fmt != 2U) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_trace_format",
                        "RFBD trace_format must be 1 (RFTB) or 2 (RFTF)");
  }
  if (raw_verdict > 2U) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_bundle_verdict",
                        "RFBD bundle_verdict must be 0, 1, or 2");
  }
  const std::uint32_t expected_hcrc = ReadLe32(bytes.data() + (header_len - 4U));
  const std::uint32_t actual_hcrc = CpgComputeCrc32c(bytes.subspan(0U, header_len - 4U));
  if (expected_hcrc != actual_hcrc) {
    return SetBundleErr(Verdict::kMalformedInput, error, "rfbd_header_crc_mismatch",
                        "RFBD header CRC32C verification failed");
  }

  std::span<const std::uint8_t> manifest_pay;
  std::span<const std::uint8_t> trace_pay;
  std::span<const std::uint8_t> spec_pay;
  std::span<const std::uint8_t> report_pay;
  std::span<const std::uint8_t> tla_pay;
  std::span<const std::uint8_t> smt_pay;
  bool seen_manifest = false;
  bool seen_trace = false;
  bool seen_spec = false;
  bool seen_report = false;
  bool seen_tla = false;
  bool seen_smt = false;
  bool seen_trailer = false;
  std::uint64_t chunks_seen = 0ULL;

  std::uint64_t t_chunks = 0ULL;
  Digest256 t_manifest_hash{};
  Digest256 t_trace_root{};
  Digest256 t_spec_hash{};
  Digest256 t_binding_hash{};

  std::size_t pos = header_len;
  while (pos < bytes.size()) {
    const std::uint64_t chunk_offset = static_cast<std::uint64_t>(pos);
    if (bytes.size() - pos < kRftbChunkHeaderBytes + kRftbChunkCrcBytes) {
      return SetBundleErr(Verdict::kMalformedInput, error, "truncated_rfbd_chunk",
                          "RFBD ended inside chunk framing");
    }
    const std::uint16_t ctype = ReadLe16(bytes.data() + pos + 0U);
    const std::uint16_t cflags = ReadLe16(bytes.data() + pos + 2U);
    const std::uint32_t plen = ReadLe32(bytes.data() + pos + 4U);
    const std::uint32_t rcount = ReadLe32(bytes.data() + pos + 8U);
    const std::uint32_t cres = ReadLe32(bytes.data() + pos + 12U);
    if (plen > options.limits.max_chunk_payload_bytes ||
        bytes.size() - pos - kRftbChunkHeaderBytes - kRftbChunkCrcBytes < plen) {
      return SetBundleErr(Verdict::kMalformedInput, error, "truncated_rfbd_payload",
                          "RFBD chunk payload truncated or exceeds limit");
    }
    const std::span<const std::uint8_t> ch_and_pay =
        bytes.subspan(pos, kRftbChunkHeaderBytes + plen);
    const std::uint32_t expected_crc = ReadLe32(bytes.data() + pos + kRftbChunkHeaderBytes + plen);
    if (CpgComputeCrc32c(ch_and_pay) != expected_crc) {
      return SetBundleErr(Verdict::kMalformedInput, error, "rfbd_chunk_crc_mismatch",
                          "RFBD chunk CRC32C verification failed");
    }
    const std::span<const std::uint8_t> payload = bytes.subspan(pos + kRftbChunkHeaderBytes, plen);
    pos += kRftbChunkHeaderBytes + plen + kRftbChunkCrcBytes;

    if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kEofTrailer)) {
      if (cflags != 0U || plen != kRfbdTrailerPayloadBytes || rcount != 0U || cres != 0U) {
        return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_trailer",
                            "invalid RFBD EOF trailer framing");
      }
      t_chunks = ReadLe64(payload.data() + 0U);
      std::memcpy(t_manifest_hash.data(), payload.data() + 8U, 32U);
      std::memcpy(t_trace_root.data(), payload.data() + 40U, 32U);
      std::memcpy(t_spec_hash.data(), payload.data() + 72U, 32U);
      std::memcpy(t_binding_hash.data(), payload.data() + 104U, 32U);
      const std::uint64_t t_off = ReadLe64(payload.data() + 136U);
      if (std::memcmp(payload.data() + 144U, kRfbdEofMagic.data(), 4U) != 0) {
        return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_eof_magic",
                            "missing RFBE magic in EOF trailer");
      }
      if (t_chunks != chunks_seen || t_off != chunk_offset) {
        return SetBundleErr(Verdict::kMalformedInput, error, "rfbd_trailer_mismatch",
                            "RFBD trailer chunk count or offset mismatch");
      }
      seen_trailer = true;
      if (pos != bytes.size()) {
        return SetBundleErr(Verdict::kMalformedInput, error, "trailing_bytes_after_rfbd_trailer",
                            "unexpected trailing bytes after RFBD EOF trailer");
      }
      break;
    }

    if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kManifest)) {
      if (seen_manifest || cflags != 0U || cres != 0U || rcount != 1U) {
        return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_chunk",
                            "duplicate or malformed kManifest chunk");
      }
      seen_manifest = true;
      manifest_pay = payload;
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kTracePayload)) {
      if (seen_trace || cflags != 0U || cres != 0U || rcount != 1U) {
        return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_chunk",
                            "duplicate or malformed kTracePayload chunk");
      }
      seen_trace = true;
      trace_pay = payload;
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kMonitorSpec)) {
      if (seen_spec || cflags != 0U || cres != 0U || rcount != 1U) {
        return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_chunk",
                            "duplicate or malformed kMonitorSpec chunk");
      }
      seen_spec = true;
      spec_pay = payload;
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kVerdictReport)) {
      if (seen_report || cflags != 0U || cres != 0U || rcount != 1U) {
        return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_chunk",
                            "duplicate or malformed kVerdictReport chunk");
      }
      seen_report = true;
      report_pay = payload;
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kTlaExport)) {
      if (seen_tla || cflags != kRftbChunkFlagOptional || cres != 0U || rcount != 1U) {
        return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_chunk",
                            "duplicate or malformed kTlaExport chunk");
      }
      seen_tla = true;
      tla_pay = payload;
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kSmtExport)) {
      if (seen_smt || cflags != kRftbChunkFlagOptional || cres != 0U || rcount != 1U) {
        return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_chunk",
                            "duplicate or malformed kSmtExport chunk");
      }
      seen_smt = true;
      smt_pay = payload;
    } else if ((cflags & kRftbChunkFlagOptional) == 0U) {
      return SetBundleErr(Verdict::kMalformedInput, error, "unknown_mandatory_chunk",
                          "unknown mandatory RFBD chunk type");
    }
    ++chunks_seen;
  }

  if (!seen_trailer || !seen_manifest || !seen_trace || !seen_spec || !seen_report) {
    return SetBundleErr(Verdict::kMalformedInput, error, "missing_rfbd_chunk",
                        "RFBD archive missing required chunk or EOF trailer");
  }
  if (((feature_flags & kRfbdOptHasTla) != 0U) != seen_tla ||
      ((feature_flags & kRfbdOptHasSmt) != 0U) != seen_smt) {
    return SetBundleErr(Verdict::kMalformedInput, error, "rfbd_feature_flag_mismatch",
                        "RFBD optional feature flags do not match present chunks");
  }

  // Parse manifest, spec, and report JSON strictly.
  const std::string_view manifest_sv(reinterpret_cast<const char*>(manifest_pay.data()),
                                     manifest_pay.size());
  const std::string_view spec_sv(reinterpret_cast<const char*>(spec_pay.data()), spec_pay.size());
  const std::string_view report_sv(reinterpret_cast<const char*>(report_pay.data()),
                                   report_pay.size());

  Limits jlim;
  jlim.max_file_bytes = options.limits.max_chunk_payload_bytes;
  jlim.max_line_bytes = options.limits.max_chunk_payload_bytes;
  jlim.max_nesting_depth = 32U;
  jlim.max_object_keys = 64U;
  jlim.max_string_bytes = 4096U;
  const JsonParseResult mp = ParseStrictJson(manifest_sv, jlim);
  if (mp.verdict != Verdict::kClean || !mp.value.has_value() || !mp.value->IsObject()) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                        "RFBD manifest JSON invalid");
  }
  const JsonValue& man = *mp.value;
  auto get_str = [&](std::string_view k, std::string& dst) -> bool {
    const JsonValue* v = man.Find(k);
    if (v == nullptr || !v->IsString()) {
      return false;
    }
    dst = v->AsString();
    return true;
  };
  const JsonValue* m_ver_v = man.Find("bundle_format_version");
  if (m_ver_v == nullptr || !m_ver_v->IsNumber() || !m_ver_v->AsNumber().is_integer ||
      !m_ver_v->AsNumber().uint_val.has_value() || *m_ver_v->AsNumber().uint_val != 1ULL) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                        "RFBD manifest bundle_format_version must be integer 1");
  }
  std::string m_trace_fmt_str;
  std::string m_trace_id_str;
  std::string m_trace_ev_cnt_str;
  std::string m_orig_root_hex;
  std::string m_tla_sha_hex;
  std::string m_smt_sha_hex;
  std::string m_spec_hash_hex;
  std::string m_trace_root_hex;
  std::string m_trace_pay_hex;
  std::string m_report_hash_hex;
  std::string m_verdict_str;
  std::string m_spec_id;
  std::string m_viol_rule;
  std::string m_viol_eid_str;
  if (!get_str("trace_format", m_trace_fmt_str) || !get_str("trace_id", m_trace_id_str) ||
      !get_str("trace_event_count", m_trace_ev_cnt_str) ||
      !get_str("original_merkle_root", m_orig_root_hex) || !get_str("tla_sha256", m_tla_sha_hex) ||
      !get_str("smt_sha256", m_smt_sha_hex) || !get_str("spec_hash", m_spec_hash_hex) ||
      !get_str("trace_merkle_root", m_trace_root_hex) ||
      !get_str("trace_payload_sha256", m_trace_pay_hex) ||
      !get_str("report_sha256", m_report_hash_hex) || !get_str("verdict", m_verdict_str) ||
      !get_str("spec_id", m_spec_id) || !get_str("first_violating_rule_id", m_viol_rule) ||
      !get_str("first_violating_event_id", m_viol_eid_str)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                        "RFBD manifest missing required string field");
  }
  const auto m_trace_id = ParseUint64Canonical(m_trace_id_str);
  const auto m_trace_ev_cnt = ParseUint64Canonical(m_trace_ev_cnt_str);
  const auto parsed_eid = ParseUint64Canonical(m_viol_eid_str);
  if (!m_trace_id.has_value() || !m_trace_ev_cnt.has_value() || !parsed_eid.has_value()) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                        "RFBD manifest contains invalid canonical uint64 field");
  }
  if (!m_orig_root_hex.empty()) {
    Digest256 orig_d{};
    if (!HexToDigest(m_orig_root_hex, orig_d)) {
      return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                          "RFBD manifest original_merkle_root must be empty or 64-char hex");
    }
  }
  Digest256 m_spec_hash{};
  Digest256 m_trace_root{};
  Digest256 m_trace_pay_hash{};
  Digest256 m_report_hash{};
  if (!HexToDigest(m_spec_hash_hex, m_spec_hash) || !HexToDigest(m_trace_root_hex, m_trace_root) ||
      !HexToDigest(m_trace_pay_hex, m_trace_pay_hash) ||
      !HexToDigest(m_report_hash_hex, m_report_hash)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                        "RFBD manifest contains invalid SHA-256 hex digest");
  }
  const JsonValue* m_gap_v = man.Find("saw_gap");
  const JsonValue* m_trunc_v = man.Find("saw_truncation");
  const JsonValue* m_co_v = man.Find("causal_order_checked");
  const JsonValue* m_min_v = man.Find("minimized");
  const JsonValue* m_tla_att_v = man.Find("tla_attached");
  const JsonValue* m_smt_att_v = man.Find("smt_attached");
  if (m_gap_v == nullptr || !m_gap_v->IsBool() || m_trunc_v == nullptr || !m_trunc_v->IsBool() ||
      m_co_v == nullptr || !m_co_v->IsBool() || m_min_v == nullptr || !m_min_v->IsBool() ||
      m_tla_att_v == nullptr || !m_tla_att_v->IsBool() || m_smt_att_v == nullptr ||
      !m_smt_att_v->IsBool()) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                        "RFBD manifest missing required boolean field");
  }
  if (m_tla_att_v->AsBool() != seen_tla || m_smt_att_v->AsBool() != seen_smt) {
    return SetBundleErr(Verdict::kMalformedInput, error, "rfbd_feature_flag_mismatch",
                        "RFBD manifest attachment booleans do not match present chunks");
  }
  if (seen_tla) {
    Digest256 exp_tla{};
    if (!HexToDigest(m_tla_sha_hex, exp_tla) || !DigestEqual(Sha256(tla_pay), exp_tla)) {
      return SetBundleErr(Verdict::kMalformedInput, error, "tla_export_hash_mismatch",
                          "RFBD attached TLA+ export SHA-256 mismatch");
    }
  } else if (!m_tla_sha_hex.empty()) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                        "RFBD manifest tla_sha256 must be empty when TLA+ export is absent");
  }
  if (seen_smt) {
    Digest256 exp_smt{};
    if (!HexToDigest(m_smt_sha_hex, exp_smt) || !DigestEqual(Sha256(smt_pay), exp_smt)) {
      return SetBundleErr(Verdict::kMalformedInput, error, "smt_export_hash_mismatch",
                          "RFBD attached SMT-LIB2 export SHA-256 mismatch");
    }
  } else if (!m_smt_sha_hex.empty()) {
    return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_manifest",
                        "RFBD manifest smt_sha256 must be empty when SMT-LIB2 export is absent");
  }

  // Verify raw payload SHA-256 digests and binding hash.
  const Digest256 actual_manifest_hash = Sha256(manifest_pay);
  const Digest256 actual_trace_pay_hash = Sha256(trace_pay);
  const Digest256 actual_report_hash = Sha256(report_pay);
  if (!DigestEqual(actual_manifest_hash, t_manifest_hash)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "manifest_hash_mismatch",
                        "RFBD manifest digest does not match EOF trailer");
  }
  if (!DigestEqual(actual_trace_pay_hash, m_trace_pay_hash)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "trace_payload_hash_mismatch",
                        "RFBD embedded trace payload SHA-256 mismatch");
  }
  if (!DigestEqual(actual_report_hash, m_report_hash)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "report_hash_mismatch",
                        "RFBD embedded verdict report SHA-256 mismatch");
  }

  // Parse embedded spec and verify domain-0x07 spec_hash.
  MonitorSpec spec;
  Verdict v = ParseMonitorSpecJson(spec_sv, spec, error, options.limits.monitor_limits);
  if (v != Verdict::kClean) {
    return v;
  }
  const Digest256 actual_spec_hash = ComputeMonitorSpecHash(spec);
  if (!DigestEqual(actual_spec_hash, m_spec_hash) || !DigestEqual(actual_spec_hash, t_spec_hash)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "spec_hash_mismatch",
                        "RFBD embedded monitor spec hash mismatch");
  }
  if (options.expected_spec_hash.has_value() &&
      !DigestEqual(actual_spec_hash, *options.expected_spec_hash)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "spec_hash_mismatch",
                        "RFBD spec hash does not match pinned expected spec hash");
  }

  // Re-decode embedded trace and verify RFC 6962 Merkle root.
  const RfbdTraceFormat fmt = static_cast<RfbdTraceFormat>(raw_fmt);
  std::vector<CpgEvent> events;
  Digest256 actual_trace_root{};
  v = DecodeTracePayload(fmt, trace_pay, options.limits, events, actual_trace_root, error);
  if (v != Verdict::kClean) {
    return v;
  }
  if (!DigestEqual(actual_trace_root, m_trace_root) ||
      !DigestEqual(actual_trace_root, t_trace_root)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "trace_merkle_mismatch",
                        "RFBD embedded trace Merkle root mismatch");
  }
  if (options.expected_trace_root.has_value() &&
      !DigestEqual(actual_trace_root, *options.expected_trace_root)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "trace_merkle_mismatch",
                        "RFBD trace Merkle root does not match pinned expected root");
  }

  const Digest256 actual_binding =
      ComputeBindingHash(actual_manifest_hash, actual_trace_pay_hash, actual_trace_root,
                         actual_spec_hash, actual_report_hash);
  if (!DigestEqual(actual_binding, t_binding_hash)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "bundle_binding_mismatch",
                        "RFBD EOF trailer binding digest mismatch");
  }

  if (((feature_flags & kRfbdOptMinimized) != 0U) != m_min_v->AsBool()) {
    return SetBundleErr(Verdict::kMalformedInput, error, "rfbd_feature_flag_mismatch",
                        "RFBD minimized flag does not match manifest");
  }
  const MonitorStatus header_verdict = static_cast<MonitorStatus>(raw_verdict);
  if (m_verdict_str != ToString(header_verdict)) {
    return SetBundleErr(Verdict::kMalformedInput, error, "verdict_mismatch",
                        "RFBD header verdict does not match manifest verdict");
  }

  if (m_spec_id != spec.spec_id) {
    return SetBundleErr(Verdict::kMalformedInput, error, "manifest_field_mismatch",
                        "RFBD manifest spec_id does not match embedded monitor spec");
  }
  const std::string_view expected_fmt_str = (fmt == RfbdTraceFormat::kRftb) ? "rftb" : "rftf";
  if (m_trace_fmt_str != expected_fmt_str || *m_trace_id != trace_id ||
      *m_trace_ev_cnt != static_cast<std::uint64_t>(events.size())) {
    return SetBundleErr(Verdict::kMalformedInput, error, "manifest_field_mismatch",
                        "RFBD manifest trace metadata does not match header or decoded trace");
  }
  if (options.require_causal_order_checked && !m_co_v->AsBool()) {
    return SetBundleErr(Verdict::kMalformedInput, error, "causal_order_not_checked",
                        "RFBD bundle was created without enforce_causal_order enabled");
  }

  // Independently re-execute MonitorEngine to defeat verdict forgery.
  if (options.recheck_monitor) {
    MonitorOptions mopts;
    mopts.enforce_causal_order = m_co_v->AsBool();
    mopts.limits = options.limits.monitor_limits;
    MonitorReport fresh_report;
    v = CheckTraceWithMonitor(events, spec, mopts, fresh_report, error);
    if (v != Verdict::kClean) {
      return v;
    }
    const std::string fresh_report_json = SerializeMonitorReportCanonicalJson(fresh_report);
    if (fresh_report.status != header_verdict ||
        fresh_report.first_violating_rule_id != m_viol_rule ||
        Uint64ToDecimal(fresh_report.first_violating_event_id) != m_viol_eid_str ||
        fresh_report.saw_gap != m_gap_v->AsBool() ||
        fresh_report.saw_truncation != m_trunc_v->AsBool() || fresh_report_json != report_sv) {
      return SetBundleErr(Verdict::kMalformedInput, error, "verdict_forgery_detected",
                          "recomputed monitor verdict does not match embedded bundle report");
    }
  } else {
    // Even with recheck_monitor=false, strictly parse report JSON and cross-check manifest fields.
    Limits rlim;
    rlim.max_file_bytes = options.limits.max_chunk_payload_bytes;
    rlim.max_line_bytes = options.limits.max_chunk_payload_bytes;
    rlim.max_nesting_depth = 16U;
    rlim.max_object_keys = 64U;
    rlim.max_string_bytes = 4096U;
    const JsonParseResult rp = ParseStrictJson(report_sv, rlim);
    if (rp.verdict != Verdict::kClean || !rp.value.has_value() || !rp.value->IsObject()) {
      return SetBundleErr(Verdict::kMalformedInput, error, "invalid_rfbd_report",
                          "RFBD embedded verdict report JSON is invalid");
    }
    const JsonValue& rep = *rp.value;
    auto req_str = [&](std::string_view k, std::string_view expected) -> bool {
      const JsonValue* fv = rep.Find(k);
      return fv != nullptr && fv->IsString() && fv->AsString() == expected;
    };
    auto req_bool = [&](std::string_view k, bool expected) -> bool {
      const JsonValue* fv = rep.Find(k);
      return fv != nullptr && fv->IsBool() && fv->AsBool() == expected;
    };
    if (!req_str("spec_id", m_spec_id) || !req_str("spec_hash", m_spec_hash_hex) ||
        !req_str("status", m_verdict_str) || !req_str("first_violating_rule_id", m_viol_rule) ||
        !req_str("first_violating_event_id", m_viol_eid_str) ||
        !req_str("total_events", m_trace_ev_cnt_str) || !req_bool("saw_gap", m_gap_v->AsBool()) ||
        !req_bool("saw_truncation", m_trunc_v->AsBool()) ||
        !req_bool("causal_order_checked", m_co_v->AsBool())) {
      return SetBundleErr(Verdict::kMalformedInput, error, "manifest_report_mismatch",
                          "RFBD embedded report does not match manifest metadata");
    }
  }

  out_summary.trace_format = fmt;
  out_summary.verdict = header_verdict;
  out_summary.trace_id = trace_id;
  out_summary.trace_event_count = static_cast<std::uint64_t>(events.size());
  out_summary.trace_merkle_root = actual_trace_root;
  out_summary.spec_id = m_spec_id;
  out_summary.spec_hash = actual_spec_hash;
  out_summary.manifest_hash = actual_manifest_hash;
  out_summary.binding_hash = actual_binding;
  out_summary.saw_gap = m_gap_v->AsBool();
  out_summary.saw_truncation = m_trunc_v->AsBool();
  out_summary.causal_order_checked = m_co_v->AsBool();
  out_summary.minimized = m_min_v->AsBool();
  out_summary.original_merkle_root_hex = m_orig_root_hex;
  out_summary.has_tla = seen_tla;
  out_summary.has_smt = seen_smt;
  out_summary.monitor_rechecked = options.recheck_monitor;
  out_summary.first_violating_rule_id = m_viol_rule;
  out_summary.first_violating_event_id = *parsed_eid;
  out_summary.manifest_json = std::string(manifest_sv);
  out_summary.report_json = std::string(report_sv);
  return Verdict::kClean;
}

Verdict WriteProofBundleFile(const std::filesystem::path& path,
                             std::span<const std::uint8_t> bundle_bytes, bool force_overwrite,
                             Diagnostic& error) {
  return WriteBytesFileSafe(path, bundle_bytes, force_overwrite, error);
}

Verdict ReadAndVerifyProofBundleFile(const std::filesystem::path& path,
                                     const ProofBundleVerifyOptions& options,
                                     ProofBundleSummary& out_summary, Diagnostic& error) {
  std::vector<std::uint8_t> buf;
  const Verdict rv = ReadRegularFileSafe(path, options.limits.max_bundle_bytes, buf, error);
  if (rv != Verdict::kClean) {
    return rv;
  }
  return VerifyProofBundleBytes(buf, options, out_summary, error);
}

}  // namespace replayfold
