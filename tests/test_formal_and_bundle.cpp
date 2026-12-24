#include "test_harness.hpp"

#include "replayfold/causal_reduce.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/formal_export.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/proof_bundle.hpp"
#include "safe_io.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::ActorId;
using replayfold::CausalIndexPredicate;
using replayfold::CausalPredicateResult;
using replayfold::CausalReduceOptions;
using replayfold::CausalReduceResult;
using replayfold::CheckTraceWithMonitor;
using replayfold::ClockTag;
using replayfold::ComputeMonitorSpecHash;
using replayfold::CpgComputeCrc32c;
using replayfold::CpgEvent;
using replayfold::CpgEventKind;
using replayfold::CpgStreamWriter;
using replayfold::CpgWriterOptions;
using replayfold::CreateProofBundleBytes;
using replayfold::Diagnostic;
using replayfold::Digest256;
using replayfold::DigestEqual;
using replayfold::DigestToHex;
using replayfold::EventId;
using replayfold::ExportSmtLib2;
using replayfold::ExportTlaTrace;
using replayfold::FoldedTrace;
using replayfold::FoldMode;
using replayfold::FoldOptions;
using replayfold::kDomainProofBundle;
using replayfold::kRfbdHeaderBytes;
using replayfold::kRfbdTrailerBytes;
using replayfold::MerkleTree;
using replayfold::MonitorOptions;
using replayfold::MonitorReport;
using replayfold::MonitorSpec;
using replayfold::MonitorStatus;
using replayfold::ParseMonitorSpecJson;
using replayfold::ProofBundleCreateOptions;
using replayfold::ProofBundleSummary;
using replayfold::ProofBundleVerifyOptions;
using replayfold::ReadAndVerifyProofBundleFile;
using replayfold::ReadRegularFileSafe;
using replayfold::ReduceCausalTraceIndices;
using replayfold::RfbdChunkType;
using replayfold::RfbdTraceFormat;
using replayfold::Sha256;
using replayfold::Sha256Hasher;
using replayfold::SmtExportArtifact;
using replayfold::TlaExportArtifacts;
using replayfold::ToString;
using replayfold::Verdict;
using replayfold::VerifyProofBundleBytes;
using replayfold::WriteBytesFileSafe;
using replayfold::WriteProofBundleFile;
using replayfold::WriteTlaExportDirectory;

std::vector<std::uint8_t> ToBytes(std::string_view s) {
  return std::vector<std::uint8_t>(s.begin(), s.end());
}

void WriteLe16(std::vector<std::uint8_t>& b, std::size_t off, std::uint16_t v) {
  b[off] = static_cast<std::uint8_t>(v & 0xFFU);
  b[off + 1U] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
}

void WriteLe32(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) {
  for (std::size_t i = 0U; i < 4U; ++i) {
    b[off + i] = static_cast<std::uint8_t>((v >> (i * 8U)) & 0xFFU);
  }
}

std::uint16_t ReadLe16(const std::vector<std::uint8_t>& b, std::size_t off) {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(b[off]) |
                                    (static_cast<std::uint16_t>(b[off + 1U]) << 8U));
}

std::uint32_t ReadLe32(const std::vector<std::uint8_t>& b, std::size_t off) {
  std::uint32_t v = 0U;
  for (std::size_t i = 0U; i < 4U; ++i) {
    v |= (static_cast<std::uint32_t>(b[off + i]) << (i * 8U));
  }
  return v;
}

void RecomputeChunkCrc(std::vector<std::uint8_t>& b, std::size_t start, std::size_t total) {
  const std::uint32_t crc =
      CpgComputeCrc32c(std::span<const std::uint8_t>(b.data() + start, total - 4U));
  WriteLe32(b, start + total - 4U, crc);
}

CpgEvent MakeEv(EventId id, ActorId actor, std::uint64_t seq, std::string_view op,
                std::string_view state = "", std::string_view input = "",
                std::string_view output = "", std::vector<EventId> deps = {}) {
  CpgEvent ev;
  ev.event_id = id;
  ev.actor_id = actor;
  ev.seq_in_actor = seq;
  ev.kind = CpgEventKind::kOp;
  if (!state.empty()) {
    ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
    ev.state_snapshot_bytes = ToBytes(state);
  }
  ev.clock_tag = ClockTag::kNone;
  ev.op_descriptor = std::string(op);
  ev.input_bytes = ToBytes(input);
  ev.output_bytes = ToBytes(output);
  ev.causal_deps = std::move(deps);
  return ev;
}

