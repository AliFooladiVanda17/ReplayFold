#include "pal.hpp"
#include "replayfold/chaos_explore.hpp"
#include "replayfold/ci_gate.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/otel_interop.hpp"
#include "replayfold/proof_bundle.hpp"
#include "replayfold/rfspec.hpp"
#include "replayfold/solver_prove.hpp"
#include "safe_io.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#define RF_CHECK(cond)                                                     \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::cerr << "CHECK FAILED at line " << __LINE__ << ": " #cond "\n"; \
      std::exit(1);                                                        \
    }                                                                      \
  } while (false)

namespace {

using namespace replayfold;

CpgEvent MakeEv(EventId id, ActorId actor, std::uint64_t seq, CpgEventKind kind,
                std::string_view op, const std::vector<EventId>& deps,
                std::string_view state_json) {
  CpgEvent ev;
  ev.event_id = id;
  ev.actor_id = actor;
  ev.seq_in_actor = seq;
  ev.kind = kind;
  ev.op_descriptor = std::string(op);
  ev.causal_deps = deps;
  if (!state_json.empty()) {
    ev.event_flags |= kCpgFlagHasStateSnapshot;
    ev.state_snapshot_bytes.assign(state_json.begin(), state_json.end());
  }
  return ev;
}

void TestRfSpecAllRuleKindsAndDiagnostics() {
  static constexpr std::string_view kFullSpec = R"rfspec(
# Complete 10-rule declarative test
spec m18_all_rules "Every .rfspec rule kind"
invariant inv_bounds: state.size >= 0 and state.size <= state.cap
always alw_ok: state.size >= 0
contract ctr_enq on "enqueue": pre state.size < state.cap; post state.size >= 1
eventually_within ev_done 8: state.pending == 1 => state.pending == 0
precedes pr_ack: state.req == 1 -> state.ack == 1
since sn_lock: state.holding == 1 since state.locked == 1 when state.writing == 1
monotonic mono_seq: state.seq
conservation cons_q: state.enqueued == state.dequeued + state.size require_all
fifo fifo_q: enqueue "enqueue" dequeue "dequeue" key "item"
linearizable lin_kv scope input: write "put" read "get" key "k" value "v" version "ver"
)rfspec";

  MonitorSpec spec;
  Diagnostic err;
  RfSpecParseMetadata meta;
  const Verdict v = ParseRfSpec(kFullSpec, spec, err, {}, &meta);
  if (v != Verdict::kClean) {
    std::cerr << "rfspec full parse failed at " << err.line << ":" << err.col << " [" << err.code
              << "]: " << err.message << "\n";
  }
  RF_CHECK(v == Verdict::kClean);
  RF_CHECK(spec.spec_id == "m18_all_rules");
  RF_CHECK(spec.rules.size() == 10U);
  RF_CHECK(meta.rule_locations.size() == 10U);
  RF_CHECK(meta.rule_locations[0].line == 4U);
  RF_CHECK(meta.rule_locations[0].col == 1U);

