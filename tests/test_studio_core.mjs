import assert from "node:assert/strict";
import test from "node:test";
import {
  alignDiffSegments,
  buildCliCommand,
  buildPluginMenuTree,
  clampViewport,
  computeBlockLayout,
  computeEventLayout,
  computeStateDeltaClient,
  computeTopologyLayout,
  deriveCiGateVerdict,
  deriveSummaryVerdict,
  escapePreviewText,
  formatCiGateMarkdown,
  laneColorForActor,
  matchPaletteQuery,
  shortDigest,
  tokenizeFormalLine,
  tokenizeRfspecLine,
  triggerReasonPresentation,
  validateCounterfactualPatchForm,
  validatePluginPanelPayload,
  verdictPresentation,
} from "../workbench/studio_core.js";
import { SpringCamera, stepSpring } from "../workbench/camera.js";
import {
  activatePanel,
  getPresetTree,
  insertPanel,
  listAllPanels,
  removePanel,
  reorderTab,
  updateSplitRatio,
} from "../workbench/dock.js";

test("verdictPresentation never hides gaps or truncations", () => {
  assert.equal(verdictPresentation("satisfied", false, false).label, "SATISFIED");
  assert.equal(verdictPresentation("satisfied", true, false).label, "INCONCLUSIVE_DUE_TO_GAP");
  assert.equal(verdictPresentation("satisfied", false, true).label, "INCONCLUSIVE_DUE_TO_GAP");
  assert.equal(verdictPresentation("satisfied", false, false, true).label, "INCONCLUSIVE_DUE_TO_GAP");
  assert.equal(verdictPresentation("satisfied", false, false, true).tone, "warn");
  assert.equal(verdictPresentation("inconclusive_due_to_gap", true, false).tone, "warn");
  const vl = verdictPresentation("violated", false, false, true);
  assert.equal(vl.label, "VIOLATED");
  assert.match(vl.detail, /lossy/i);
  const v = verdictPresentation("violated", true, false);
  assert.equal(v.label, "VIOLATED");
  assert.match(v.detail, /gap/i);
  assert.equal(verdictPresentation("", false, false).label, "NO_MONITOR");
  assert.equal(verdictPresentation("satisfied", false, false).icon, "✓");
  assert.equal(verdictPresentation("violated", false, false).icon, "✕");
  assert.equal(verdictPresentation("inconclusive_due_to_gap", true, false).icon, "▲");
});

test("buildCliCommand selects deterministic CLI command per state", () => {
  assert.equal(
    buildCliCommand("fail.rftf", "spec.json", "", "pass.rftf", "diff"),
    "replayfold diff-cpg pass.rftf fail.rftf"
  );
  assert.equal(
    buildCliCommand("fail.rftf", "spec.json", "fail.rfbundle", "", "timeline"),
    "replayfold bundle-verify fail.rfbundle --require-causal-order"
  );
  assert.equal(
    buildCliCommand("fail.rftf", "spec.json", "", "", "timeline"),
    "replayfold check-cpg fail.rftf --spec spec.json --enforce-causal-order"
  );
  assert.equal(
    buildCliCommand("large.rftf", "", "", "", "timeline"),
    "replayfold studio-summary large.rftf"
  );
  assert.equal(buildCliCommand("", "", "", "", "timeline"), "");
});

test("shortDigest and escapePreviewText handle edge cases", () => {
  assert.equal(shortDigest("abcdef0123456789", 8), "abcdef01");
  assert.equal(shortDigest("", 8), "—");
  assert.equal(escapePreviewText(null), "");
  assert.equal(escapePreviewText("<script>alert(1)</script>"), "<script>alert(1)</script>");
});

test("clampViewport bounds zoom and panX", () => {
  const lo = clampViewport(-999, 0.01, 10, 500);
  assert.equal(lo.zoom, 0.2);
  assert.equal(lo.panX, -60);
  const hi = clampViewport(999999, 100, 10, 500);
  assert.equal(hi.zoom, 64);
  assert.ok(hi.panX > 0);
});

test("computeBlockLayout culls off-screen blocks and preserves gap/fault flags", () => {
  const blocks = [
    { leaf_index: "0", start_pos: "0", event_count: "64", state_hash: "111122223333", actors: ["1"], has_gap: false, has_fault: false },
    { leaf_index: "1", start_pos: "64", event_count: "64", state_hash: "aaaabbbbcccc", actors: ["1", "2"], has_gap: true, has_fault: true },
    { leaf_index: "2", start_pos: "128", event_count: "64", state_hash: "ddddeeeeffff", actors: ["2"], has_gap: false, has_fault: false },
  ];
  const layout = computeBlockLayout(blocks, ["1", "2"], { width: 260, baseUnitW: 110, zoom: 1, panX: 0 });
  assert.equal(layout.rects.length, 2);
  assert.equal(layout.rects[1].hasGap, true);
  assert.equal(layout.rects[1].hasFault, true);
  assert.equal(layout.rects[1].hashPrefix, "aaaabbbb");
});

