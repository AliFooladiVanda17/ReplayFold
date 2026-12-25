/*
 * Pure deterministic layout, LOD, causal-cone, and diff-alignment helpers for
 * ReplayFold Studio. Compatible with both browser ES modules and Node --test.
 */

export function shortDigest(hex, n = 10) {
  if (typeof hex !== "string" || hex.length === 0) {
    return "—";
  }
  return hex.slice(0, n);
}

export function verdictPresentation(status, sawGap = false, sawTruncation = false, lossy = false) {
  if (status === "violated") {
    return {
      key: "violated",
      label: "VIOLATED",
      icon: "✕",
      tone: "danger",
      detail: sawGap
        ? "Counterexample witnessed (note: discontinuity gap also present)."
        : lossy
          ? "Counterexample witnessed (note: trace is lossy-folded)."
          : "Concrete invariant counterexample witnessed.",
    };
  }
  if (status === "inconclusive_due_to_gap" || sawGap || sawTruncation || lossy) {
    return {
      key: "inconclusive_due_to_gap",
      label: "INCONCLUSIVE_DUE_TO_GAP",
      icon: "▲",
      tone: "warn",
      detail: sawGap
        ? "Dropped-event discontinuity gap prevents complete certification."
        : lossy
          ? "Lossy-folded trace prevents complete certification."
          : "Truncated payload prevents complete certification.",
    };
  }
  if (status === "satisfied") {
    return {
      key: "satisfied",
      label: "SATISFIED",
      icon: "✓",
      tone: "ok",
      detail: "Zero violations, zero gaps, and zero relevant truncations.",
    };
  }
  return {
    key: "unknown",
    label: "NO_MONITOR",
    icon: "○",
    tone: "muted",
    detail: "Select a monitor spec JSON or verified .rfbundle to evaluate invariants.",
  };
}

export function clampViewport(panX, zoom, totalUnits, viewWidth, unitW = 28) {
  const minZoom = 0.2;
  const maxZoom = 64;
  const z = Math.max(minZoom, Math.min(maxZoom, Number.isFinite(zoom) ? zoom : 1));
  const contentW = Math.max(1, totalUnits) * unitW * z;
  const maxPan = Math.max(0, contentW - Math.max(1, viewWidth) + 120);
  const px = Math.max(-60, Math.min(maxPan, Number.isFinite(panX) ? panX : 0));
  return { panX: px, zoom: z };
}

export function computeBlockLayout(blocks, actors, opts = {}) {
  const laneH = opts.laneHeight ?? 62;
  const topPad = opts.topPad ?? 52;
  const leftPad = opts.leftPad ?? 120;
  const baseUnitW = opts.baseUnitW ?? 116;
  const zoom = opts.zoom ?? 1;
  const panX = opts.panX ?? 0;
  const width = opts.width ?? 1000;
  const cellW = Math.max(24, baseUnitW * zoom);

  const actorIndex = new Map();
  const safeActors = Array.isArray(actors) && actors.length > 0 ? actors : ["all"];
  safeActors.forEach((a, i) => actorIndex.set(String(a), i));

  const rects = [];
  for (let i = 0; i < blocks.length; ++i) {
    const b = blocks[i];
    const x = leftPad + i * cellW - panX;
    if (x + cellW < leftPad - 20 || x > width + 20) {
      continue;
    }
    const bActors = Array.isArray(b.actors) && b.actors.length > 0 ? b.actors : [safeActors[0]];
    let firstLane = 0;
    let lastLane = 0;
    const lanes = bActors
      .map((a) => actorIndex.get(String(a)))
      .filter((idx) => typeof idx === "number");
    if (lanes.length > 0) {
      firstLane = Math.min(...lanes);
      lastLane = Math.max(...lanes);
    } else if (safeActors.length > 1) {
      lastLane = safeActors.length - 1;
    }
    const y = topPad + firstLane * laneH + 8;
    const h = Math.max(36, (lastLane - firstLane + 1) * laneH - 16);
    rects.push({
      index: i,
      leafIndex: String(b.leaf_index ?? i),
      startPos: String(b.start_pos ?? "0"),
      eventCount: String(b.event_count ?? "0"),
      hashPrefix: shortDigest(b.state_hash, 8),
      hasGap: Boolean(b.has_gap),
      hasTruncation: Boolean(b.has_truncation),
      hasFault: Boolean(b.has_fault),
      x,
      y,
      w: Math.max(22, cellW - 10),
      h,
      raw: b,
    });
  }
  return {
    actors: safeActors.map(String),
    leftPad,
    topPad,
    laneH,
    cellW,
    rects,
  };
}