  // Equivalence against equivalent JSON MonitorSpec via canonical hash.
  static constexpr std::string_view kShortRf = R"rfspec(
spec eq_test
invariant b: state.size >= 0
)rfspec";
  static constexpr std::string_view kShortJson = R"json({
    "spec_version": 1,
    "spec_id": "eq_test",
    "rules": [
      {"id": "b", "kind": "state_invariant", "expr": {"op": "ge", "args": [{"op": "field", "scope": "state", "key": "size"}, {"op": "int", "value": 0}]}}
    ]
  })json";
  MonitorSpec s_rf, s_js;
  RF_CHECK(ParseRfSpec(kShortRf, s_rf, err) == Verdict::kClean);
  RF_CHECK(ParseMonitorSpecJson(kShortJson, s_js, err) == Verdict::kClean);
  RF_CHECK(ComputeMonitorSpecHash(s_rf) == ComputeMonitorSpecHash(s_js));

  // Verify exact line:col syntax diagnostic on broken line 3.
  static constexpr std::string_view kBadSpec =
      "spec bad_one\ninvariant ok: state.x >= 0\nbogus_rule r: state.x == 1\n";
  MonitorSpec bad_out;
  const Verdict bv = ParseRfSpec(kBadSpec, bad_out, err);
  RF_CHECK(bv == Verdict::kMalformedInput);
  RF_CHECK(err.line == 3U);
  RF_CHECK(err.col == 1U);

  // Regression check (M6): quoted empty spec_id / op / key MUST be rejected.
  for (std::string_view invalid_rf :
       {"spec \"\"\ninvariant ok: state.x >= 0\n",
        "spec e1\ncontract c on \"\": pre state.x >= 0\n", "spec e2\nmonotonic m: state.\"\"\n",
        "spec e3\ninvariant ok: state.\"\" >= 0\n"}) {
    MonitorSpec inv_out;
    inv_out.spec_id = "sentinel_untouched";
    Diagnostic inv_err;
    RF_CHECK(ParseRfSpec(invalid_rf, inv_out, inv_err) != Verdict::kClean);
    RF_CHECK(inv_out.spec_id == "sentinel_untouched");
  }

  // Regression check (M3/Pass 3): reserved rule id, duplicate pre/post, conservation term cap,
  // fifo/linearizable ops & scope/version validation, and untouched out_spec on Init failure.
  for (std::string_view bad_rule : {
           "spec s1\ninvariant __causal_order__: state.x >= 0\n",
           "spec s2\ncontract c on \"op\": pre state.x >= 0; pre state.y >= 0\n",
           "spec s3\ncontract c on \"op\": post state.x >= 0; post state.y >= 0\n",
           "spec s4\nfifo f: enqueue \"\" dequeue \"deq\" key \"k\"\n",
           "spec s5\nfifo f: enqueue \"same\" dequeue \"same\" key \"k\"\n",
           "spec s6\nfifo f: enqueue \"enq\" dequeue \"deq\" key \"\"\n",
           "spec s7\nlinearizable l scope event: write \"w\" read \"r\" key \"k\" version \"v\"\n",
           "spec s8\nlinearizable l scope input: write \"w\" read \"r\" key \"k\" value \"val\"\n",
           "spec s9\nlinearizable l scope input: write \"same\" read \"same\" key \"k\" version "
           "\"v\"\n",
       }) {
    MonitorSpec out;
    out.spec_id = "keep_me";
    Diagnostic rerr;
    RF_CHECK(ParseRfSpec(bad_rule, out, rerr) != Verdict::kClean);
    RF_CHECK(out.spec_id == "keep_me");
  }
  {
    std::string big_cons = "spec s_cons\nconservation c: state.a == ";
    for (int i = 0; i < 66; ++i) {
      if (i > 0) {
        big_cons += " + ";
      }
      big_cons += "state.x" + std::to_string(i);
    }
    big_cons.push_back('\n');
    MonitorLimits clim;
    clim.max_expr_nodes = 64U;
    MonitorSpec out;
    out.spec_id = "keep_cons";
    Diagnostic cerr;
    RF_CHECK(ParseRfSpec(big_cons, out, cerr, clim) != Verdict::kClean);
    RF_CHECK(out.spec_id == "keep_cons");
  }

  // Verify auto-detect chooses .rfspec vs JSON cleanly.
  MonitorSpec auto_rf, auto_js;
  RF_CHECK(ParseMonitorSpecAuto(kShortRf, "rules.rfspec", auto_rf, err) == Verdict::kClean);
  RF_CHECK(ParseMonitorSpecAuto(kShortJson, "rules.json", auto_js, err) == Verdict::kClean);
  RF_CHECK(ComputeMonitorSpecHash(auto_rf) == ComputeMonitorSpecHash(auto_js));

  // Verify recursion depth & size caps reject adversarial inputs cleanly.
  std::string deep = "spec deep\ninvariant d: ";
  for (int i = 0; i < 80; ++i) {
    deep.push_back('(');
  }
  deep += "state.x >= 0";
  for (int i = 0; i < 80; ++i) {
    deep.push_back(')');
  }
  deep.push_back('\n');
  MonitorSpec deep_out;
  const Verdict dv = ParseRfSpec(deep, deep_out, err);
  RF_CHECK(dv != Verdict::kClean);

  // Oversize spec rejected.
  std::string big(256U * 1024U + 16U, 'a');
  MonitorLimits lim;
  lim.max_spec_bytes = 65536U;
  RF_CHECK(ParseRfSpec(big, deep_out, err, lim) == Verdict::kResourceExhaustion);

  // 5,000-iteration deterministic mutation fuzz against ParseRfSpec under ASan/UBSan.
  std::uint64_t rng = 0x517CC1B727220A95ULL;
  auto next_u64 = [&]() -> std::uint64_t {
    rng += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = rng;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  };
  const std::string seed_text(kFullSpec);
  for (int iter = 0; iter < 5000; ++iter) {
    std::string mut = seed_text;
    const int ops = 1 + static_cast<int>(next_u64() % 4ULL);
    for (int k = 0; k < ops; ++k) {
      const std::uint64_t kind = next_u64() % 4ULL;
      if (kind == 0ULL && !mut.empty()) {
        mut[next_u64() % mut.size()] = static_cast<char>(next_u64() & 0xFFULL);
      } else if (kind == 1ULL && mut.size() > 2U) {
        const std::size_t pos = static_cast<std::size_t>(next_u64() % mut.size());
        mut.erase(pos, 1U);
      } else if (kind == 2ULL) {
        const std::size_t pos =
            mut.empty() ? 0U : static_cast<std::size_t>(next_u64() % mut.size());
        mut.insert(pos, 1U, static_cast<char>("():;=>#\"\\\n\0"[next_u64() % 11ULL]));
      } else if (mut.size() > 4U) {
        mut.resize(static_cast<std::size_t>(next_u64() % mut.size()));
      }
    }
    MonitorSpec fs;
    Diagnostic fe;
    (void)ParseRfSpec(mut, fs, fe);
  }
}