test("computeEventLayout sorts 64-bit actors numerically and highlights backward causal cone", () => {
  const events = [
    { event_id: "10", actor_id: "9007199254740993", pos: "0", kind: "checkpoint", deps: [] },
    { event_id: "11", actor_id: "2", pos: "1", kind: "discontinuity_gap", deps: ["10"] },
    { event_id: "12", actor_id: "2", pos: "2", kind: "op", deps: ["10", "11"] },
  ];
  const mon = { first_violating_event_id: "12", backward_cone_ids: ["10", "11", "12"] };
  const layout = computeEventLayout(events, mon, { width: 900 });
  assert.deepEqual(layout.actors, ["2", "9007199254740993"]);
  assert.equal(layout.nodes[1].isGap, true);
  assert.equal(layout.nodes[2].isViolating, true);
  assert.equal(layout.edges.filter((e) => e.inCone).length, 3);
});

test("alignDiffSegments formats ranges canonically", () => {
  const segs = alignDiffSegments({ ranges: [{ start: "4", count: "2" }, { start: "12", count: "1" }] });
  assert.deepEqual(segs, [
    { index: 0, start: "4", count: "2" },
    { index: 1, start: "12", count: "1" },
  ]);
  assert.deepEqual(alignDiffSegments(null), []);
});

test("verdictPresentation promotes CONFLICT ahead of all other states", () => {
  const c = verdictPresentation("satisfied", false, false, false, true);
  assert.equal(c.label, "CONFLICT");
  assert.equal(c.tone, "conflict");
  assert.equal(c.icon, "◆");
});

