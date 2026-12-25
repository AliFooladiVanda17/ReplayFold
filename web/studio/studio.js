import {
  alignDiffSegments,
  buildCliCommand,
  clampViewport,
  computeBlockLayout,
  computeEventLayout,
  escapePreviewText,
  shortDigest,
  verdictPresentation,
} from "/studio_core.js";

const state = {
  artifacts: [],
  tracePath: "",
  specPath: "",
  bundlePath: "",
  diffBasePath: "",
  activePreset: "",
  summary: null,
  blocksPayload: null,
  blocksPage: 0,
  expandedEvents: null,
  expandedCrossEdges: [],
  expandedRangeStart: 0,
  selectedEvent: null,
  selectedBlock: null,
  diffPayload: null,
  diffIndex: 0,
  activeTab: "timeline",
  inspectorOpen: true,
  busyCount: 0,
  panX: 0,
  zoom: 1,
  lastQueryMs: 0,
  lastRenderMs: 0,
  lastPrimitives: 0,
  blockRects: [],
  eventNodes: [],
};

const el = (id) => document.getElementById(id);

function themeColors() {
  const cs = getComputedStyle(document.documentElement);
  return {
    bg: cs.getPropertyValue("--surface").trim(),
    surfaceAlt: cs.getPropertyValue("--surface-alt").trim(),
    surfaceElev: cs.getPropertyValue("--surface-elev").trim(),
    border: cs.getPropertyValue("--border").trim(),
    borderStrong: cs.getPropertyValue("--border-strong").trim(),
    text: cs.getPropertyValue("--text").trim(),
    muted: cs.getPropertyValue("--muted").trim(),
    accent: cs.getPropertyValue("--accent").trim(),
    accentBg: cs.getPropertyValue("--accent-bg").trim(),
    ok: cs.getPropertyValue("--ok").trim(),
    warn: cs.getPropertyValue("--warn").trim(),
    danger: cs.getPropertyValue("--danger").trim(),
    cone: cs.getPropertyValue("--cone").trim(),
  };
}

function setBusy(delta) {
  state.busyCount = Math.max(0, state.busyCount + delta);
  const chip = el("loadingChip");
  const busy = state.busyCount > 0;
  chip.hidden = !busy;
  el("verdictBanner").setAttribute("aria-busy", busy ? "true" : "false");
}

async function apiGet(url) {
  setBusy(1);
  const t0 = performance.now();
  try {
    const resp = await fetch(url, { headers: { Accept: "application/json" } });
    const data = await resp.json();
    state.lastQueryMs = Math.round((performance.now() - t0) * 10) / 10;
    if (!resp.ok && !data.command) {
      throw new Error(
        data.diagnostic?.message || data.message || data.error || `HTTP ${resp.status}`
      );
    }
    return data;
  } finally {
    setBusy(-1);
  }
}

async function copyText(btn, text) {
  if (!text) return;
  const orig = btn.textContent;
  let ok = false;
  try {
    if (navigator.clipboard && navigator.clipboard.writeText) {
      await navigator.clipboard.writeText(text);
      ok = true;
    }
  } catch (_) {
    ok = false;
  }
  if (!ok) {
    const ta = document.createElement("textarea");
    ta.value = text;
    ta.setAttribute("readonly", "");
    ta.style.position = "fixed";
    ta.style.left = "-9999px";
    document.body.appendChild(ta);
    ta.select();
    try {
      ok = Boolean(document.execCommand("copy"));
    } catch (_e) {
      ok = false;
    }
    document.body.removeChild(ta);
  }
  btn.textContent = ok ? "Copied!" : "Copy failed";
  window.setTimeout(() => {
    btn.textContent = orig;
  }, 1200);
}

function setKvList(node, entries) {
  node.textContent = "";
  for (const [k, v] of entries) {
    const dt = document.createElement("dt");
    dt.textContent = k;
    const dd = document.createElement("dd");
    dd.textContent = escapePreviewText(v);
    node.appendChild(dt);
    node.appendChild(dd);
  }
}

function populateSelect(sel, items, emptyLabel) {
  sel.textContent = "";
  const optEmpty = document.createElement("option");
  optEmpty.value = "";
  optEmpty.textContent = emptyLabel;
  sel.appendChild(optEmpty);
  for (const it of items) {
    const opt = document.createElement("option");
    opt.value = it.path;
    opt.textContent = `${it.path} (${it.kind}, ${it.bytes} B)`;
    sel.appendChild(opt);
  }
}

function updateStatusBar() {
  el("statNodes").textContent = `DOM nodes: ${document.getElementsByTagName("*").length}`;
  el("statCanvas").textContent = `Canvas primitives: ${state.lastPrimitives}`;
  const evCount =
    state.summary?.trace?.event_count ?? state.summary?.bundle?.trace_event_count ?? "0";
  el("statEvents").textContent = `Events: ${evCount}`;
  el("statLatency").textContent = `Last query: ${state.lastQueryMs} ms`;
  el("statRender").textContent = `Render: ${state.lastRenderMs} ms`;
}

function updatePresetButtons() {
  for (const btn of document.querySelectorAll(".preset-bar [data-preset]")) {
    btn.classList.toggle("active", btn.dataset.preset === state.activePreset);
  }
}

function clearDiffState(
  message = "Select a Diff Baseline (or click Pass-vs-Fail Diff above) to run Merkle Diff."
) {
  state.diffPayload = null;
  state.diffIndex = 0;
  el("diffStats").textContent = message;
  el("diffRangesList").textContent = "";
  el("diffBaseSnapshot").textContent = "—";
  el("diffCandSnapshot").textContent = "—";
  el("prevDiffBtn").disabled = true;
  el("nextDiffBtn").disabled = true;
  renderDiff();
}

function viewportMetrics() {
  if (state.expandedEvents) {
    return { totalUnits: Math.max(1, state.expandedEvents.length), unitW: 72 };
  }
  const blockCount = state.blocksPayload?.blocks?.length || 1;
  return { totalUnits: Math.max(1, blockCount), unitW: 116 };
}

function applyViewport(nextPanX, nextZoom) {
  const m = viewportMetrics();
  const c = clampViewport(
    nextPanX,
    nextZoom,
    m.totalUnits,
    el("timelineCanvas").clientWidth || 960,
    m.unitW
  );
  state.panX = c.panX;
  state.zoom = c.zoom;
}

function collapseToBlocks() {
  state.expandedEvents = null;
  state.expandedCrossEdges = [];
  state.expandedRangeStart = 0;
  state.selectedEvent = null;
  state.panX = 0;
  el("collapseFoldBtn").disabled = true;
  el("timelineMeta").textContent =
    "Click any folded block pill to expand its events on demand. Drag or use Arrow keys to pan, +/- to zoom, i for Inspector, ? for Legend.";
  renderInspector();
  renderTimeline();
}