void TestChaosExploreReproducibilityAndControl() {
  Diagnostic err;
  // 1. Bounded queue finds real concurrency bug & reproduces identically from winning seed.
  ChaosExploreConfig qcfg;
  qcfg.workload = ExploreWorkload::kBoundedQueue;
  qcfg.seed_start = 1ULL;
  qcfg.seed_end = 40ULL;
  qcfg.preemption_depth = 2U;
  qcfg.reorder_pct = 25U;
  qcfg.drop_pct = 0U;
  qcfg.stop_on_first = true;
  qcfg.minimize_failure = true;
  qcfg.inject_bug = true;

  ChaosExploreReport qrep;
  RF_CHECK(RunChaosExplore(qcfg, nullptr, qrep, err) == Verdict::kClean);
  RF_CHECK(qrep.found_violation);
  RF_CHECK(qrep.unique_states_total >= 1U);
  RF_CHECK(!qrep.winning_minimized_trace.empty());
  RF_CHECK(qrep.minimized_failing_events <= qrep.original_failing_events);

  std::vector<CpgEvent> replay_evs;
  std::string replay_digest;
  RF_CHECK(GenerateChaosScheduleTrace(qcfg, qrep.winning_seed, replay_evs, replay_digest, err) ==
           Verdict::kClean);
  RF_CHECK(replay_evs.size() == qrep.original_failing_events);
  MonitorReport mrep;
  RF_CHECK(CheckTraceWithMonitor(replay_evs, qrep.effective_spec, {}, mrep, err) ==
           Verdict::kClean);
  RF_CHECK(mrep.status == MonitorStatus::kViolated);
  RF_CHECK(mrep.first_violating_rule_id == qrep.winning_rule_id);

  // Clean negative control: inject_bug = false yields 0 violations.
  ChaosExploreConfig clean_q = qcfg;
  clean_q.inject_bug = false;
  clean_q.stop_on_first = false;
  ChaosExploreReport clean_rep;
  RF_CHECK(RunChaosExplore(clean_q, nullptr, clean_rep, err) == Verdict::kClean);
  RF_CHECK(!clean_rep.found_violation);
  RF_CHECK(clean_rep.violations_found == 0ULL);

  // 2. Distributed exchange finds duplicate-fill / reorder bug & reproduces deterministically.
  ChaosExploreConfig ecfg;
  ecfg.workload = ExploreWorkload::kDistributedExchange;
  ecfg.seed_start = 1ULL;
  ecfg.seed_end = 50ULL;
  ecfg.reorder_pct = 30U;
  ecfg.dup_pct = 30U;
  ecfg.drop_pct = 0U;
  ecfg.stop_on_first = true;
  ecfg.minimize_failure = true;
  ecfg.inject_bug = true;

  ChaosExploreReport erep;
  RF_CHECK(RunChaosExplore(ecfg, nullptr, erep, err) == Verdict::kClean);
  RF_CHECK(erep.found_violation);
  std::vector<CpgEvent> er_evs;
  std::string er_dig;
  RF_CHECK(GenerateChaosScheduleTrace(ecfg, erep.winning_seed, er_evs, er_dig, err) ==
           Verdict::kClean);
  RF_CHECK(er_evs.size() == erep.original_failing_events);
  MonitorReport emrep;
  RF_CHECK(CheckTraceWithMonitor(er_evs, erep.effective_spec, {}, emrep, err) == Verdict::kClean);
  RF_CHECK(emrep.status == MonitorStatus::kViolated);
  const std::string rep_json = SerializeChaosExploreJson(erep, "chaos_win.rfbundle");
  RF_CHECK(rep_json.find("\"found_violation\":true") != std::string::npos);
}