test("laneColorForActor returns deterministic dark/light colors", () => {
  const gwDark = laneColorForActor("gateway", 0, "dark");
  const gwLight = laneColorForActor("gateway", 0, "light");
  assert.notEqual(gwDark, gwLight);
  assert.equal(laneColorForActor("message_hub", 99, "dark"), laneColorForActor("message_hub", 0, "dark"));
  assert.match(laneColorForActor("unknown_actor", 3, "dark"), /^#[0-9A-F]{6}$/);
});

test("buildPluginMenuTree builds nested submenus strictly from plugin manifests", () => {
  const tree = buildPluginMenuTree([
    {
      id: "io.replayfold.cppcheck",
      name: "Cppcheck",
      runtime: "jsonrpc_process",
      enabled: true,
      ui: {
        menus: [{ path: "Plugins/Static Analysis/Cppcheck", command: "cppcheck.import_xml", context: "global" }],
        commands: [{ id: "cppcheck.import_xml", title: "Import XML", capability: "read_trace" }],
      },
    },
    {
      id: "io.replayfold.protocol-decoder",
      name: "Protocol Decoder",
      runtime: "native_c_abi",
      enabled: true,
      ui: {
        menus: [{ path: "Plugins/Decoders/Wire32 & FIX", command: "decode", context: "event" }],
        commands: [{ id: "decode", title: "Decode", capability: "decode_payload" }],
      },
    },
  ]);
  assert.ok(tree.children.has("Static Analysis"));
  assert.ok(tree.children.has("Decoders"));
  const dec = tree.children.get("Decoders").items[0];
  assert.equal(dec.pluginId, "io.replayfold.protocol-decoder");
  assert.equal(dec.runtime, "native_c_abi");
  assert.equal(dec.commandId, "decode");
  assert.equal(buildPluginMenuTree([]).items.length, 0);
});

test("computeTopologyLayout orders distributed exchange services left-to-right", () => {
  const lay = computeTopologyLayout(
    {
      nodes: [
        { id: "4", label: "risk_service", event_count: 5 },
        { id: "1", label: "gateway", event_count: 4 },
        { id: "3", label: "matching_core", event_count: 6 },
        { id: "2", label: "message_hub", event_count: 8 },
      ],
      edges: [
        { src: "1", dst: "2", count: 4 },
        { src: "2", dst: "3", count: 4 },
        { src: "3", dst: "4", count: 4 },
      ],
    },
    800,
    260
  );
  assert.deepEqual(
    lay.nodes.map((n) => n.label),
    ["gateway", "message_hub", "matching_core", "risk_service"]
  );
  assert.ok(lay.nodes[0].x < lay.nodes[1].x && lay.nodes[1].x < lay.nodes[2].x && lay.nodes[2].x < lay.nodes[3].x);
  assert.equal(lay.edges.length, 3);
});

test("validatePluginPanelPayload normalizes diagnostics, timeseries, table, and kv payloads", () => {
  const diag = validatePluginPanelPayload("diagnostics", {
    findings: [{ id: "nullPointer", severity: "error", msg: "Null deref", file: "a.cpp", line: 12 }],
  });
  assert.equal(diag.kind, "diagnostics");
  assert.equal(diag.items[0].status, "violated");
  assert.equal(diag.items[0].location.line, 12);

  const ts = validatePluginPanelPayload("timeseries", { series: [{ rss_bytes: 1024 }, { rss_bytes: 2048 }] });
  assert.equal(ts.kind, "timeseries");
  assert.equal(ts.samples.length, 2);

  const tbl = validatePluginPanelPayload("table", { events: [{ seq: 1, op: "fsync", path: "wal.db", bytes: 4096, latency_us: 120, status: 0 }] });
  assert.equal(tbl.kind, "table");
  assert.equal(tbl.rows[0].op, "fsync");

  const kv = validatePluginPanelPayload("kv_inspector", { protocol: "wire32", ok: true });
  assert.equal(kv.kind, "kv_inspector");
  assert.equal(kv.groups[0].entries[0].key, "protocol");
});

test("tokenizeFormalLine highlights TLA+ and SMT-LIB2 keywords and comments", () => {
  const tlaCom = tokenizeFormalLine("\\* safety invariant", "tla");
  assert.equal(tlaCom[0].cls, "syn-com");
  const tlaKw = tokenizeFormalLine("THEOREM Spec == Init", "tla");
  assert.ok(tlaKw.some((t) => t.cls === "syn-kw" && t.text === "THEOREM"));
  const smtKw = tokenizeFormalLine("(set-logic QF_LIA)", "smt");
  assert.ok(smtKw.some((t) => t.cls === "syn-kw" && t.text === "QF_LIA"));
});

test("SpringCamera converges critically damped and snaps under reduced motion", () => {
  const s = stepSpring(0, 0, 100, 14, 0.016);
  assert.ok(s.pos > 0 && s.pos < 100);
  const cam = new SpringCamera({ panX: 0, zoom: 1, reducedMotion: false });
  cam.jumpTo(400, 2, 14);
  let active = true;
  for (let i = 0; i < 120 && active; ++i) {
    active = cam.step(0.016);
  }
  assert.equal(active, false);
  assert.ok(Math.abs(cam.panX - 400) < 0.5);
  assert.ok(Math.abs(cam.zoom - 2) < 0.02);

  cam.setReducedMotion(true);
  cam.jumpTo(123, 3.5);
  assert.equal(cam.panX, 123);
  assert.ok(Math.abs(cam.zoom - 3.5) < 1e-6);
});

test("dock layout engine handles presets, insert, activate, reorder, split ratio, and remove", () => {
  const fault = getPresetTree("fault");
  const initialPanels = listAllPanels(fault);
  assert.ok(initialPanels.includes("timeline"));
  assert.ok(initialPanels.includes("terminal"));
  assert.equal(new Set(initialPanels).size, initialPanels.length);

  const dist = getPresetTree("distributed");
  const distPanels = listAllPanels(dist);
  assert.equal(new Set(distPanels).size, distPanels.length);
  assert.ok(distPanels.includes("services"));
  assert.ok(distPanels.includes("protocol"));

  const moved = insertPanel(fault, "git", "center", "right");
  assert.ok(listAllPanels(moved).includes("git"));
  const act = activatePanel(moved, "diff");
  assert.equal(act.found, true);

  const reordered = reorderTab(act.tree, "center", "diff", -1);
  assert.ok(listAllPanels(reordered).includes("diff"));

  const resized = updateSplitRatio(reordered, "root", 0.99);
  assert.equal(resized.ratio, 0.86);

  const pruned = removePanel(resized, "git");
  assert.equal(listAllPanels(pruned).includes("git"), false);
});

test("deriveSummaryVerdict promotes HTTP 422 errors and spec/rule/event mismatches to CONFLICT", () => {
  const errV = deriveSummaryVerdict(null, "bundle CRC mismatch");
  assert.equal(errV.label, "CONFLICT");
  assert.match(errV.detail, /CRC mismatch/);

  const specMismatch = deriveSummaryVerdict({
    trace: { merkle_root: "aaa", saw_gap: false, saw_truncation: false, lossy: false },
    monitor: { status: "satisfied", spec_hash: "111", first_violating_rule_id: "", first_violating_event_id: "0" },
    bundle: { verified: true, trace_merkle_root: "aaa", monitor_status: "satisfied", spec_hash: "222", first_violating_rule_id: "", first_violating_event_id: "0" },
  });
  assert.equal(specMismatch.label, "CONFLICT");

  const ruleMismatch = deriveSummaryVerdict({
    trace: { merkle_root: "aaa" },
    monitor: { status: "violated", spec_hash: "111", first_violating_rule_id: "rule_a", first_violating_event_id: "3" },
    bundle: { verified: true, trace_merkle_root: "aaa", monitor_status: "violated", spec_hash: "111", first_violating_rule_id: "rule_b", first_violating_event_id: "3" },
  });
  assert.equal(ruleMismatch.label, "CONFLICT");

  const lossyTrace = deriveSummaryVerdict({
    trace: { merkle_root: "aaa", lossy: true },
    monitor: { status: "satisfied", spec_hash: "111" },
  });
  assert.equal(lossyTrace.label, "INCONCLUSIVE_DUE_TO_GAP");
});

test("M17 triggerReasonPresentation, computeStateDeltaClient, and validateCounterfactualPatchForm", () => {
  assert.equal(triggerReasonPresentation("monitor_violated").shortTag, "MON");
  assert.equal(triggerReasonPresentation("latency_spike").shortTag, "LAT");
  assert.equal(triggerReasonPresentation("host_trigger").shortTag, "HOST");
  assert.equal(triggerReasonPresentation("operator_trigger").shortTag, "OPR");
  assert.equal(triggerReasonPresentation("weird").key, "unknown");

  const deltas = computeStateDeltaClient('{"size":1,"old":9}', '{"size":5,"extra":"ok"}');
  assert.equal(deltas.length, 3);
  assert.equal(deltas.find((d) => d.key === "extra").kind, "added");
  assert.equal(deltas.find((d) => d.key === "old").kind, "removed");
  assert.equal(deltas.find((d) => d.key === "size").kind, "changed");

  assert.equal(validateCounterfactualPatchForm({ target_event_id: "0", action: "drop" }).ok, false);
  assert.equal(validateCounterfactualPatchForm({ target_event_id: "3", action: "delay_skew_ms", value: "abc" }).ok, false);
  assert.equal(validateCounterfactualPatchForm({ target_event_id: "3", action: "mutate_payload", payload_json: "{bad" }).ok, false);
  const ok = validateCounterfactualPatchForm({ target_event_id: "3", action: "delay_skew_ms", value: "50" });
  assert.equal(ok.ok, true);
  assert.equal(ok.patch.value, 50);
});

test("M18 tokenizeRfspecLine, deriveCiGateVerdict, formatCiGateMarkdown, matchPaletteQuery, and presets", () => {
  const toks = tokenizeRfspecLine('invariant q_ok: state.size <= 4 # bound');
  assert.ok(toks.some((t) => t.cls === "syn-kw" && t.text === "invariant"));
  assert.ok(toks.some((t) => t.cls === "syn-op" && t.text === "<="));
  assert.ok(toks.some((t) => t.cls === "syn-num" && t.text === "4"));
  assert.ok(toks.some((t) => t.cls === "syn-com" && t.text.startsWith("#")));
  const tempToks = tokenizeRfspecLine("conservation c: state.a == state.b + state.c");
  assert.ok(tempToks.some((t) => t.cls === "syn-kw-temporal" && t.text === "conservation"));

  const passV = deriveCiGateVerdict({
    verdict: "PASS",
    baseline_latency: { available: true, p50_us: 100, p99_us: 200 },
    candidate_latency: { available: true, p50_us: 90, p99_us: 240 },
  });
  assert.equal(passV.label, "PASS");
  assert.equal(passV.p50Delta.dir, "down");
  assert.equal(passV.p99Delta.dir, "up");
  assert.equal(passV.p99Delta.pct, 20);

  const gapV = deriveCiGateVerdict({ verdict: "INCONCLUSIVE_DUE_TO_GAP" });
  assert.equal(gapV.label, "GAP BLOCKED");
  assert.equal(gapV.tone, "tone-warn");

  const md = formatCiGateMarkdown({ verdict: "FAIL", baseline_label: "a", candidate_label: "b", diff_segments: 2 });
  assert.match(md, /ReplayFold CI Regression Gate: \*\*FAIL\*\*/);

  const matched = matchPaletteQuery("chaos", [
    { label: "Bounded Queue Fault", detail: "queue" },
    { label: "Chaos Explorer (PCT)", detail: "explore" },
  ]);
  assert.equal(matched.length, 1);
  assert.deepEqual(matched[0].ranges, [[0, 5]]);

  for (const preset of ["fault", "distributed", "formal", "compact"]) {
    const panels = listAllPanels(getPresetTree(preset));
    assert.ok(panels.includes("chaos"), `missing chaos in ${preset}`);
    assert.ok(panels.includes("rfspec"), `missing rfspec in ${preset}`);
    assert.ok(panels.includes("gate"), `missing gate in ${preset}`);
  }
});