function renderBanner() {
  const banner = el("verdictBanner");
  const mon = state.summary?.monitor;
  const bun = state.summary?.bundle;
  const tr = state.summary?.trace;
  const status = mon?.status || bun?.monitor_status || "";
  const sawGap = Boolean(mon?.saw_gap || bun?.saw_gap || tr?.saw_gap);
  const sawTrunc = Boolean(mon?.saw_truncation || bun?.saw_truncation || tr?.saw_truncation);
  const isLossy = Boolean(tr?.lossy);
  const vp = verdictPresentation(status, sawGap, sawTrunc, isLossy);
  let badgeLabel = `${vp.icon} ${vp.label}`;
  let tone = vp.tone;
  let detail = mon?.first_violation_reason
    ? `${vp.detail} Rule ${mon.first_violating_rule_id}: ${mon.first_violation_reason}`
    : vp.detail;
  const hasTraceBundleMismatch =
    Boolean(tr && tr.format !== "none" && bun) &&
    (tr.trace_id !== bun.trace_id ||
      tr.event_count !== bun.trace_event_count ||
      tr.merkle_root !== bun.trace_merkle_root);
  const hasMonitorBundleConflict =
    Boolean(mon && bun) &&
    (mon.spec_hash !== bun.spec_hash || mon.status !== bun.monitor_status);
  if (hasMonitorBundleConflict && mon.status !== bun.monitor_status) {
    badgeLabel = "◆ CONFLICT";
    tone = "conflict";
    detail = `Monitor (${mon.status}) and .rfbundle (${bun.monitor_status}) disagree.`;
  } else if (hasMonitorBundleConflict) {
    if (tone !== "danger") {
      badgeLabel = "◆ CONFLICT";
      tone = "conflict";
    }
    detail += " [Warning: monitor spec_hash differs from .rfbundle spec_hash.]";
  }
  if (isLossy) {
    if (tone === "ok") {
      badgeLabel = "▲ INCONCLUSIVE_DUE_TO_GAP";
      tone = "warn";
    }
    detail += " [Warning: trace is lossy-folded; monitor certification disallowed.]";
  }
  if (hasTraceBundleMismatch) {
    if (tone === "ok") {
      badgeLabel = "◆ MISMATCH";
      tone = "conflict";
    }
    detail +=
      " [Warning: selected trace and .rfbundle do not match in trace_id/event_count/merkle_root.]";
  }
  banner.className = `verdict-banner tone-${tone}`;
  el("verdictBadge").textContent = badgeLabel;
  el("verdictText").textContent = detail;
  const canJump = status === "violated" && (mon?.first_violating_event_id || "0") !== "0";
  el("jumpViolationBtn").disabled = !canJump;
  el("collapseFoldBtn").disabled = !state.expandedEvents;
}

function renderInspector() {
  const tr = state.summary?.trace;
  const bun = state.summary?.bundle;
  const mon = state.summary?.monitor;
  const root = tr?.merkle_root || bun?.trace_merkle_root || "";
  el("copyRootBtn").disabled = !root;
  if (tr || bun) {
    const entries = [
      ["trace", state.tracePath || "—"],
      ["format", tr?.format || bun?.trace_format || "—"],
      ["events", tr?.event_count || bun?.trace_event_count || "0"],
      ["merkle_root", shortDigest(root, 14)],
      ["saw_gap", String(Boolean(tr?.saw_gap || bun?.saw_gap || mon?.saw_gap))],
    ];
    if (state.blocksPayload) {
      entries.push(["leaves", String(state.blocksPayload.leaf_count ?? "0")]);
      entries.push(["block_size", String(state.blocksPayload.block_events ?? "0")]);
    }
    setKvList(el("inspectorArtifact"), entries);
  } else {
    setKvList(el("inspectorArtifact"), [["status", "No artifact loaded"]]);
  }

  if (state.selectedEvent) {
    const ev = state.selectedEvent;
    setKvList(el("inspectorSelection"), [
      ["event_id", ev.event_id],
      ["actor / seq", `${ev.actor_id} / ${ev.seq_in_actor}`],
      ["kind / op", `${ev.kind} · ${ev.op_truncated ? `${ev.op}…` : ev.op}`],
      ["deps", (ev.deps || []).join(", ") || "none"],
      ["gap", ev.gap ? `${ev.gap.reason} (${ev.gap.dropped_count})` : "none"],
    ]);
    el("inspectorPayload").textContent =
      `STATE: ${ev.state || "(empty)"}\n` +
      `INPUT: ${ev.input || "(empty)"}\n` +
      `OUTPUT: ${ev.output || "(empty)"}`;
  } else if (state.selectedBlock) {
    const r = state.selectedBlock;
    setKvList(el("inspectorSelection"), [
      ["leaf_index", r.leafIndex],
      ["start_pos", r.startPos],
      ["event_count", r.eventCount],
      ["hash_prefix", r.hashPrefix],
      ["flags", `${r.hasFault ? "FAULT " : ""}${r.hasGap ? "GAP " : ""}${r.hasTruncation ? "TRUNC" : ""}`.trim() || "clean"],
    ]);
    el("inspectorPayload").textContent = "Click this folded block pill to expand its events.";
  } else {
    setKvList(el("inspectorSelection"), [["selection", "None"]]);
    el("inspectorPayload").textContent =
      "Click a folded block pill or event node to inspect details.";
  }

  const cli = buildCliCommand(
    state.tracePath,
    state.specPath,
    state.bundlePath,
    state.diffBasePath,
    state.activeTab
  );
  el("inspectorCli").textContent = cli || "—";
  el("copyCliBtn").disabled = !cli;
}