std::vector<std::uint8_t> EncodeRftb(std::span<const CpgEvent> events, std::uint64_t trace_id) {
  std::vector<std::uint8_t> out;
  CpgWriterOptions wopts;
  wopts.header.trace_id = trace_id;
  CpgStreamWriter w;
  Diagnostic err;
  CHECK_EQ(static_cast<int>(w.OpenCallback(
               [&](std::span<const std::uint8_t> chunk, Diagnostic&) {
                 out.insert(out.end(), chunk.begin(), chunk.end());
                 return Verdict::kClean;
               },
               nullptr, wopts, err)),
           static_cast<int>(Verdict::kClean));
  for (const auto& ev : events) {
    CHECK_EQ(static_cast<int>(w.WriteEvent(ev, err)), static_cast<int>(Verdict::kClean));
  }
  CHECK_EQ(static_cast<int>(w.Finalize(false, err)), static_cast<int>(Verdict::kClean));
  return out;
}

MonitorSpec LoadQueueSpec() {
  const std::filesystem::path p = std::filesystem::path(REPLAYFOLD_SOURCE_DIR) / "examples" /
                                  "bounded_queue_case" / "bounded_queue_spec.json";
  std::ifstream ifs(p, std::ios::binary);
  CHECK_TRUE(ifs.is_open());
  std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  MonitorSpec spec;
  Diagnostic err;
  CHECK_EQ(static_cast<int>(ParseMonitorSpecJson(content, spec, err)),
           static_cast<int>(Verdict::kClean));
  return spec;
}