void TestOtelAndChromeTraceInterop() {
  Diagnostic err;
  std::vector<CpgEvent> evs = {
      MakeEv(1, 1001, 1, CpgEventKind::kSend, "gw_send", {}, "{\"lat_us\":100}"),
      MakeEv(2, 1002, 1, CpgEventKind::kRecv, "hub_recv", {1}, "{\"lat_us\":250}"),
      MakeEv(3, 1003, 1, CpgEventKind::kOp, "match_exec", {2}, "{\"lat_us\":80}"),
  };
  std::map<ActorId, std::string> labels = {
      {1001, "gateway"}, {1002, "message_hub"}, {1003, "matching_core"}};

  std::string chrome_json;
  RF_CHECK(ExportChromeTraceJson(evs, labels, 42ULL, chrome_json, err) == Verdict::kClean);
  RF_CHECK(chrome_json.find("\"traceEvents\"") != std::string::npos);
  RF_CHECK(chrome_json.find("\"ph\":\"s\"") != std::string::npos);
  RF_CHECK(chrome_json.find("\"ph\":\"f\"") != std::string::npos);

  std::string otlp_json;
  RF_CHECK(ExportOtlpJson(evs, labels, 42ULL, otlp_json, err) == Verdict::kClean);
  RF_CHECK(otlp_json.find("\"resourceSpans\"") != std::string::npos);

  std::vector<CpgEvent> imported;
  OtlpImportSummary sum;
  RF_CHECK(ImportOtlpJson(otlp_json, imported, sum, err) == Verdict::kClean);
  RF_CHECK(sum.span_count == 3U);
  RF_CHECK(sum.matched_parent_edges == 2U);
  RF_CHECK(sum.orphan_parent_gaps == 0U);
  RF_CHECK(!sum.has_gaps);

  // Orphan parentSpanId MUST emit explicit kDiscontinuityGap marker!
  static constexpr std::string_view kOrphanOtlp = R"json({
    "resourceSpans": [{
      "resource": {"attributes": [{"key": "service.name", "value": {"stringValue": "svc_a"}}]},
      "scopeSpans": [{"spans": [{
        "spanId": "0000000000000005",
        "parentSpanId": "deadbeefdeadbeef",
        "name": "child_op",
        "startTimeUnixNano": "1000",
        "endTimeUnixNano": "2000"
      }]}]
    }]
  })json";
  std::vector<CpgEvent> orphan_evs;
  OtlpImportSummary orphan_sum;
  RF_CHECK(ImportOtlpJson(kOrphanOtlp, orphan_evs, orphan_sum, err) == Verdict::kClean);
  RF_CHECK(orphan_sum.orphan_parent_gaps == 1U);
  RF_CHECK(orphan_sum.has_gaps);
  bool saw_gap = false;
  for (const auto& e : orphan_evs) {
    if (e.kind == CpgEventKind::kDiscontinuityGap) {
      saw_gap = true;
    }
  }
  RF_CHECK(saw_gap);

  // Regression check: out-of-order / self-cycle parentSpanId MUST emit discontinuity gap.
  static constexpr std::string_view kSelfCycleOtlp = R"json({
    "resourceSpans": [{
      "resource": {"attributes": [{"key": "service.name", "value": {"stringValue": "svc_c"}}]},
      "scopeSpans": [{"spans": [{
        "spanId": "0000000000000009",
        "parentSpanId": "0000000000000009",
        "name": "self_loop",
        "startTimeUnixNano": "1000",
        "endTimeUnixNano": "2000"
      }]}]
    }]
  })json";
  std::vector<CpgEvent> cyc_evs;
  OtlpImportSummary cyc_sum;
  RF_CHECK(ImportOtlpJson(kSelfCycleOtlp, cyc_evs, cyc_sum, err) == Verdict::kClean);
  RF_CHECK(cyc_sum.orphan_parent_gaps == 1U && cyc_sum.has_gaps);

  // Regression check (M3/Pass 3): valid OTLP batch with >200,000 object-field commas and escaped
  // brackets/commas inside strings passes PrecheckOtlpArrayBounds (only array elements are capped).
  {
    std::string rich =
        "{\"resourceSpans\":[{\"resource\":{\"attributes\":[{\"key\":\"service.name\",\"value\":{"
        "\"stringValue\":\"svc_rich\"}}]},\"scopeSpans\":[{\"spans\":[";
    std::string extra_obj = "\"extra\":{";
    for (int k = 0; k < 105; ++k) {
      if (k > 0) {
        extra_obj.push_back(',');
      }
      extra_obj += "\"k" + std::to_string(k) + "\":0";
    }
    extra_obj.push_back('}');
    for (int i = 1; i <= 2000; ++i) {
      if (i > 1) {
        rich.push_back(',');
      }
      rich += "{\"spanId\":\"";
      char hex[17];
      std::snprintf(hex, sizeof(hex), "%016x", i);
      rich += hex;
      rich +=
          "\",\"name\":\"op_[],\\\"\\\\\",\"startTimeUnixNano\":\"100\",\"endTimeUnixNano\":"
          "\"200\",";
      rich += extra_obj;
      rich.push_back('}');
    }
    rich += "]}]}]}";
    std::vector<CpgEvent> rich_evs;
    OtlpImportSummary rich_sum;
    Diagnostic rich_err;
    RF_CHECK(ImportOtlpJson(rich, rich_evs, rich_sum, rich_err) == Verdict::kClean);
    RF_CHECK(rich_sum.span_count == 2000U);
  }

  // Adversarial array exceeding kMaxOtlpSpans * 16 elements rejected with otlp_array_too_large.
  {
    std::string too_many;
    too_many.reserve(6400010U);
    too_many.push_back('[');
    for (std::size_t i = 0U; i < 3200001U; ++i) {
      if (i > 0U) {
        too_many.push_back(',');
      }
      too_many.push_back('0');
    }
    too_many.push_back(']');
    std::vector<CpgEvent> tmp;
    OtlpImportSummary ts;
    Diagnostic te;
    RF_CHECK(ImportOtlpJson(too_many, tmp, ts, te) == Verdict::kResourceExhaustion);
    RF_CHECK(te.code == "otlp_array_too_large");
  }

  // Adversarial nesting depth > 32 rejected with otlp_depth_exceeded.
  {
    const std::string deep_arr = std::string(34U, '[') + std::string(34U, ']');
    std::vector<CpgEvent> tmp;
    OtlpImportSummary ts;
    Diagnostic te;
    RF_CHECK(ImportOtlpJson(deep_arr, tmp, ts, te) == Verdict::kResourceExhaustion);
    RF_CHECK(te.code == "otlp_depth_exceeded");
  }

  // Malformed OTLP rejected cleanly without crashing.
  for (std::string_view bad :
       {"{}", "{bad", "{\"resourceSpans\":123}",
        "{\"resourceSpans\":[{\"scopeSpans\":[{\"spans\":[{\"spanId\":\"xyz\"}]}]}]}"}) {
    std::vector<CpgEvent> tmp;
    OtlpImportSummary ts;
    Diagnostic te;
    RF_CHECK(ImportOtlpJson(bad, tmp, ts, te) != Verdict::kClean);
  }
}