function renderCauseAndBundlePanels() {
  const mon = state.summary?.monitor;
  const trace = state.summary?.trace;
  if (mon) {
    setKvList(el("monitorSummary"), [
      ["status", mon.status],
      ["spec_id", mon.spec_id],
      ["spec_hash", shortDigest(mon.spec_hash, 20)],
      ["saw_gap", String(mon.saw_gap)],
      ["saw_truncation", String(mon.saw_truncation)],
      ["gap_events", mon.gap_events],
      ["dropped_events", mon.dropped_events],
      ["truncated_events", mon.truncated_events],
      ["causal_order_checked", String(mon.causal_order_checked)],
      ["causal_order_valid", String(mon.causal_order_valid)],
      ["first_violating_rule_id", mon.first_violating_rule_id || "—"],
      ["first_violating_event_id", mon.first_violating_event_id || "—"],
      ["first_violating_step", mon.first_violating_step || "—"],
      ["cone_truncated", String(mon.cone_truncated)],
      ["cone_gap_obscured", String(mon.cone_gap_obscured)],
    ]);
    const coneIds = mon.backward_cone_ids || [];
    if (mon.first_violating_event_id && mon.first_violating_event_id !== "0") {
      el("coneNotice").textContent = mon.cone_gap_obscured
        ? `Cone contains ${coneIds.length} event(s); WARNING: gap or missing dep obscures full causality.`
        : `Cone contains ${coneIds.length} event(s) leading to violation ${mon.first_violating_event_id}.`;
    } else if (mon.status === "inconclusive_due_to_gap" || mon.saw_gap || mon.saw_truncation) {
      el("coneNotice").textContent =
        `No concrete violation cone — verdict is INCONCLUSIVE_DUE_TO_GAP (gap_events=${mon.gap_events}, dropped_events=${mon.dropped_events}, truncated_events=${mon.truncated_events}).`;
    } else {
      el("coneNotice").textContent = "No violation detected; backward causal cone is empty.";
    }
    const list = el("coneList");
    list.textContent = "";
    for (const id of coneIds) {
      const li = document.createElement("li");
      li.textContent = `event_id=${id}`;
      list.appendChild(li);
    }
  } else {
    setKvList(el("monitorSummary"), [
      ["trace_format", trace?.format || "none"],
      ["event_count", trace?.event_count || "0"],
      ["merkle_root", shortDigest(trace?.merkle_root, 20)],
      ["saw_gap", String(Boolean(trace?.saw_gap))],
      ["saw_truncation", String(Boolean(trace?.saw_truncation))],
    ]);
    el("coneNotice").textContent = "No monitor spec evaluated yet.";
    el("coneList").textContent = "";
  }

  const bun = state.summary?.bundle;
  if (bun) {
    setKvList(el("bundleDetail"), [
      ["verified", String(bun.verified)],
      ["trace_format", bun.trace_format],
      ["trace_id", bun.trace_id],
      ["trace_event_count", bun.trace_event_count],
      ["monitor_status", bun.monitor_status],
      ["monitor_rechecked", String(bun.monitor_rechecked)],
      ["causal_order_checked", String(bun.causal_order_checked)],
      ["minimized", String(bun.minimized)],
      ["saw_gap", String(bun.saw_gap)],
      ["saw_truncation", String(bun.saw_truncation)],
      ["spec_id", bun.spec_id],
      ["spec_hash", bun.spec_hash],
      ["trace_merkle_root", bun.trace_merkle_root],
      ["binding_hash (0x08)", bun.binding_hash],
      ["first_violating_rule", bun.first_violating_rule_id || "—"],
      ["first_violating_event", bun.first_violating_event_id || "0"],
    ]);
    el("copyBundleHashBtn").disabled = !bun.binding_hash;
    el("tlaPreviewBox").textContent = bun.tla_preview
      ? bun.tla_preview + (bun.tla_truncated ? "\n... [truncated at 16 KiB]" : "")
      : "—";
    el("copyTlaBtn").disabled = !bun.tla_preview;
    el("smtPreviewBox").textContent = bun.smt_preview
      ? bun.smt_preview + (bun.smt_truncated ? "\n... [truncated at 16 KiB]" : "")
      : "—";
    el("copySmtBtn").disabled = !bun.smt_preview;
  } else {
    setKvList(el("bundleDetail"), [["status", "No .rfbundle selected"]]);
    el("copyBundleHashBtn").disabled = true;
    el("copyTlaBtn").disabled = true;
    el("copySmtBtn").disabled = true;
    el("tlaPreviewBox").textContent = "—";
    el("smtPreviewBox").textContent = "—";
  }
}

function renderEventDetail(ev) {
  state.selectedEvent = ev;
  if (!ev) {
    setKvList(el("eventDetail"), [["status", "None selected"]]);
    el("eventPayloadBox").textContent = "Select an event in the timeline view.";
    renderInspector();
    return;
  }
  state.selectedBlock = null;
  setKvList(el("eventDetail"), [
    ["pos", ev.pos],
    ["event_id", ev.event_id],
    ["actor_id", ev.actor_id],
    ["seq_in_actor", ev.seq_in_actor],
    ["kind", ev.kind],
    ["clock_tag", ev.clock_tag],
    ["op", ev.op_truncated ? `${ev.op} [truncated]` : ev.op],
    ["deps", (ev.deps || []).join(", ") || "none"],
    ["capture_truncated", String(ev.truncated)],
    [
      "preview_truncated",
      `in=${Boolean(ev.input_truncated)} out=${Boolean(ev.output_truncated)} state=${Boolean(ev.state_truncated)}`,
    ],
    ["gap", ev.gap ? `${ev.gap.reason} (dropped=${ev.gap.dropped_count})` : "none"],
  ]);
  el("eventPayloadBox").textContent =
    `INPUT${ev.input_truncated ? " [PREVIEW TRUNCATED AT 1024 B]" : ""}:\n${ev.input || "(empty)"}\n\n` +
    `OUTPUT${ev.output_truncated ? " [PREVIEW TRUNCATED AT 1024 B]" : ""}:\n${ev.output || "(empty)"}\n\n` +
    `STATE${ev.state_truncated ? " [PREVIEW TRUNCATED AT 1024 B]" : ""}:\n${ev.state || "(empty)"}`;
  renderInspector();
}

function drawRoundedRect(ctx, x, y, w, h, radius) {
  const r = Math.min(radius, w / 2, h / 2);
  ctx.beginPath();
  ctx.moveTo(x + r, y);
  ctx.lineTo(x + w - r, y);
  ctx.quadraticCurveTo(x + w, y, x + w, y + r);
  ctx.lineTo(x + w, y + h - r);
  ctx.quadraticCurveTo(x + w, y + h, x + w - r, y + h);
  ctx.lineTo(x + r, y + h);
  ctx.quadraticCurveTo(x, y + h, x, y + h - r);
  ctx.lineTo(x, y + r);
  ctx.quadraticCurveTo(x, y, x + r, y);
  ctx.closePath();
}

function drawHatch(ctx, x, y, w, h, color) {
  ctx.save();
  drawRoundedRect(ctx, x, y, w, h, 5);
  ctx.clip();
  ctx.strokeStyle = color;
  ctx.lineWidth = 1.2;
  ctx.globalAlpha = 0.42;
  for (let d = -h; d < w + h; d += 10) {
    ctx.beginPath();
    ctx.moveTo(x + d, y);
    ctx.lineTo(x + d + h, y + h);
    ctx.stroke();
  }
  ctx.restore();
}

function drawArrow(ctx, x1, y1, x2, y2, color, lineWidth) {
  ctx.save();
  ctx.strokeStyle = color;
  ctx.fillStyle = color;
  ctx.lineWidth = lineWidth;
  ctx.beginPath();
  ctx.moveTo(x1, y1);
  ctx.lineTo(x2, y2);
  ctx.stroke();
  const angle = Math.atan2(y2 - y1, x2 - x1);
  const headLen = 7;
  const tx = x2 - Math.cos(angle) * 9;
  const ty = y2 - Math.sin(angle) * 9;
  ctx.beginPath();
  ctx.moveTo(tx, ty);
  ctx.lineTo(tx - headLen * Math.cos(angle - 0.45), ty - headLen * Math.sin(angle - 0.45));
  ctx.lineTo(tx - headLen * Math.cos(angle + 0.45), ty - headLen * Math.sin(angle + 0.45));
  ctx.closePath();
  ctx.fill();
  ctx.restore();
}