void TestFormalExportersInt64MinAndEscaping() {
  MonitorSpec spec;
  Diagnostic err;
  CHECK_EQ(
      static_cast<int>(ParseMonitorSpecJson(
          R"({"spec_version":1,"spec_id":"smt_edge","rules":[{"id":"r","kind":"state_invariant","expr":{"op":"ge","args":[{"op":"field","scope":"state","key":"val-1"},{"op":"int","value":-9223372036854775808}]}}]})",
          spec, err)),
      static_cast<int>(Verdict::kClean));
  std::vector<CpgEvent> events = {
      MakeEv(1U, 1U, 1U, "op\"quoted", R"({"val-1":-9223372036854775808})"),
      MakeEv(2U, 2U, 1U, "next", R"({"val-1":-5})", "", "", {1U}),
  };

  TlaExportArtifacts tla;
  CHECK_EQ(static_cast<int>(ExportTlaTrace(events, &spec, "Edge-Mod", tla, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_TRUE(tla.tla_module.find("---- MODULE Edge_Mod ----") != std::string::npos);
  CHECK_TRUE(tla.tla_module.find("op\\\"quoted") != std::string::npos);
  CHECK_TRUE(tla.ndjson_trace.find("\"event_id\":\"1\"") != std::string::npos);
  CHECK_TRUE(tla.tla_cfg.find("SPECIFICATION Spec") != std::string::npos);

  SmtExportArtifact smt;
  CHECK_EQ(static_cast<int>(ExportSmtLib2(events, spec, smt, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_TRUE(smt.smt2_script.find("(set-logic QF_LIA)") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("(- 9223372036854775808)") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("(push 1)") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("(< pos_0 pos_1)") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("(pop 1)") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("(check-sat)") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("\n(get-model)\n") == std::string::npos);
}

void TestFormalExportAuditRegressions() {
  Diagnostic err;
  // H8: newline injection in spec_id sanitized in both TLA+ and SMT-LIB2 comments.
  MonitorSpec inj_spec;
  CHECK_EQ(
      static_cast<int>(ParseMonitorSpecJson(
          R"({"spec_version":1,"spec_id":"bad\n(assert false)\nend","rules":[{"id":"r_meta","kind":"always","expr":{"op":"eq","args":[{"op":"field","scope":"meta","key":"op"},{"op":"string","value":"x"}]}},{"id":"r_cons","kind":"conservation","scope":"input","lhs_keys":["a"],"rhs_keys":["b"],"constant":0,"require_all_keys":true}]})",
          inj_spec, err)),
      static_cast<int>(Verdict::kClean));

  // H6 + M3: truncation clears TLA+ state vars & sets saw_trunc; pretty JSON becomes single-line
  // NDJSON; mixed-type state key gets distinct _i/_b SMT vars; truncation disjuncted into SMT.
  CpgEvent e0 = MakeEv(1U, 1U, 1U, "e0", "{\n  \"k\": 7\n}", R"({"a":1})");
  CpgEvent e1 = MakeEv(2U, 1U, 2U, "e1", R"({"k":true})", "", "", {1U});
  CpgEvent e2 = MakeEv(3U, 1U, 3U, "e2", "", "", "", {2U});
  e2.event_flags = replayfold::kCpgFlagHasStateSnapshot | replayfold::kCpgFlagSnapshotTruncated;
  std::vector<CpgEvent> evs = {e0, e1, e2};

  TlaExportArtifacts tla;
  CHECK_EQ(static_cast<int>(ExportTlaTrace(evs, &inj_spec, "_ReservedMod", tla, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_TRUE(tla.tla_module.find("---- MODULE v__ReservedMod ----") != std::string::npos);
  CHECK_TRUE(tla.tla_module.find("saw_trunc") != std::string::npos);
  CHECK_TRUE(tla.tla_module.find("NoTruncationCertified") != std::string::npos);
  CHECK_TRUE(tla.tla_module.find("\n(assert false)") == std::string::npos);
  CHECK_TRUE(tla.tla_module.find("sv_k' = \"__unset__\"") != std::string::npos);
  std::size_t nl_count = 0U;
  for (const char ch : tla.ndjson_trace) {
    if (ch == '\n') {
      ++nl_count;
    }
  }
  CHECK_EQ(nl_count, std::size_t{3});

  // Also verify cyclic DAG constraints remain inside (push 1) ... (pop 1).
  SmtExportArtifact smt;
  CHECK_EQ(static_cast<int>(ExportSmtLib2(evs, inj_spec, smt, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_TRUE(smt.smt2_script.find("; spec_id: bad (assert false) end\n") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("s_0_k_i Int") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("s_1_k_b Bool") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("; skipped_rule: r_meta") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("  is_trunc_2\n") != std::string::npos);
  CHECK_TRUE(smt.smt2_script.find("(and (not is_trunc_0) true)") != std::string::npos);

  // M7 + safe_io edge cases: no-clobber, file-as-dir, directory read, missing file, non-ASCII
  // UTF-8 filename round-trip.
  replayfold::test::ScopedTempDir tmp("replayfold_safe_io_tla");
  CHECK_EQ(static_cast<int>(WriteTlaExportDirectory(tla, tmp.path() / "out", false, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(static_cast<int>(WriteTlaExportDirectory(tla, tmp.path() / "out", false, err)),
           static_cast<int>(Verdict::kMalformedInput));
  CHECK_EQ(err.code, std::string("output_exists"));
  CHECK_EQ(static_cast<int>(
               WriteTlaExportDirectory(tla, tmp.path() / "out" / "trace.ndjson", false, err)),
           static_cast<int>(Verdict::kMalformedInput));
  std::vector<std::uint8_t> read_buf;
  CHECK_EQ(static_cast<int>(ReadRegularFileSafe(tmp.path() / "out", 4096U, read_buf, err)),
           static_cast<int>(Verdict::kMalformedInput));
  CHECK_EQ(err.code, std::string("not_regular_file"));
  CHECK_EQ(static_cast<int>(ReadRegularFileSafe(tmp.path() / "missing.bin", 4096U, read_buf, err)),
           static_cast<int>(Verdict::kMalformedInput));
  CHECK_EQ(err.code, std::string("file_not_found"));
  const std::filesystem::path utf8_file =
      tmp.path() / std::filesystem::path(std::u8string(u8"proof_\u00e4\u00f6\u00fc.bin"));
  const std::vector<std::uint8_t> sample = {1U, 2U, 3U, 4U};
  CHECK_EQ(static_cast<int>(WriteBytesFileSafe(utf8_file, sample, false, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(static_cast<int>(WriteBytesFileSafe(utf8_file, sample, false, err)),
           static_cast<int>(Verdict::kMalformedInput));
  CHECK_EQ(err.code, std::string("output_exists"));
  CHECK_EQ(static_cast<int>(WriteBytesFileSafe(utf8_file, sample, true, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(static_cast<int>(ReadRegularFileSafe(utf8_file, 4096U, read_buf, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(read_buf.size(), sample.size());
}

void TestProofBundleRoundTripAndTamperRejection() {
  replayfold::test::ScopedTempDir tmp("replayfold_bundle_test");
  const MonitorSpec spec = LoadQueueSpec();
  std::vector<CpgEvent> ok = {
      MakeEv(1U, 1U, 1U, "enqueue", R"({"size":1,"cap":4,"enqueued":1,"dequeued":0})",
             R"({"item":"job1"})"),
      MakeEv(2U, 2U, 1U, "dequeue", R"({"size":0,"cap":4,"enqueued":1,"dequeued":1})", "",
             R"({"item":"job1"})", {1U}),
  };
  const std::vector<std::uint8_t> rftb = EncodeRftb(ok, 777ULL);

  // RFTB bundle with TLA+ and SMT attachments.
  ProofBundleCreateOptions copts;
  copts.trace_format = RfbdTraceFormat::kRftb;
  copts.trace_bytes = rftb;
  copts.spec = spec;
  copts.trace_id = 777ULL;
  copts.include_tla = true;
  copts.include_smt = true;
  copts.monitor_options.enforce_causal_order = true;

  std::vector<std::uint8_t> bundle;
  ProofBundleSummary csum;
  Diagnostic err;
  CHECK_EQ(static_cast<int>(CreateProofBundleBytes(copts, bundle, csum, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(std::string(ToString(csum.verdict)), std::string("satisfied"));
  CHECK_TRUE(csum.has_tla);
  CHECK_TRUE(csum.has_smt);

  const std::filesystem::path bpath = tmp.path() / "ok.rfbundle";
  CHECK_EQ(static_cast<int>(WriteProofBundleFile(bpath, bundle, false, err)),
           static_cast<int>(Verdict::kClean));
  // No-clobber without force.
  CHECK_NE(static_cast<int>(WriteProofBundleFile(bpath, bundle, false, err)),
           static_cast<int>(Verdict::kClean));

  ProofBundleVerifyOptions vopts;
  vopts.expected_spec_hash = csum.spec_hash;
  vopts.expected_trace_root = csum.trace_merkle_root;
  ProofBundleSummary vsum;
  CHECK_EQ(static_cast<int>(ReadAndVerifyProofBundleFile(bpath, vopts, vsum, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_TRUE(vsum.monitor_rechecked);
  CHECK_TRUE(DigestEqual(vsum.binding_hash, csum.binding_hash));

  // Pinning mismatch rejected.
  {
    ProofBundleVerifyOptions bad_pin = vopts;
    (*bad_pin.expected_spec_hash)[0] ^= 0x01U;
    CHECK_NE(static_cast<int>(VerifyProofBundleBytes(bundle, bad_pin, vsum, err)),
             static_cast<int>(Verdict::kClean));
    CHECK_EQ(err.code, std::string("spec_hash_mismatch"));
  }
  {
    ProofBundleVerifyOptions bad_root = vopts;
    (*bad_root.expected_trace_root)[0] ^= 0x01U;
    CHECK_NE(static_cast<int>(VerifyProofBundleBytes(bundle, bad_root, vsum, err)),
             static_cast<int>(Verdict::kClean));
    CHECK_EQ(err.code, std::string("trace_merkle_mismatch"));
  }

  // RFTF bundle round-trip + C1 lossy RFTF rejection.
  {
    FoldOptions fopts;
    fopts.mode = FoldMode::kBitIdentical;
    fopts.limits.block_events = 64U;
    fopts.limits.window_events = 64U;
    FoldedTrace folded;
    CHECK_EQ(static_cast<int>(FoldedTrace::FoldEvents(ok, fopts, folded, err)),
             static_cast<int>(Verdict::kClean));
    std::vector<std::uint8_t> rftf;
    CHECK_EQ(static_cast<int>(folded.EncodeBytes(rftf, err)), static_cast<int>(Verdict::kClean));
    ProofBundleCreateOptions fc = copts;
    fc.trace_format = RfbdTraceFormat::kRftf;
    fc.trace_bytes = rftf;
    std::vector<std::uint8_t> fb;
    ProofBundleSummary fcsum;
    CHECK_EQ(static_cast<int>(CreateProofBundleBytes(fc, fb, fcsum, err)),
             static_cast<int>(Verdict::kClean));
    CHECK_EQ(static_cast<int>(VerifyProofBundleBytes(fb, ProofBundleVerifyOptions{}, vsum, err)),
             static_cast<int>(Verdict::kClean));

    // Lossy RFTF must be rejected by CreateProofBundleBytes.
    FoldOptions lossy_opts = fopts;
    lossy_opts.mode = FoldMode::kObservationalEquivalence;
    lossy_opts.drop_state_snapshots = true;
    FoldedTrace lossy_folded;
    CHECK_EQ(static_cast<int>(FoldedTrace::FoldEvents(ok, lossy_opts, lossy_folded, err)),
             static_cast<int>(Verdict::kClean));
    std::vector<std::uint8_t> lossy_rftf;
    CHECK_EQ(static_cast<int>(lossy_folded.EncodeBytes(lossy_rftf, err)),
             static_cast<int>(Verdict::kClean));
    ProofBundleCreateOptions lc = copts;
    lc.trace_format = RfbdTraceFormat::kRftf;
    lc.trace_bytes = lossy_rftf;
    std::vector<std::uint8_t> lb;
    CHECK_EQ(static_cast<int>(CreateProofBundleBytes(lc, lb, fcsum, err)),
             static_cast<int>(Verdict::kMalformedInput));
    CHECK_EQ(err.code, std::string("lossy_folded_trace"));
  }

  // Wire corruption checks: magic, header CRC, chunk payload flip, truncation, trailing bytes.
  auto expect_bad = [&](const std::vector<std::uint8_t>& buf, std::string_view code = "") {
    ProofBundleSummary s;
    Diagnostic de;
    const Verdict v = VerifyProofBundleBytes(buf, ProofBundleVerifyOptions{}, s, de);
    CHECK_NE(static_cast<int>(v), static_cast<int>(Verdict::kClean));
    CHECK_FALSE(de.code.empty());
    if (!code.empty()) {
      CHECK_EQ(de.code, std::string(code));
    }
  };
  {
    auto b = bundle;
    b[0] = 'X';
    WriteLe32(b, 60U, CpgComputeCrc32c(std::span<const std::uint8_t>(b.data(), 60U)));
    expect_bad(b, "invalid_rfbd_magic");
  }
  {
    auto b = bundle;
    b[20] |= 0x01U;  // unknown mandatory feature bit
    WriteLe32(b, 60U, CpgComputeCrc32c(std::span<const std::uint8_t>(b.data(), 60U)));
    expect_bad(b, "unknown_mandatory_feature");
  }
  {
    auto b = bundle;
    b[10] ^= 0x01U;
    expect_bad(b, "rfbd_header_crc_mismatch");
  }
  {
    auto b = bundle;
    b[kRfbdHeaderBytes + 16U] ^= 0x01U;
    expect_bad(b, "rfbd_chunk_crc_mismatch");
  }
  {
    auto b = bundle;
    b.push_back(0x00U);
    expect_bad(b, "trailing_bytes_after_rfbd_trailer");
  }
  for (std::size_t len : {std::size_t{0}, std::size_t{10}, std::size_t{63}, std::size_t{64},
                          bundle.size() - kRfbdTrailerBytes, bundle.size() - 1U}) {
    const std::vector<std::uint8_t> trunc(bundle.begin(),
                                          bundle.begin() + static_cast<std::ptrdiff_t>(len));
    expect_bad(trunc);
  }

  // Flip spec byte with valid chunk CRC32C -> spec_hash_mismatch.
  {
    auto b = bundle;
    std::size_t pos = kRfbdHeaderBytes;
    bool patched = false;
    while (pos + 20U <= b.size()) {
      const std::uint16_t ct = ReadLe16(b, pos);
      const std::uint32_t pl = ReadLe32(b, pos + 4U);
      const std::size_t tot = 16U + pl + 4U;
      if (ct == static_cast<std::uint16_t>(RfbdChunkType::kMonitorSpec)) {
        b[pos + 16U + 2U] ^= 0x01U;
        RecomputeChunkCrc(b, pos, tot);
        patched = true;
        break;
      }
      pos += tot;
    }
    CHECK_TRUE(patched);
    expect_bad(b);
  }

  // H5: tamper attached TLA+ and SMT payloads (with recomputed chunk CRC32C) -> hash mismatch!
  for (const auto& [ct_target, exp_code] : {
           std::pair<RfbdChunkType, std::string_view>{RfbdChunkType::kTlaExport,
                                                      "tla_export_hash_mismatch"},
           std::pair<RfbdChunkType, std::string_view>{RfbdChunkType::kSmtExport,
                                                      "smt_export_hash_mismatch"},
       }) {
    auto b = bundle;
    std::size_t pos = kRfbdHeaderBytes;
    bool patched = false;
    while (pos + 20U <= b.size()) {
      const std::uint16_t ct = ReadLe16(b, pos);
      const std::uint32_t pl = ReadLe32(b, pos + 4U);
      const std::size_t tot = 16U + pl + 4U;
      if (ct == static_cast<std::uint16_t>(ct_target)) {
        b[pos + 16U + 1U] ^= 0x01U;
        RecomputeChunkCrc(b, pos, tot);
        patched = true;
        break;
      }
      pos += tot;
    }
    CHECK_TRUE(patched);
    expect_bad(b, exp_code);
  }

  // Flip verdict byte in header (with valid header CRC) -> verdict_mismatch.
  {
    auto b = bundle;
    b[25] = 1U;  // forge violated onto satisfied manifest
    WriteLe32(b, 60U, CpgComputeCrc32c(std::span<const std::uint8_t>(b.data(), 60U)));
    expect_bad(b, "verdict_mismatch");
  }

  // M6: require_causal_order_checked rejects bundles built without enforce_causal_order.
  {
    ProofBundleCreateOptions noco = copts;
    noco.include_tla = false;
    noco.include_smt = false;
    noco.monitor_options.enforce_causal_order = false;
    std::vector<std::uint8_t> nb;
    ProofBundleSummary nsum;
    CHECK_EQ(static_cast<int>(CreateProofBundleBytes(noco, nb, nsum, err)),
             static_cast<int>(Verdict::kClean));
    ProofBundleVerifyOptions req_co;
    req_co.require_causal_order_checked = true;
    CHECK_EQ(static_cast<int>(VerifyProofBundleBytes(nb, req_co, vsum, err)),
             static_cast<int>(Verdict::kMalformedInput));
    CHECK_EQ(err.code, std::string("causal_order_not_checked"));
  }

  // Forged full bundle: failing trace + spec + fake "satisfied" header/manifest/report/trailer CRCs
  // and binding hash -> defeated by fresh MonitorEngine re-execution!
  {
    ProofBundleCreateOptions bare_ok = copts;
    bare_ok.include_tla = false;
    bare_ok.include_smt = false;
    std::vector<std::uint8_t> bare_bundle;
    ProofBundleSummary bare_sum;
    CHECK_EQ(static_cast<int>(CreateProofBundleBytes(bare_ok, bare_bundle, bare_sum, err)),
             static_cast<int>(Verdict::kClean));

    std::vector<CpgEvent> bad_trace = {
        MakeEv(1U, 1U, 1U, "enqueue", R"({"size":1,"cap":4,"enqueued":1,"dequeued":0})",
               R"({"item":"job1"})"),
        MakeEv(2U, 2U, 1U, "dequeue", R"({"size":0,"cap":4,"enqueued":1,"dequeued":2})", "",
               R"({"item":"job1"})", {1U}),  // conservation bug!
    };
    const std::vector<std::uint8_t> bad_rftb = EncodeRftb(bad_trace, 777ULL);

    // First: swap a byte inside kTracePayload (valid CRC) -> trace_payload_hash_mismatch.
    auto swapped = bundle;
    std::size_t pos = kRfbdHeaderBytes;
    bool patched = false;
    while (pos + 20U <= swapped.size()) {
      const std::uint16_t ct = ReadLe16(swapped, pos);
      const std::uint32_t pl = ReadLe32(swapped, pos + 4U);
      const std::size_t tot = 16U + pl + 4U;
      if (ct == static_cast<std::uint16_t>(RfbdChunkType::kTracePayload)) {
        swapped[pos + 16U + 5U] ^= 0x01U;
        RecomputeChunkCrc(swapped, pos, tot);
        patched = true;
        break;
      }
      pos += tot;
    }
    CHECK_TRUE(patched);
    expect_bad(swapped, "trace_payload_hash_mismatch");

    // Second: full-recompute forgery — rebuild valid framing, CRCs, manifest/report SHA-256,
    // Merkle root, and domain-0x08 binding hash around bad_rftb while claiming "satisfied".
    std::string forged_manifest = bare_sum.manifest_json;
    MerkleTree bad_mt;
    CHECK_EQ(static_cast<int>(MerkleTree::BuildFromEvents(bad_trace, bad_mt, err)),
             static_cast<int>(Verdict::kClean));
    const Digest256 bad_root = bad_mt.Root();
    const Digest256 bad_pay_hash = Sha256(bad_rftb);
    const std::string old_pay_hex = DigestToHex(Sha256(rftb));
    const std::string new_pay_hex = DigestToHex(bad_pay_hash);
    const std::string old_root_hex = DigestToHex(bare_sum.trace_merkle_root);
    const std::string new_root_hex = DigestToHex(bad_root);
    const std::size_t p_off = forged_manifest.find(old_pay_hex);
    CHECK_TRUE(p_off != std::string::npos);
    forged_manifest.replace(p_off, old_pay_hex.size(), new_pay_hex);
    const std::size_t r_off = forged_manifest.find(old_root_hex);
    CHECK_TRUE(r_off != std::string::npos);
    forged_manifest.replace(r_off, old_root_hex.size(), new_root_hex);

    const Digest256 forged_man_hash = Sha256(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(forged_manifest.data()), forged_manifest.size()));
    const Digest256 forged_rep_hash = Sha256(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bare_sum.report_json.data()),
        bare_sum.report_json.size()));
    Sha256Hasher bh;
    bh.UpdateByte(kDomainProofBundle);
    bh.Update(forged_man_hash);
    bh.Update(bad_pay_hash);
    bh.Update(bad_root);
    bh.Update(bare_sum.spec_hash);
    bh.Update(forged_rep_hash);
    const Digest256 forged_binding = bh.Finalize();

    std::vector<std::uint8_t> forged;
    forged.insert(forged.end(), bare_bundle.begin(), bare_bundle.begin() + kRfbdHeaderBytes);
    forged[25] = 0U;  // claim satisfied
    WriteLe32(forged, 60U, CpgComputeCrc32c(std::span<const std::uint8_t>(forged.data(), 60U)));

    auto append_chunk = [&](RfbdChunkType ct, const std::vector<std::uint8_t>& pay) {
      const std::size_t start = forged.size();
      forged.resize(start + 16U + pay.size() + 4U, 0U);
      WriteLe16(forged, start, static_cast<std::uint16_t>(ct));
      WriteLe32(forged, start + 4U, static_cast<std::uint32_t>(pay.size()));
      WriteLe32(forged, start + 8U, ct == RfbdChunkType::kEofTrailer ? 0U : 1U);
      std::memcpy(forged.data() + start + 16U, pay.data(), pay.size());
      RecomputeChunkCrc(forged, start, 16U + pay.size() + 4U);
    };
    const std::string spec_json = replayfold::SerializeMonitorSpecCanonicalJson(spec);
    append_chunk(RfbdChunkType::kManifest, ToBytes(forged_manifest));
    append_chunk(RfbdChunkType::kTracePayload, bad_rftb);
    append_chunk(RfbdChunkType::kMonitorSpec, ToBytes(spec_json));
    append_chunk(RfbdChunkType::kVerdictReport, ToBytes(bare_sum.report_json));

    std::vector<std::uint8_t> tp(148U, 0U);
    const std::uint64_t trailer_off = static_cast<std::uint64_t>(forged.size());
    tp[0] = 4U;  // 4 mandatory chunks
    std::memcpy(tp.data() + 8U, forged_man_hash.data(), 32U);
    std::memcpy(tp.data() + 40U, bad_root.data(), 32U);
    std::memcpy(tp.data() + 72U, bare_sum.spec_hash.data(), 32U);
    std::memcpy(tp.data() + 104U, forged_binding.data(), 32U);
    for (std::size_t i = 0U; i < 8U; ++i) {
      tp[136U + i] = static_cast<std::uint8_t>((trailer_off >> (i * 8U)) & 0xFFU);
    }
    std::memcpy(tp.data() + 144U, "RFBE", 4U);
    append_chunk(RfbdChunkType::kEofTrailer, tp);

    expect_bad(forged, "verdict_forgery_detected");
    // Confirm it passes structural checks when monitor re-execution is explicitly disabled.
    ProofBundleVerifyOptions no_recheck;
    no_recheck.recheck_monitor = false;
    CHECK_EQ(static_cast<int>(VerifyProofBundleBytes(forged, no_recheck, vsum, err)),
             static_cast<int>(Verdict::kClean));
  }
}

void TestBoundedQueueWorkedCaseStudy() {
  replayfold::test::ScopedTempDir tmp("replayfold_case_study_queue");
  const MonitorSpec spec = LoadQueueSpec();
  MonitorOptions mopts;
  mopts.enforce_causal_order = true;

  // (a) Passing execution packaged into verified .rfbundle certificate.
  std::vector<CpgEvent> passing = {
      MakeEv(1U, 1U, 1U, "enqueue", R"({"size":1,"cap":4,"enqueued":1,"dequeued":0})",
             R"({"item":"msg-1"})"),
      MakeEv(2U, 1U, 2U, "enqueue", R"({"size":2,"cap":4,"enqueued":2,"dequeued":0})",
             R"({"item":"msg-2"})", "", {1U}),
      MakeEv(3U, 2U, 1U, "dequeue", R"({"size":1,"cap":4,"enqueued":2,"dequeued":1})", "",
             R"({"item":"msg-1"})", {1U}),
      MakeEv(4U, 2U, 2U, "dequeue", R"({"size":0,"cap":4,"enqueued":2,"dequeued":2})", "",
             R"({"item":"msg-2"})", {2U, 3U}),
  };
  const std::vector<std::uint8_t> pass_rftb = EncodeRftb(passing, 1001ULL);
  ProofBundleCreateOptions p_opts;
  p_opts.trace_format = RfbdTraceFormat::kRftb;
  p_opts.trace_bytes = pass_rftb;
  p_opts.spec = spec;
  p_opts.trace_id = 1001ULL;
  p_opts.include_tla = true;
  p_opts.include_smt = true;
  p_opts.monitor_options = mopts;

  std::vector<std::uint8_t> pass_bundle;
  ProofBundleSummary pass_sum;
  Diagnostic err;
  CHECK_EQ(static_cast<int>(CreateProofBundleBytes(p_opts, pass_bundle, pass_sum, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(std::string(ToString(pass_sum.verdict)), std::string("satisfied"));
  ProofBundleSummary pass_verified;
  CHECK_EQ(static_cast<int>(
               VerifyProofBundleBytes(pass_bundle, ProofBundleVerifyOptions{}, pass_verified, err)),
           static_cast<int>(Verdict::kClean));

  // (b) Failing execution with injected noise + double-dequeue bug (lost update / conservation):
  // Background noise actors 10..15 perform independent valid no-op heartbeats.
  std::vector<CpgEvent> failing;
  EventId next_id = 1ULL;
  for (ActorId na = 10U; na < 16U; ++na) {
    failing.push_back(MakeEv(next_id++, na, 1U, "heartbeat"));
  }
  const EventId enq1 = next_id++;
  failing.push_back(MakeEv(enq1, 1U, 1U, "enqueue",
                           R"({"size":1,"cap":4,"enqueued":1,"dequeued":0})",
                           R"({"item":"order-42"})"));
  const EventId deq_bad = next_id++;
  failing.push_back(MakeEv(deq_bad, 2U, 1U, "dequeue",
                           R"({"size":0,"cap":4,"enqueued":1,"dequeued":2})", "",
                           R"({"item":"order-42"})", {enq1}));
  for (ActorId na = 20U; na < 26U; ++na) {
    failing.push_back(MakeEv(next_id++, na, 1U, "heartbeat"));
  }

  MonitorReport orig_rep;
  CHECK_EQ(static_cast<int>(CheckTraceWithMonitor(failing, spec, mopts, orig_rep, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(std::string(ToString(orig_rep.status)), std::string("violated"));
  const std::string target_rule = orig_rep.first_violating_rule_id;
  CHECK_EQ(target_rule, std::string("queue_conservation"));

  // Causally minimize using the DAG reducer with the native MonitorEngine as predicate.
  CausalIndexPredicate pred = [&](std::span<const std::size_t> kept) -> CausalPredicateResult {
    std::vector<CpgEvent> sub;
    sub.reserve(kept.size());
    for (std::size_t idx : kept) {
      sub.push_back(failing[idx]);
    }
    MonitorReport r;
    Diagnostic pe;
    if (CheckTraceWithMonitor(sub, spec, mopts, r, pe) != Verdict::kClean) {
      return {Verdict::kInternalError, "", 0ULL, pe.message};
    }
    if (r.status == MonitorStatus::kViolated && r.first_violating_rule_id == target_rule) {
      return {Verdict::kTargetReproduced, r.first_violating_rule_id, r.first_violating_event_id,
              ""};
    }
    return {Verdict::kClean, "", 0ULL, ""};
  };
  CausalReduceOptions ropts;
  const CausalReduceResult red = ReduceCausalTraceIndices(failing, pred, ropts);
  CHECK_EQ(static_cast<int>(red.verdict), static_cast<int>(Verdict::kTargetReproduced));
  CHECK_TRUE(red.causal_one_minimal);
  CHECK_EQ(red.retained_indices.size(), std::size_t{2});  // enq1 + deq_bad only!

  std::vector<CpgEvent> minimized;
  for (std::size_t idx : red.retained_indices) {
    minimized.push_back(failing[idx]);
  }
  // Deterministic replay check on minimized slice.
  MonitorReport min_rep;
  CHECK_EQ(static_cast<int>(CheckTraceWithMonitor(minimized, spec, mopts, min_rep, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(std::string(ToString(min_rep.status)), std::string("violated"));
  CHECK_EQ(min_rep.first_violating_rule_id, target_rule);

  // Export minimized trace to TLA+ & SMT-LIB2, then package verified failing .rfbundle.
  TlaExportArtifacts tla;
  CHECK_EQ(static_cast<int>(ExportTlaTrace(minimized, &spec, "QueueBugSpec", tla, err)),
           static_cast<int>(Verdict::kClean));
  SmtExportArtifact smt;
  CHECK_EQ(static_cast<int>(ExportSmtLib2(minimized, spec, smt, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(smt.event_count, std::size_t{2});

  const std::vector<std::uint8_t> fail_rftb = EncodeRftb(minimized, 1002ULL);
  ProofBundleCreateOptions f_opts;
  f_opts.trace_format = RfbdTraceFormat::kRftb;
  f_opts.trace_bytes = fail_rftb;
  f_opts.spec = spec;
  f_opts.trace_id = 1002ULL;
  f_opts.include_tla = true;
  f_opts.include_smt = true;
  f_opts.minimized = true;
  MerkleTree orig_mt;
  CHECK_EQ(static_cast<int>(MerkleTree::BuildFromEvents(failing, orig_mt, err)),
           static_cast<int>(Verdict::kClean));
  f_opts.original_merkle_root = orig_mt.Root();
  f_opts.monitor_options = mopts;

  std::vector<std::uint8_t> fail_bundle;
  ProofBundleSummary fail_sum;
  CHECK_EQ(static_cast<int>(CreateProofBundleBytes(f_opts, fail_bundle, fail_sum, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(std::string(ToString(fail_sum.verdict)), std::string("violated"));
  CHECK_TRUE(fail_sum.minimized);

  ProofBundleSummary fail_verified;
  CHECK_EQ(static_cast<int>(
               VerifyProofBundleBytes(fail_bundle, ProofBundleVerifyOptions{}, fail_verified, err)),
           static_cast<int>(Verdict::kClean));
  CHECK_EQ(fail_verified.first_violating_rule_id, std::string("queue_conservation"));
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("formal_exporters_int64_min_and_escaping", TestFormalExportersInt64MinAndEscaping);
  RunTest("formal_export_audit_regressions", TestFormalExportAuditRegressions);
  RunTest("proof_bundle_round_trip_and_tamper_rejection",
          TestProofBundleRoundTripAndTamperRejection);
  RunTest("bounded_queue_worked_case_study", TestBoundedQueueWorkedCaseStudy);
  return replayfold::test::SummarizeAndExitCode("test_formal_and_bundle");
}