void TestCiGateBudgetsAndGaps() {
  Diagnostic err;
  MonitorSpec spec;
  RF_CHECK(ParseRfSpec("spec g\ninvariant ok: state.size >= 0 and state.size <= 4\n", spec, err) ==
           Verdict::kClean);

  std::vector<CpgEvent> base = {
      MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":100}"),
      MakeEv(2, 1, 2, CpgEventKind::kOp, "op2", {1}, "{\"size\":2,\"lat_us\":100}"),
  };
  std::vector<CpgEvent> slow = {
      MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":250}"),
      MakeEv(2, 1, 2, CpgEventKind::kOp, "op2", {1}, "{\"size\":2,\"lat_us\":250}"),
  };
  std::vector<CpgEvent> viol = {
      MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":9,\"lat_us\":100}"),
  };
  CpgEvent gap;
  gap.event_id = 99ULL;
  gap.actor_id = 0xFFFFFF0000000001ULL;
  gap.seq_in_actor = 1ULL;
  gap.kind = CpgEventKind::kDiscontinuityGap;
  gap.gap = CpgGapMetadata{1ULL, 1ULL, 1ULL, DropReason::kRingFull};
  std::vector<CpgEvent> with_gap = {base[0], gap, base[1]};

  CiGateReport rep;
  CiGateOptions opts;
  opts.max_diff_segments = 0ULL;
  RF_CHECK(RunCiGate(base, base, spec, opts, rep, err) == Verdict::kClean);
  RF_CHECK(rep.passed && rep.verdict == "PASS");

  // Latency regression budget fails closed.
  CiGateOptions lat_opts;
  lat_opts.max_p99_regression_pct = 50U;
  RF_CHECK(RunCiGate(base, slow, spec, lat_opts, rep, err) == Verdict::kClean);
  RF_CHECK(!rep.passed && rep.verdict == "FAIL");

  // Regression check: overflow delta > UINT64_MAX / 100 MUST fail closed (never wrap mod 2^64).
  std::vector<CpgEvent> huge_slow = {
      MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":200000000000000000}"),
  };
  RF_CHECK(RunCiGate(base, huge_slow, spec, lat_opts, rep, err) == Verdict::kClean);
  RF_CHECK(!rep.passed && rep.verdict == "FAIL");

  // Regression check (M3/Pass 3): exact rem_pct loop boundary (1000 -> 1509 = 50% PASS,
  // 1000 -> 1510 = 51% FAIL), near-UINT64_MAX baseline, zero baseline p99=0, and missing stats.
  {
    std::vector<CpgEvent> b1000 = {
        MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":1000}")};
    std::vector<CpgEvent> c1509 = {
        MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":1509}")};
    std::vector<CpgEvent> c1510 = {
        MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":1510}")};
    RF_CHECK(RunCiGate(b1000, c1509, spec, lat_opts, rep, err) == Verdict::kClean);
    RF_CHECK(rep.passed && rep.verdict == "PASS");
    RF_CHECK(RunCiGate(b1000, c1510, spec, lat_opts, rep, err) == Verdict::kClean);
    RF_CHECK(!rep.passed && rep.verdict == "FAIL");

    std::vector<CpgEvent> b_zero = {
        MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":0}")};
    RF_CHECK(RunCiGate(b_zero, c1509, spec, lat_opts, rep, err) == Verdict::kClean);
    RF_CHECK(!rep.passed && rep.verdict == "FAIL");

    std::vector<CpgEvent> b_big = {
        MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":90000000000000000}")};
    std::vector<CpgEvent> c_big_ok = {MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {},
                                             "{\"size\":1,\"lat_us\":135000000000000000}")};
    std::vector<CpgEvent> c_big_hi = {MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {},
                                             "{\"size\":1,\"lat_us\":9223372036854775807}")};
    RF_CHECK(RunCiGate(b_big, c_big_ok, spec, lat_opts, rep, err) == Verdict::kClean);
    RF_CHECK(rep.passed && rep.verdict == "PASS");
    RF_CHECK(RunCiGate(b_big, c_big_hi, spec, lat_opts, rep, err) == Verdict::kClean);
    RF_CHECK(!rep.passed && rep.verdict == "FAIL");

    // Direct q > kMaxSafe overflow path using valid int64 JSON values (1 -> INT64_MAX).
    std::vector<CpgEvent> b_one = {
        MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1,\"lat_us\":1}")};
    RF_CHECK(RunCiGate(b_one, c_big_hi, spec, lat_opts, rep, err) == Verdict::kClean);
    RF_CHECK(!rep.passed && rep.verdict == "FAIL");
  }

  // Regression check: missing latency samples with explicit max_p99_us or max_p99_regression_pct
  // MUST fail closed.
  std::vector<CpgEvent> no_lat = {
      MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"size\":1}"),
  };
  CiGateOptions abs_lat_opts;
  abs_lat_opts.max_p99_us = 1000ULL;
  RF_CHECK(RunCiGate(no_lat, no_lat, spec, abs_lat_opts, rep, err) == Verdict::kClean);
  RF_CHECK(!rep.passed && rep.verdict == "FAIL");
  RF_CHECK(RunCiGate(no_lat, no_lat, spec, lat_opts, rep, err) == Verdict::kClean);
  RF_CHECK(!rep.passed && rep.verdict == "FAIL");

  // Regression check: Markdown labels/reasons escape special Markdown characters.
  CiGateOptions md_opts;
  md_opts.baseline_label = "a|`b`\n*c*";
  md_opts.candidate_label = "d<script>";
  RF_CHECK(RunCiGate(base, viol, spec, md_opts, rep, err) == Verdict::kClean);
  RF_CHECK(rep.markdown_summary.find("\\|") != std::string::npos);
  RF_CHECK(rep.markdown_summary.find("<script>") == std::string::npos);

  // Invariant violation fails closed.
  RF_CHECK(RunCiGate(base, viol, spec, CiGateOptions{}, rep, err) == Verdict::kClean);
  RF_CHECK(!rep.passed && rep.verdict == "FAIL");

  // Strict gap gate returns INCONCLUSIVE_DUE_TO_GAP.
  RF_CHECK(RunCiGate(base, with_gap, spec, CiGateOptions{}, rep, err) == Verdict::kClean);
  RF_CHECK(!rep.passed && rep.verdict == "INCONCLUSIVE_DUE_TO_GAP");

  const std::string gj = SerializeCiGateJson(rep);
  RF_CHECK(gj.find("INCONCLUSIVE_DUE_TO_GAP") != std::string::npos);
  RF_CHECK(rep.markdown_summary.find("INCONCLUSIVE_DUE_TO_GAP") != std::string::npos);
}