function renderTimeline() {
  const t0 = performance.now();
  const canvas = el("timelineCanvas");
  const dpr = window.devicePixelRatio || 1;
  const w = Math.max(320, canvas.clientWidth || 960);
  const h = Math.max(240, canvas.clientHeight || 492);
  canvas.width = Math.floor(w * dpr);
  canvas.height = Math.floor(h * dpr);
  const ctx = canvas.getContext("2d");
  ctx.scale(dpr, dpr);

  const c = themeColors();
  ctx.fillStyle = c.bg;
  ctx.fillRect(0, 0, w, h);
  let primitives = 1;

  const drawHeaderAndLanes = (actors, leftPad, topPad, laneH, rulerLabel) => {
    ctx.fillStyle = c.surfaceElev;
    ctx.fillRect(0, 0, w, topPad);
    ctx.strokeStyle = c.borderStrong;
    ctx.beginPath();
    ctx.moveTo(0, topPad);
    ctx.lineTo(w, topPad);
    ctx.stroke();
    ctx.fillStyle = c.muted;
    ctx.font = "600 11px monospace";
    ctx.fillText("ACTOR", 14, 24);
    ctx.fillText(rulerLabel, leftPad + 6, 22);
    primitives += 4;

    actors.forEach((a, i) => {
      const y = topPad + i * laneH;
      ctx.fillStyle = i % 2 === 0 ? c.surfaceAlt : c.bg;
      ctx.fillRect(0, y, w, laneH);
      ctx.strokeStyle = c.border;
      ctx.beginPath();
      ctx.moveTo(0, y + laneH);
      ctx.lineTo(w, y + laneH);
      ctx.stroke();
      ctx.fillStyle = c.text;
      ctx.font = "500 11.5px monospace";
      ctx.fillText(a === "all" ? "all actors" : `actor ${a}`, 14, y + laneH * 0.5 + 4);
      primitives += 3;
    });

    // Actor gutter separator
    ctx.strokeStyle = c.borderStrong;
    ctx.beginPath();
    ctx.moveTo(leftPad - 6, 0);
    ctx.lineTo(leftPad - 6, h);
    ctx.stroke();
    primitives += 1;
  };

  if (state.expandedEvents) {
    const layout = computeEventLayout(state.expandedEvents, state.summary?.monitor, {
      panX: state.panX,
      zoom: state.zoom,
      width: w,
    });
    state.eventNodes = layout.nodes;
    state.blockRects = [];
    el("lodLabel").textContent =
      `LOD: expanded slice (start=${state.expandedRangeStart}, count=${state.expandedEvents.length}, cross_edges=${state.expandedCrossEdges.length})`;

    drawHeaderAndLanes(
      layout.actors,
      layout.leftPad,
      layout.topPad,
      layout.laneH,
      `EVENT TIMELINE — POS ${state.expandedRangeStart}..${state.expandedRangeStart + state.expandedEvents.length - 1}`
    );

    // Subtle vertical position ticks
    ctx.fillStyle = c.muted;
    ctx.font = "10px monospace";
    for (const n of layout.nodes) {
      if (!n.visible) continue;
      if (layout.stepW >= 42 || n.idx % 2 === 0) {
        ctx.strokeStyle = c.border;
        ctx.lineWidth = 0.6;
        ctx.beginPath();
        ctx.moveTo(n.x, layout.topPad);
        ctx.lineTo(n.x, layout.topPad + layout.actors.length * layout.laneH);
        ctx.stroke();
        ctx.fillText(`#${n.pos}`, n.x - 8, layout.topPad - 9);
        primitives += 2;
      }
    }

    // Happens-before edges with arrowheads
    for (const e of layout.edges) {
      drawArrow(ctx, e.x1, e.y1, e.x2, e.y2, e.inCone ? c.cone : c.muted, e.inCone ? 2.4 : 1.25);
      primitives += 2;
    }

    // Crossing edges entering/leaving this expanded range
    if (state.expandedCrossEdges.length > 0) {
      const byId = new Map(layout.nodes.map((n) => [n.eventId, n]));
      ctx.save();
      ctx.setLineDash([5, 3]);
      ctx.strokeStyle = c.accent;
      ctx.lineWidth = 1.4;
      for (const ce of state.expandedCrossEdges) {
        const dstNode = byId.get(String(ce.dst_event_id));
        const srcNode = byId.get(String(ce.src_event_id));
        if (dstNode && !srcNode && dstNode.visible) {
          ctx.beginPath();
          ctx.moveTo(layout.leftPad, dstNode.y - 12);
          ctx.lineTo(dstNode.x, dstNode.y);
          ctx.stroke();
          primitives += 1;
        } else if (srcNode && !dstNode && srcNode.visible) {
          ctx.beginPath();
          ctx.moveTo(srcNode.x, srcNode.y);
          ctx.lineTo(w - 10, srcNode.y + 12);
          ctx.stroke();
          primitives += 1;
        }
      }
      ctx.restore();
    }

    // Event nodes
    for (const n of layout.nodes) {
      if (!n.visible) continue;
      const isSelected = state.selectedEvent && String(state.selectedEvent.event_id) === n.eventId;
      if (isSelected) {
        ctx.strokeStyle = c.text;
        ctx.lineWidth = 2;
        ctx.beginPath();
        ctx.arc(n.x, n.y, 13, 0, Math.PI * 2);
        ctx.stroke();
      }
      if (n.isGap) {
        drawRoundedRect(ctx, n.x - 11, n.y - 17, 22, 34, 4);
        ctx.fillStyle = c.surfaceElev;
        ctx.fill();
        drawHatch(ctx, n.x - 11, n.y - 17, 22, 34, c.warn);
        ctx.strokeStyle = c.warn;
        ctx.lineWidth = 1.8;
        ctx.stroke();
      } else {
        if (n.isViolating) {
          ctx.strokeStyle = c.danger;
          ctx.lineWidth = 2;
          ctx.beginPath();
          ctx.arc(n.x, n.y, 13, 0, Math.PI * 2);
          ctx.stroke();
        }
        ctx.fillStyle = n.isViolating ? c.danger : n.inCone ? c.cone : c.accent;
        ctx.beginPath();
        ctx.arc(n.x, n.y, n.isViolating ? 8.5 : 6.5, 0, Math.PI * 2);
        ctx.fill();
      }
      if (layout.stepW >= 36 || n.isViolating || n.isGap) {
        ctx.fillStyle = c.text;
        ctx.font = n.isViolating ? "700 11px monospace" : "500 10.5px monospace";
        const lbl = n.isViolating ? `✕ e${n.eventId}` : n.isGap ? `▲ e${n.eventId}` : `e${n.eventId}`;
        ctx.fillText(lbl, n.x - 12, n.y - 16);
        if (layout.stepW >= 62 && n.raw.op) {
          ctx.font = "10px monospace";
          const shortOp = n.raw.op.length > 9 ? `${n.raw.op.slice(0, 8)}…` : n.raw.op;
          const tw = ctx.measureText(shortOp).width;
          ctx.fillStyle = c.bg;
          ctx.fillRect(n.x - tw * 0.5 - 3, n.y + 13, tw + 6, 13);
          ctx.fillStyle = c.muted;
          ctx.fillText(shortOp, n.x - tw * 0.5, n.y + 23);
        }
      }
      primitives += 3;
    }
  } else if (state.blocksPayload) {
    const blocks = state.blocksPayload.blocks || [];
    const actors = state.summary?.trace?.actors || [];
    const layout = computeBlockLayout(blocks, actors, {
      panX: state.panX,
      zoom: state.zoom,
      width: w,
    });
    state.blockRects = layout.rects;
    state.eventNodes = [];
    el("lodLabel").textContent =
      `LOD: folded blocks (leaf ${state.blocksPayload.start_leaf}..+${blocks.length} of ${state.blocksPayload.leaf_count}, block_size=${state.blocksPayload.block_events})`;

    drawHeaderAndLanes(
      layout.actors,
      layout.leftPad,
      layout.topPad,
      layout.laneH,
      `FOLDED RFTF BLOCKS — CLICK ANY PILL TO EXPAND (page ${state.blocksPage + 1})`
    );

    for (const r of layout.rects) {
      drawRoundedRect(ctx, r.x, r.y, r.w, r.h, 6);
      ctx.fillStyle = r.hasFault ? c.surfaceElev : c.surfaceAlt;
      ctx.fill();
      if (r.hasGap || r.hasTruncation) {
        drawHatch(ctx, r.x, r.y, r.w, r.h, c.warn);
      }
      ctx.strokeStyle = r.hasFault ? c.danger : r.hasGap ? c.warn : c.accent;
      ctx.lineWidth = r.hasFault || r.hasGap ? 2.2 : 1.25;
      ctx.stroke();

      const badge = r.hasFault ? "✕ " : r.hasGap ? "▲ " : "";
      ctx.fillStyle = c.text;
      ctx.font = "600 11px monospace";
      ctx.fillText(`${badge}#${r.leafIndex}`, r.x + 8, r.y + 18);
      if (r.w >= 76) {
        ctx.fillStyle = c.muted;
        ctx.font = "10px monospace";
        ctx.fillText(`${r.eventCount} ev`, r.x + 8, r.y + 32);
      }
      if (r.h >= 52 && r.w >= 76) {
        ctx.fillStyle = c.muted;
        ctx.font = "10px monospace";
        ctx.fillText(r.hashPrefix, r.x + 8, r.y + 46);
      }
      primitives += 4;
    }
  } else {
    state.blockRects = [];
    state.eventNodes = [];
    el("lodLabel").textContent = "LOD: blocks";
    ctx.fillStyle = c.muted;
    ctx.font = "13px sans-serif";
    ctx.fillText(
      "Choose a sample pill above or open Local File… to render folded blocks and swimlanes.",
      28,
      54
    );
    primitives += 1;
  }

  state.lastPrimitives = primitives;
  state.lastRenderMs = Math.round((performance.now() - t0) * 100) / 100;
  updateStatusBar();
}