export function computeEventLayout(events, monitor, opts = {}) {
  const laneH = opts.laneHeight ?? 62;
  const topPad = opts.topPad ?? 52;
  const leftPad = opts.leftPad ?? 120;
  const zoom = opts.zoom ?? 1;
  const panX = opts.panX ?? 0;
  const width = opts.width ?? 1000;
  const stepW = Math.max(18, 72 * zoom);

  const actorSet = new Set();
  for (const ev of events) {
    actorSet.add(String(ev.actor_id));
  }
  const actors = [...actorSet].sort((a, b) => {
    const na = BigInt(a);
    const nb = BigInt(b);
    return na < nb ? -1 : na > nb ? 1 : 0;
  });
  const actorIndex = new Map();
  actors.forEach((a, i) => actorIndex.set(a, i));

  const coneIds = new Set((monitor?.backward_cone_ids || []).map(String));
  const violatingId = monitor?.first_violating_event_id
    ? String(monitor.first_violating_event_id)
    : "";

  const nodes = [];
  const byEventId = new Map();
  for (let i = 0; i < events.length; ++i) {
    const ev = events[i];
    const eid = String(ev.event_id);
    const aid = String(ev.actor_id);
    const lane = actorIndex.get(aid) ?? 0;
    const x = leftPad + i * stepW + stepW * 0.5 - panX;
    const y = topPad + lane * laneH + laneH * 0.5;
    const node = {
      idx: i,
      eventId: eid,
      actorId: aid,
      pos: String(ev.pos ?? i),
      x,
      y,
      visible: x >= leftPad - 24 && x <= width + 24,
      isGap: ev.kind === "discontinuity_gap",
      isTruncated: Boolean(ev.truncated),
      isViolating: violatingId !== "" && eid === violatingId,
      inCone: coneIds.has(eid),
      raw: ev,
    };
    nodes.push(node);
    byEventId.set(eid, node);
  }

  const edges = [];
  for (const node of nodes) {
    for (const dep of node.raw.deps || []) {
      const src = byEventId.get(String(dep));
      if (!src) {
        continue;
      }
      if (!src.visible && !node.visible) {
        continue;
      }
      edges.push({
        x1: src.x,
        y1: src.y,
        x2: node.x,
        y2: node.y,
        inCone: src.inCone && node.inCone,
        srcId: src.eventId,
        dstId: node.eventId,
      });
    }
  }
  return { actors, leftPad, topPad, laneH, stepW, nodes, edges };
}

export function alignDiffSegments(diffPayload) {
  if (!diffPayload || !Array.isArray(diffPayload.ranges)) {
    return [];
  }
  return diffPayload.ranges.map((r, idx) => ({
    index: idx,
    start: String(r.start ?? "0"),
    count: String(r.count ?? "0"),
  }));
}

export function escapePreviewText(value) {
  if (value === null || value === undefined) {
    return "";
  }
  return String(value);
}

export function buildCliCommand(tracePath, specPath, bundlePath, diffBasePath = "", activeTab = "timeline") {
  if (activeTab === "diff" && diffBasePath && tracePath) {
    return `replayfold diff-cpg ${diffBasePath} ${tracePath}`;
  }
  if (bundlePath) {
    return `replayfold bundle-verify ${bundlePath} --require-causal-order`;
  }
  if (tracePath && specPath) {
    return `replayfold check-cpg ${tracePath} --spec ${specPath} --enforce-causal-order`;
  }
  if (tracePath) {
    return `replayfold studio-summary ${tracePath}`;
  }
  return "";
}