void TestSolverProveHonesty() {
  Diagnostic err;
  // Regression check (M1/M2/M3): strict TLC multi-file split and safe module-name matching.
  {
    const std::string valid_bundle_tla =
        "=== trace.ndjson ===\n{\"step\":1}\n=== TraceSpec.tla ===\n"
        "---- MODULE BundleTraceSpec ----\n====\n=== TraceSpec.cfg ===\nSPECIFICATION Spec\n";
    TlaBundleParts parts;
    RF_CHECK(SplitAndValidateTlaExportChunk(valid_bundle_tla, parts, err) == Verdict::kClean);
    RF_CHECK(parts.module_name == "BundleTraceSpec");
    RF_CHECK(parts.ndjson_trace == "{\"step\":1}\n");

    // Empty ndjson is legitimate for a 0-event trace.
    const std::string empty_nd =
        "=== trace.ndjson ===\n=== TraceSpec.tla ===\n---- MODULE TraceSpec ----\n====\n"
        "=== TraceSpec.cfg ===\nSPECIFICATION Spec\n";
    RF_CHECK(SplitAndValidateTlaExportChunk(empty_nd, parts, err) == Verdict::kClean);
    RF_CHECK(parts.module_name == "TraceSpec" && parts.ndjson_trace.empty());

    // Fail-closed negative controls: leading content, missing/out-of-order/duplicate/unexpected
    // headers, empty module/cfg, invalid/traversal/reserved module names.
    for (std::string_view bad_tla : {
             "junk\n=== trace.ndjson ===\n=== TraceSpec.tla ===\n---- MODULE A ----\n"
             "=== TraceSpec.cfg ===\nSPEC\n",
             "=== trace.ndjson ===\n=== TraceSpec.cfg ===\nSPEC\n"
             "=== TraceSpec.tla ===\n---- MODULE A ----\n",
             "=== trace.ndjson ===\n=== TraceSpec.tla ===\n---- MODULE A ----\n"
             "=== TraceSpec.tla ===\n---- MODULE B ----\n=== TraceSpec.cfg ===\nSPEC\n",
             "=== trace.ndjson ===\n=== evil.cfg ===\n=== TraceSpec.tla ===\n"
             "---- MODULE A ----\n=== TraceSpec.cfg ===\nSPEC\n",
             "=== trace.ndjson ===\n=== TraceSpec.tla ===\n   \n=== TraceSpec.cfg ===\nSPEC\n",
             "=== trace.ndjson ===\n=== TraceSpec.tla ===\n---- MODULE A ----\n"
             "=== TraceSpec.cfg ===\n\n",
             "=== trace.ndjson ===\n=== TraceSpec.tla ===\nNO_MODULE_HEADER\n"
             "=== TraceSpec.cfg ===\nSPEC\n",
             "=== trace.ndjson ===\n=== TraceSpec.tla ===\n---- MODULE ../evil ----\n"
             "=== TraceSpec.cfg ===\nSPEC\n",
             "=== trace.ndjson ===\n=== TraceSpec.tla ===\n---- MODULE CON ----\n"
             "=== TraceSpec.cfg ===\nSPEC\n",
         }) {
      TlaBundleParts bad_parts;
      Diagnostic bad_err;
      RF_CHECK(SplitAndValidateTlaExportChunk(bad_tla, bad_parts, bad_err) ==
               Verdict::kMalformedInput);
    }
  }

  std::vector<CpgEvent> evs = {
      MakeEv(1, 1, 1, CpgEventKind::kOp, "op1", {}, "{\"x\":5}"),
  };
  const auto td = std::filesystem::temp_directory_path() /
                  ("rf_m18_prove_" + std::to_string(pal::CurrentProcessId()) + "_" +
                   std::to_string(pal::MonotonicTimeNs()));
  RF_CHECK(EnsureRealDirectorySafe(td, err) == Verdict::kClean);
  const auto rftb = td / "t.rftb";
  const auto bun = td / "t.rfbundle";

  CpgWriterOptions wopts;
  wopts.header.trace_id = 1ULL;
  wopts.write_index = true;
  wopts.force_overwrite = true;
  CpgStreamWriter w;
  RF_CHECK(w.OpenFile(rftb, wopts, err) == Verdict::kClean);
  RF_CHECK(w.WriteEvent(evs[0], err) == Verdict::kClean);
  RF_CHECK(w.Finalize(true, err) == Verdict::kClean);

  std::vector<std::uint8_t> rftb_bytes;
  RF_CHECK(ReadRegularFileSafe(rftb, 1024U * 1024U, rftb_bytes, err) == Verdict::kClean);

  MonitorSpec spec;
  RF_CHECK(ParseRfSpec("spec sp\ninvariant pos: state.x >= 0\n", spec, err) == Verdict::kClean);
  ProofBundleCreateOptions bopts;
  bopts.trace_format = RfbdTraceFormat::kRftb;
  bopts.trace_bytes = rftb_bytes;
  bopts.spec = spec;
  bopts.include_tla = true;
  bopts.include_smt = true;
  std::vector<std::uint8_t> bun_bytes;
  ProofBundleSummary bsum;
  RF_CHECK(CreateProofBundleBytes(bopts, bun_bytes, bsum, err) == Verdict::kClean);
  RF_CHECK(WriteProofBundleFile(bun, bun_bytes, true, err) == Verdict::kClean);

  SolverProveOptions popts;
  popts.solver = SolverKind::kAuto;
  popts.timeout_ms = 5000U;
  SolverProveResult pres;
  RF_CHECK(RunBundleSolverProve(bun, popts, pres, err) == Verdict::kClean);
  RF_CHECK(!pres.status.empty());
  if (!pres.solver_available) {
    RF_CHECK(pres.status == "SOLVER_UNAVAILABLE");
    RF_CHECK(!pres.offline_command.empty());
  }
  const std::string pjson = SerializeSolverProveJson(pres);
  RF_CHECK(pjson.find("\"bundle_merkle_root\"") != std::string::npos);

  std::error_code ec;
  std::filesystem::remove_all(td, ec);
}

}  // namespace

int main() {
  TestRfSpecAllRuleKindsAndDiagnostics();
  TestChaosExploreReproducibilityAndControl();
  TestOtelAndChromeTraceInterop();
  TestCiGateBudgetsAndGaps();
  TestSolverProveHonesty();
  std::cout << "test_m18_core PASSED\n";
  return 0;
}