function renderDiff() {
  const canvas = el("diffCanvas");
  const dpr = window.devicePixelRatio || 1;
  const w = Math.max(320, canvas.clientWidth || 960);
  const h = Math.max(140, canvas.clientHeight || 168);
  canvas.width = Math.floor(w * dpr);
  canvas.height = Math.floor(h * dpr);
  const ctx = canvas.getContext("2d");
  ctx.scale(dpr, dpr);
  const c = themeColors();
  ctx.fillStyle = c.bg;
  ctx.fillRect(0, 0, w, h);

  const dp = state.diffPayload;
  if (!dp) {
    ctx.fillStyle = c.muted;
    ctx.font = "12.5px sans-serif";
    ctx.fillText(
      "Run Merkle Diff (or click Pass-vs-Fail Diff above) to highlight divergent segments.",
      22,
      52
    );
    return;
  }
  const total = Math.max(1, Number(dp.baseline_events || 1), Number(dp.candidate_events || 1));
  drawRoundedRect(ctx, 24, 38, w - 48, 30, 5);
  ctx.fillStyle = c.surfaceAlt;
  ctx.fill();
  ctx.strokeStyle = c.border;
  ctx.stroke();

  drawRoundedRect(ctx, 24, 98, w - 48, 30, 5);
  ctx.fillStyle = c.surfaceAlt;
  ctx.fill();
  ctx.strokeStyle = c.border;
  ctx.stroke();

  ctx.fillStyle = c.text;
  ctx.font = "600 11px monospace";
  ctx.fillText(
    `BASELINE (${dp.baseline_events} ev)  root=${shortDigest(dp.baseline_root, 16)}`,
    24,
    27
  );
  ctx.fillText(
    `CANDIDATE (${dp.candidate_events} ev) root=${shortDigest(dp.candidate_root, 16)}`,
    24,
    87
  );

  const segs = alignDiffSegments(dp);
  for (const s of segs) {
    const sx = 24 + (Number(s.start) / total) * (w - 48);
    const sw = Math.max(8, (Number(s.count) / total) * (w - 48));
    ctx.fillStyle = s.index === state.diffIndex ? c.danger : c.warn;
    drawRoundedRect(ctx, sx, 38, sw, 30, 4);
    ctx.fill();
    drawRoundedRect(ctx, sx, 98, sw, 30, 4);
    ctx.fill();
  }
  ctx.fillStyle = c.muted;
  ctx.font = "10.5px monospace";
  ctx.fillText(
    `pos 0          selected range: ${segs[state.diffIndex] ? `start=${segs[state.diffIndex].start}, count=${segs[state.diffIndex].count}` : "none"}`,
    24,
    148
  );
  const endLbl = `pos ${Math.max(0, total - 1)}`;
  ctx.fillText(endLbl, w - 24 - ctx.measureText(endLbl).width, 148);
}

async function expandRange(start, count = 128, focusEventId = "") {
  if (!state.tracePath) return;
  try {
    const payload = await apiGet(
      `/api/range?trace=${encodeURIComponent(state.tracePath)}&start=${start}&count=${count}`
    );
    state.expandedEvents = payload.events || [];
    state.expandedCrossEdges = payload.cross_edges || [];
    state.expandedRangeStart = Number(payload.start || start);
    state.selectedBlock = null;
    state.panX = 0;
    el("collapseFoldBtn").disabled = false;
    if (state.expandedEvents.length > 0) {
      const focused =
        focusEventId !== ""
          ? state.expandedEvents.find((ev) => String(ev.event_id) === String(focusEventId))
          : null;
      renderEventDetail(focused || state.expandedEvents[0]);
    } else {
      renderEventDetail(null);
    }
    const crossNote =
      payload.cross_edges_computed === false
        ? " (not computed for raw RFTB)"
        : payload.cross_edges_truncated
          ? " (truncated)"
          : "";
    el("timelineMeta").textContent =
      `Expanded start=${state.expandedRangeStart}, returned=${state.expandedEvents.length}, ` +
      `cross_edges=${state.expandedCrossEdges.length}${crossNote}`;
    renderTimeline();
  } catch (err) {
    el("timelineMeta").textContent = `Range query error: ${err.message || err}`;
  }
}

