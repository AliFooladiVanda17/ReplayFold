import assert from "node:assert/strict";
import test from "node:test";
import {
  alignDiffSegments,
  buildCliCommand,
  clampViewport,
  computeBlockLayout,
  computeEventLayout,
  escapePreviewText,
  shortDigest,
  verdictPresentation,
} from "../web/studio/studio_core.js";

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