async function loadSelection(opts = {}) {
  state.tracePath = el("traceSelect").value;
  state.specPath = el("specSelect").value;
  state.bundlePath = el("bundleSelect").value;
  state.diffBasePath = el("diffBaseSelect").value;
  state.expandedEvents = null;
  state.expandedCrossEdges = [];
  state.expandedRangeStart = 0;
  state.selectedEvent = null;
  state.selectedBlock = null;
  state.blocksPage = 0;
  state.panX = 0;
  state.zoom = 1;
  clearDiffState();
  renderEventDetail(null);
  el("timelineMeta").textContent =
    "Click any folded block pill to expand its events on demand. Drag or use Arrow keys to pan, +/- to zoom, i for Inspector, ? for Legend.";

  const qs = new URLSearchParams();
  if (state.tracePath) qs.set("trace", state.tracePath);
  if (state.specPath) qs.set("spec", state.specPath);
  if (state.bundlePath) qs.set("bundle", state.bundlePath);
  if (!state.tracePath && !state.bundlePath) {
    state.summary = null;
    state.blocksPayload = null;
    renderBanner();
    renderCauseAndBundlePanels();
    renderInspector();
    renderTimeline();
    return;
  }
  try {
    state.summary = await apiGet(`/api/summary?${qs.toString()}`);
    if (state.tracePath) {
      state.blocksPayload = await apiGet(
        `/api/blocks?trace=${encodeURIComponent(state.tracePath)}&start_leaf=0&limit=256`
      );
    } else {
      state.blocksPayload = null;
    }
    renderBanner();
    renderCauseAndBundlePanels();
    renderInspector();
    renderTimeline();
    if (opts.runDiffAfter) {
      switchTab("diff");
      await runDiff();
    } else if (opts.jumpViolationAfter) {
      await jumpToFirstViolation();
    }
  } catch (err) {
    state.summary = null;
    state.blocksPayload = null;
    state.expandedEvents = null;
    state.expandedCrossEdges = [];
    state.selectedEvent = null;
    renderCauseAndBundlePanels();
    renderEventDetail(null);
    renderTimeline();
    el("jumpViolationBtn").disabled = true;
    el("collapseFoldBtn").disabled = true;
    el("verdictBanner").className = "verdict-banner tone-danger";
    el("verdictBadge").textContent = "✕ ERROR";
    el("verdictText").textContent = String(err.message || err);
  }
}

async function applyPreset(presetId) {
  const find = (pred) => state.artifacts.find(pred)?.path || "";
  state.activePreset = presetId;
  updatePresetButtons();
  if (presetId === "bq_fault") {
    el("traceSelect").value = find((a) => a.path === "bounded_queue_fail.rftf") || find((a) => a.path === "bounded_queue_fail.rftb");
    el("specSelect").value = find((a) => a.path === "bounded_queue_spec.json");
    el("bundleSelect").value = find((a) => a.path === "bounded_queue_fail.rfbundle");
    el("diffBaseSelect").value = find((a) => a.path === "bounded_queue_pass.rftf");
    switchTab("timeline");
    await loadSelection({ jumpViolationAfter: true });
  } else if (presetId === "diff") {
    el("traceSelect").value = find((a) => a.path === "bounded_queue_fail.rftf");
    el("specSelect").value = find((a) => a.path === "bounded_queue_spec.json");
    el("bundleSelect").value = find((a) => a.path === "bounded_queue_fail.rfbundle");
    el("diffBaseSelect").value = find((a) => a.path === "bounded_queue_pass.rftf");
    await loadSelection({ runDiffAfter: true });
  } else if (presetId === "large") {
    el("traceSelect").value = find((a) => /^large_\d+\.rftf$/i.test(a.path));
    el("specSelect").value = "";
    el("bundleSelect").value = "";
    el("diffBaseSelect").value = "";
    switchTab("timeline");
    await loadSelection();
  } else if (presetId === "gap") {
    el("traceSelect").value = find((a) => a.path === "gap_inconclusive.rftb");
    el("specSelect").value = find((a) => a.path === "legacy_spec.json");
    el("bundleSelect").value = "";
    el("diffBaseSelect").value = "";
    switchTab("timeline");
    await loadSelection();
  }
}

async function runDiff() {
  if (!state.diffBasePath || !state.tracePath) {
    clearDiffState("Select both Trace (candidate) and Diff Baseline.");
    return;
  }
  try {
    const dp = await apiGet(
      `/api/diff?a=${encodeURIComponent(state.diffBasePath)}&b=${encodeURIComponent(state.tracePath)}&max_ranges=256`
    );
    state.diffPayload = dp;
    state.diffIndex = 0;
    const segs = alignDiffSegments(dp);
    el("diffStats").textContent =
      `identical=${dp.identical} · ranges=${segs.length} · comparisons=${dp.node_comparisons} · pruned=${dp.subtrees_pruned}` +
      (dp.truncated ? " [RANGE LIST TRUNCATED]" : "");
    el("prevDiffBtn").disabled = segs.length === 0;
    el("nextDiffBtn").disabled = segs.length === 0;
    const ul = el("diffRangesList");
    ul.textContent = "";
    segs.forEach((s) => {
      const li = document.createElement("li");
      li.textContent = `range #${s.index}: start=${s.start}, count=${s.count}`;
      if (s.index === 0) li.classList.add("selected");
      li.addEventListener("click", () => selectDiffRange(s.index));
      ul.appendChild(li);
    });
    renderDiff();
    if (segs.length > 0) {
      await selectDiffRange(0);
    } else {
      el("diffBaseSnapshot").textContent = "Traces are identical.";
      el("diffCandSnapshot").textContent = "Traces are identical.";
    }
  } catch (err) {
    clearDiffState(`Diff error: ${err.message || err}`);
  }
}

async function selectDiffRange(idx) {
  const segs = alignDiffSegments(state.diffPayload);
  if (segs.length === 0) return;
  state.diffIndex = ((idx % segs.length) + segs.length) % segs.length;
  const seg = segs[state.diffIndex];
  const items = el("diffRangesList").querySelectorAll("li");
  items.forEach((li, i) => li.classList.toggle("selected", i === state.diffIndex));
  renderDiff();
  try {
    const [bRes, cRes] = await Promise.all([
      apiGet(`/api/range?trace=${encodeURIComponent(state.diffBasePath)}&start=${seg.start}&count=1`),
      apiGet(`/api/range?trace=${encodeURIComponent(state.tracePath)}&start=${seg.start}&count=1`),
    ]);
    const formatEventSummary = (ev) => {
      if (!ev) return "(out of range)";
      const truncTags = [];
      if (ev.input_truncated) truncTags.push("input");
      if (ev.output_truncated) truncTags.push("output");
      if (ev.state_truncated) truncTags.push("state");
      if (ev.op_truncated) truncTags.push("op");
      return (
        `pos=${ev.pos} event_id=${ev.event_id} actor=${ev.actor_id} seq=${ev.seq_in_actor} op=${ev.op} kind=${ev.kind}\n` +
        `state: ${ev.state || "(empty)"}\n` +
        `input: ${ev.input || "(empty)"}\n` +
        `output: ${ev.output || "(empty)"}\n` +
        `deps: [${(ev.deps || []).join(", ")}]` +
        (ev.gap ? `\ngap: ${ev.gap.reason} (dropped=${ev.gap.dropped_count})` : "") +
        (ev.truncated ? `\nWARNING: event payload truncated at capture` : "") +
        (truncTags.length > 0 ? `\nWARNING: preview truncated (${truncTags.join(", ")})` : "")
      );
    };
    el("diffBaseSnapshot").textContent = formatEventSummary(bRes.events?.[0]);
    el("diffCandSnapshot").textContent = formatEventSummary(cRes.events?.[0]);
  } catch (err) {
    const msg = String(err.message || err);
    el("diffBaseSnapshot").textContent = msg;
    el("diffCandSnapshot").textContent = msg;
  }
}

function toggleInspector() {
  state.inspectorOpen = !state.inspectorOpen;
  el("timelineGrid").classList.toggle("inspector-collapsed", !state.inspectorOpen);
  el("toggleInspectorBtn").setAttribute("aria-expanded", state.inspectorOpen ? "true" : "false");
  renderTimeline();
}

function switchTab(tab) {
  state.activeTab = tab;
  for (const btn of document.querySelectorAll(".tabs [role=tab]")) {
    const active = btn.dataset.tab === tab;
    btn.setAttribute("aria-selected", active ? "true" : "false");
    el(`panel-${btn.dataset.tab}`).classList.toggle("active", active);
  }
  renderInspector();
  if (tab === "timeline") renderTimeline();
  if (tab === "diff") renderDiff();
}

async function jumpToFirstViolation() {
  const mon = state.summary?.monitor;
  if (!mon || mon.status !== "violated" || !state.tracePath) return;
  const step = Math.max(0, Number(mon.first_violating_step ?? 0));
  const start = Math.max(0, step - 32);
  await expandRange(start, 128, mon.first_violating_event_id);
  switchTab("timeline");
}

function toggleTheme() {
  const root = document.documentElement;
  const next = root.dataset.theme === "dark" ? "light" : "dark";
  root.dataset.theme = next;
  el("themeBtn").textContent = next === "dark" ? "Light" : "Dark";
  try {
    localStorage.setItem("rf_studio_theme", next);
  } catch (_) {}
  renderTimeline();
  renderDiff();
}

function bindEvents() {
  el("loadBtn").addEventListener("click", () => {
    state.activePreset = "";
    updatePresetButtons();
    loadSelection();
  });
  el("toggleFilesBtn").addEventListener("click", () => {
    const drawer = el("fileDrawer");
    const open = drawer.hidden;
    drawer.hidden = !open;
    el("toggleFilesBtn").setAttribute("aria-expanded", open ? "true" : "false");
  });
  el("toggleInspectorBtn").addEventListener("click", toggleInspector);
  el("presetBqFaultBtn").addEventListener("click", () => applyPreset("bq_fault"));
  el("presetDiffBtn").addEventListener("click", () => applyPreset("diff"));
  el("presetLargeBtn").addEventListener("click", () => applyPreset("large"));
  el("presetGapBtn").addEventListener("click", () => applyPreset("gap"));
  el("themeBtn").addEventListener("click", toggleTheme);
  el("helpBtn").addEventListener("click", () => el("helpDialog").showModal());
  el("closeHelpBtn").addEventListener("click", () => el("helpDialog").close());
  el("jumpViolationBtn").addEventListener("click", jumpToFirstViolation);
  el("collapseFoldBtn").addEventListener("click", collapseToBlocks);
  el("runDiffBtn").addEventListener("click", runDiff);
  el("prevDiffBtn").addEventListener("click", () => selectDiffRange(state.diffIndex - 1));
  el("nextDiffBtn").addEventListener("click", () => selectDiffRange(state.diffIndex + 1));

  el("copyRootBtn").addEventListener("click", () => {
    const root = state.summary?.trace?.merkle_root || state.summary?.bundle?.trace_merkle_root || "";
    copyText(el("copyRootBtn"), root);
  });
  el("copyCliBtn").addEventListener("click", () => {
    copyText(el("copyCliBtn"), el("inspectorCli").textContent);
  });
  el("copyBundleHashBtn").addEventListener("click", () => {
    copyText(el("copyBundleHashBtn"), state.summary?.bundle?.binding_hash || "");
  });
  el("copyTlaBtn").addEventListener("click", () => {
    copyText(el("copyTlaBtn"), state.summary?.bundle?.tla_preview || "");
  });
  el("copySmtBtn").addEventListener("click", () => {
    copyText(el("copySmtBtn"), state.summary?.bundle?.smt_preview || "");
  });

  el("zoomInBtn").addEventListener("click", () => {
    applyViewport(state.panX, state.zoom * 1.4);
    renderTimeline();
  });
  el("zoomOutBtn").addEventListener("click", () => {
    applyViewport(state.panX, state.zoom / 1.4);
    renderTimeline();
  });
  el("jumpPosBtn").addEventListener("click", async () => {
    const raw = el("jumpInput").value.trim();
    if (/^\d+$/.test(raw)) {
      await expandRange(Number(raw), 128);
    }
  });
  el("prevPageBtn").addEventListener("click", async () => {
    if (!state.tracePath || state.blocksPage <= 0) return;
    try {
      const nextPage = state.blocksPage - 1;
      const payload = await apiGet(
        `/api/blocks?trace=${encodeURIComponent(state.tracePath)}&start_leaf=${nextPage * 256}&limit=256`
      );
      state.blocksPage = nextPage;
      state.expandedEvents = null;
      state.expandedCrossEdges = [];
      state.blocksPayload = payload;
      el("collapseFoldBtn").disabled = true;
      renderInspector();
      renderTimeline();
    } catch (err) {
      el("timelineMeta").textContent = `Blocks query error: ${err.message || err}`;
    }
  });
  el("nextPageBtn").addEventListener("click", async () => {
    if (!state.tracePath || !state.blocksPayload) return;
    const total = Number(state.blocksPayload.leaf_count || 0);
    if ((state.blocksPage + 1) * 256 >= total) return;
    try {
      const nextPage = state.blocksPage + 1;
      const payload = await apiGet(
        `/api/blocks?trace=${encodeURIComponent(state.tracePath)}&start_leaf=${nextPage * 256}&limit=256`
      );
      state.blocksPage = nextPage;
      state.expandedEvents = null;
      state.expandedCrossEdges = [];
      state.blocksPayload = payload;
      el("collapseFoldBtn").disabled = true;
      renderInspector();
      renderTimeline();
    } catch (err) {
      el("timelineMeta").textContent = `Blocks query error: ${err.message || err}`;
    }
  });

  for (const btn of document.querySelectorAll(".tabs [role=tab]")) {
    btn.addEventListener("click", () => switchTab(btn.dataset.tab));
  }

  const canvas = el("timelineCanvas");
  let dragging = false;
  let dragStartX = 0;
  let dragStartPan = 0;
  let moved = false;
  canvas.addEventListener("mousedown", (e) => {
    dragging = true;
    moved = false;
    dragStartX = e.clientX;
    dragStartPan = state.panX;
  });
  window.addEventListener("mousemove", (e) => {
    if (!dragging) return;
    const dx = e.clientX - dragStartX;
    if (Math.abs(dx) > 4) moved = true;
    applyViewport(dragStartPan - dx, state.zoom);
    renderTimeline();
  });
  window.addEventListener("mouseup", () => {
    dragging = false;
  });
  canvas.addEventListener("click", async (e) => {
    if (moved) return;
    const rect = canvas.getBoundingClientRect();
    const x = e.clientX - rect.left;
    const y = e.clientY - rect.top;
    if (state.expandedEvents) {
      for (const n of state.eventNodes) {
        if (n.visible && Math.hypot(x - n.x, y - n.y) <= 15) {
          renderEventDetail(n.raw);
          el("timelineMeta").textContent =
            `Selected event_id=${n.eventId} (actor ${n.actorId}, kind=${n.raw.kind}). Open tab 4 for full payloads.`;
          renderTimeline();
          return;
        }
      }
    } else {
      for (const r of state.blockRects) {
        if (x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h) {
          state.selectedBlock = r;
          renderInspector();
          await expandRange(Number(r.startPos), Math.min(128, Math.max(1, Number(r.eventCount))));
          return;
        }
      }
    }
  });
  canvas.addEventListener(
    "wheel",
    (e) => {
      e.preventDefault();
      const factor = e.deltaY < 0 ? 1.15 : 1 / 1.15;
      applyViewport(state.panX, state.zoom * factor);
      renderTimeline();
    },
    { passive: false }
  );

  window.addEventListener("resize", () => {
    renderTimeline();
    renderDiff();
  });

  window.addEventListener("keydown", (e) => {
    if (["INPUT", "SELECT", "TEXTAREA"].includes(document.activeElement?.tagName)) return;
    const k = e.key.toLowerCase();
    if (e.key === "1") switchTab("timeline");
    else if (e.key === "2") switchTab("cause");
    else if (e.key === "3") switchTab("diff");
    else if (e.key === "4") switchTab("bundle");
    else if (k === "i") toggleInspector();
    else if (k === "t") toggleTheme();
    else if (e.key === "?") el("helpDialog").open ? el("helpDialog").close() : el("helpDialog").showModal();
    else if (k === "v") jumpToFirstViolation();
    else if (k === "c") collapseToBlocks();
    else if (k === "n" && state.activeTab === "diff") selectDiffRange(state.diffIndex + 1);
    else if (k === "p" && state.activeTab === "diff") selectDiffRange(state.diffIndex - 1);
    else if (e.key === "ArrowRight" || k === "d") {
      applyViewport(state.panX + 80, state.zoom);
      renderTimeline();
    } else if (e.key === "ArrowLeft" || k === "a") {
      applyViewport(state.panX - 80, state.zoom);
      renderTimeline();
    } else if (e.key === "+" || e.key === "=") {
      applyViewport(state.panX, state.zoom * 1.25);
      renderTimeline();
    } else if (e.key === "-") {
      applyViewport(state.panX, state.zoom / 1.25);
      renderTimeline();
    } else if (e.key === "Home") {
      state.panX = 0;
      renderTimeline();
    } else if (e.key === "End") {
      const m = viewportMetrics();
      applyViewport(m.totalUnits * m.unitW * state.zoom, state.zoom);
      renderTimeline();
    }
  });
}

async function init() {
  try {
    const savedTheme = localStorage.getItem("rf_studio_theme");
    if (savedTheme === "light" || savedTheme === "dark") {
      document.documentElement.dataset.theme = savedTheme;
      el("themeBtn").textContent = savedTheme === "dark" ? "Light" : "Dark";
    }
  } catch (_) {}
  bindEvents();
  try {
    const data = await apiGet("/api/artifacts");
    state.artifacts = data.artifacts || [];
    const traces = state.artifacts.filter((a) => a.kind === "trace" || a.kind === "folded");
    const specs = state.artifacts.filter((a) => a.kind === "spec");
    const bundles = state.artifacts.filter((a) => a.kind === "bundle");
    populateSelect(el("traceSelect"), traces, "— none —");
    populateSelect(el("diffBaseSelect"), traces, "— none —");
    populateSelect(el("specSelect"), specs, "— none —");
    populateSelect(el("bundleSelect"), bundles, "— none —");

    // Enable preset pills only when matching artifacts exist in the current root
    const has = (pred) => state.artifacts.some(pred);
    el("presetBqFaultBtn").disabled = !has(
      (a) => a.path === "bounded_queue_fail.rftf" || a.path === "bounded_queue_fail.rftb"
    );
    el("presetDiffBtn").disabled =
      !has((a) => a.path === "bounded_queue_pass.rftf") ||
      !has((a) => a.path === "bounded_queue_fail.rftf");
    el("presetLargeBtn").disabled = !has((a) => /^large_\d+\.rftf$/i.test(a.path));
    el("presetGapBtn").disabled = !has((a) => a.path === "gap_inconclusive.rftb");

    if (!el("presetLargeBtn").disabled) {
      await applyPreset("large");
    } else if (!el("presetBqFaultBtn").disabled) {
      await applyPreset("bq_fault");
    } else if (traces.length > 0) {
      const firstTrace = traces[0].path;
      el("traceSelect").value = firstTrace;
      const stem = firstTrace.replace(/\.(rftb|rftf)$/i, "");
      const matchingBundle = bundles.find((b) => b.path === `${stem}.rfbundle`);
      if (matchingBundle) el("bundleSelect").value = matchingBundle.path;
      await loadSelection();
    } else if (bundles.length > 0) {
      el("bundleSelect").value = bundles[0].path;
      await loadSelection();
    }
  } catch (err) {
    el("verdictText").textContent = `Failed to reach local bridge: ${err.message || err}`;
  }
  updateStatusBar();
}

init();
