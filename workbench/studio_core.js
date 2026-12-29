/*
 * Pure deterministic layout, LOD, causal-cone, diff-alignment, topology,
 * plugin-menu, and declarative-panel helpers for ReplayFold Workbench.
 * Compatible with both browser ES modules and Node --test.
 */

export function shortDigest(hex, n = 10) {
  if (typeof hex !== "string" || hex.length === 0) {
    return "—";
  }
  return hex.slice(0, n);
}

export function verdictPresentation(
  status,
  sawGap = false,
  sawTruncation = false,
  lossy = false,
  conflict = false
) {
  if (conflict || status === "conflict") {
    return {
      key: "conflict",
      label: "CONFLICT",
      icon: "◆",
      svgIcon: "diff",
      tone: "conflict",
      detail: "Trace, specification, or .rfbundle binding hash mismatch detected.",
    };
  }
  if (status === "violated") {
    return {
      key: "violated",
      label: "VIOLATED",
      icon: "✕",
      svgIcon: "violation",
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
      svgIcon: "gap-warning",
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
      svgIcon: "satisfied",
      tone: "ok",
      detail: "Zero violations, zero gaps, and zero relevant truncations.",
    };
  }
  return {
    key: "unknown",
    label: "NO_MONITOR",
    icon: "○",
    svgIcon: "info",
    tone: "muted",
    detail: "Select a monitor spec JSON or verified .rfbundle to evaluate invariants.",
  };
}

export function deriveSummaryVerdict(summary, summaryError = null) {
  if (summaryError) {
    return {
      key: "conflict",
      label: "CONFLICT",
      icon: "◆",
      svgIcon: "diff",
      tone: "conflict",
      detail: String(summaryError),
    };
  }
  const mon = summary?.monitor || null;
  const bnd = summary?.bundle || null;
  const tr = summary?.trace || null;
  const conflict = Boolean(
    bnd &&
      ((bnd.verified === false && bnd.error_code) ||
        (mon && bnd.monitor_status && mon.status && bnd.monitor_status !== mon.status) ||
        (mon && bnd.spec_hash && mon.spec_hash && bnd.spec_hash !== mon.spec_hash) ||
        (mon &&
          bnd.first_violating_rule_id !== undefined &&
          mon.first_violating_rule_id !== undefined &&
          bnd.first_violating_rule_id !== mon.first_violating_rule_id) ||
        (mon &&
          bnd.first_violating_event_id !== undefined &&
          mon.first_violating_event_id !== undefined &&
          String(bnd.first_violating_event_id) !== String(mon.first_violating_event_id)) ||
        (tr && bnd.trace_merkle_root && tr.merkle_root && bnd.trace_merkle_root !== tr.merkle_root))
  );
  const status = mon?.status || bnd?.monitor_status || "";
  const sawGap = Boolean(mon?.saw_gap || tr?.saw_gap || bnd?.saw_gap);
  const sawTrunc = Boolean(mon?.saw_truncation || tr?.saw_truncation || bnd?.saw_truncation);
  const lossy = Boolean(tr?.lossy || tr?.lossy_folded || bnd?.lossy || bnd?.lossy_folded);
  return verdictPresentation(status, sawGap, sawTrunc, lossy, conflict);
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

export const LANE_PALETTE_DARK = Object.freeze([
  "#60A5FA",
  "#2DD4BF",
  "#818CF8",
  "#FBBF24",
  "#FB923C",
  "#C084FC",
  "#A3E635",
  "#F472B6",
]);

export const LANE_PALETTE_LIGHT = Object.freeze([
  "#1D4ED8",
  "#0F766E",
  "#4338CA",
  "#B45309",
  "#C2410C",
  "#7E22CE",
  "#4D7C0F",
  "#BE185D",
]);

const KNOWN_SERVICE_INDEX = Object.freeze({
  gateway: 0,
  message_hub: 1,
  matching_core: 2,
  risk_service: 3,
  prod: 4,
  cons: 5,
  w1: 6,
  w2: 7,
  w3: 6,
  w4: 7,
});

export function laneColorForActor(label, fallbackIndex = 0, theme = "dark") {
  const pal = theme === "light" ? LANE_PALETTE_LIGHT : LANE_PALETTE_DARK;
  const key = String(label ?? "").toLowerCase();
  const idx = Object.prototype.hasOwnProperty.call(KNOWN_SERVICE_INDEX, key)
    ? KNOWN_SERVICE_INDEX[key]
    : Math.abs(fallbackIndex) % pal.length;
  return pal[idx];
}

export function computeBlockLayout(blocks, actors, opts = {}) {
  const laneH = opts.laneHeight ?? 62;
  const topPad = opts.topPad ?? 48;
  const leftPad = opts.leftPad ?? 124;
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
  const topPad = opts.topPad ?? 48;
  const leftPad = opts.leftPad ?? 124;
  const zoom = opts.zoom ?? 1;
  const panX = opts.panX ?? 0;
  const width = opts.width ?? 1000;
  const stepW = Math.max(18, 76 * zoom);

  const actorSet = new Set();
  for (const ev of events) {
    actorSet.add(String(ev.actor_id));
  }
  const actors = [...actorSet].sort((a, b) => {
    try {
      const na = BigInt(a);
      const nb = BigInt(b);
      return na < nb ? -1 : na > nb ? 1 : 0;
    } catch {
      return a.localeCompare(b);
    }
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

export function buildCliCommand(
  tracePath,
  specPath,
  bundlePath,
  diffBasePath = "",
  activeTab = "timeline"
) {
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

export function buildPluginMenuTree(plugins) {
  const root = { label: "Plugins", children: new Map(), items: [] };
  const safePlugins = Array.isArray(plugins) ? plugins : [];
  for (const plugin of safePlugins) {
    if (!plugin || !plugin.ui || !Array.isArray(plugin.ui.menus)) {
      continue;
    }
    const cmdsById = new Map();
    for (const c of plugin.ui.commands || []) {
      cmdsById.set(c.id, c);
    }
    for (const menu of plugin.ui.menus) {
      const rawPath = String(menu.path || "");
      const parts = rawPath.split("/").filter((s) => s.length > 0 && s !== "Plugins");
      if (parts.length === 0) {
        continue;
      }
      let cur = root;
      for (let i = 0; i < parts.length - 1; ++i) {
        const seg = parts[i];
        if (!cur.children.has(seg)) {
          cur.children.set(seg, { label: seg, children: new Map(), items: [] });
        }
        cur = cur.children.get(seg);
      }
      const cmdDef = cmdsById.get(menu.command) || {
        id: menu.command,
        title: menu.command,
        capability: "",
      };
      cur.items.push({
        label: parts[parts.length - 1],
        pluginId: plugin.id,
        pluginName: plugin.name,
        runtime: plugin.runtime,
        enabled: Boolean(plugin.enabled),
        commandId: cmdDef.id,
        commandTitle: cmdDef.title,
        capability: cmdDef.capability,
        context: menu.context || "global",
        shortcut: menu.shortcut || "",
      });
    }
  }
  return root;
}

const ORDERED_EXCHANGE = ["gateway", "message_hub", "matching_core", "risk_service"];

export function computeTopologyLayout(topology, width = 800, height = 280) {
  const rawNodes = Array.isArray(topology?.nodes) ? topology.nodes : [];
  const rawEdges = Array.isArray(topology?.edges) ? topology.edges : [];
  const isExchange = rawNodes.every((n) => ORDERED_EXCHANGE.includes(String(n.label).toLowerCase())) && rawNodes.length >= 2;
  const sorted = [...rawNodes].sort((a, b) => {
    if (isExchange) {
      return (
        ORDERED_EXCHANGE.indexOf(String(a.label).toLowerCase()) -
        ORDERED_EXCHANGE.indexOf(String(b.label).toLowerCase())
      );
    }
    return String(a.id).localeCompare(String(b.id), undefined, { numeric: true });
  });
  const count = Math.max(1, sorted.length);
  const vertical = width < 440;
  const padX = Math.min(90, width * 0.14);
  const spanX = Math.max(120, width - padX * 2);
  const padY = 38;
  const spanY = Math.max(90, height - padY * 2);
  const cy = height * 0.5;
  const nodes = sorted.map((n, i) => {
    const x = vertical ? width * 0.5 : count === 1 ? width * 0.5 : padX + (i / (count - 1)) * spanX;
    const y = vertical
      ? count === 1
        ? cy
        : padY + (i / (count - 1)) * spanY
      : count <= 4
        ? cy
        : i % 2 === 0
          ? height * 0.34
          : height * 0.66;
    return {
      id: String(n.id),
      label: String(n.label || `actor_${n.id}`),
      eventCount: Number(n.event_count || 0),
      hasFault: Boolean(n.has_fault),
      hasGap: Boolean(n.has_gap),
      x,
      y,
      colorIndex: i,
    };
  });
  const byId = new Map(nodes.map((n) => [n.id, n]));
  const edges = [];
  for (const e of rawEdges) {
    const src = byId.get(String(e.src));
    const dst = byId.get(String(e.dst));
    if (!src || !dst || src.id === dst.id) continue;
    edges.push({
      srcId: src.id,
      dstId: dst.id,
      x1: src.x,
      y1: src.y,
      x2: dst.x,
      y2: dst.y,
      count: Number(e.count || 0),
      hasFault: Boolean(e.has_fault),
      hasGap: Boolean(e.has_gap),
    });
  }
  return { nodes, edges };
}

export function validatePluginPanelPayload(panelType, result) {
  if (!result || typeof result !== "object") {
    return { kind: "kv_inspector", groups: [{ label: "Result", entries: [{ key: "value", value: String(result ?? "null") }] }] };
  }
  if (panelType === "diagnostics" && Array.isArray(result.findings)) {
    return {
      kind: "diagnostics",
      items: result.findings.slice(0, 256).map((f, i) => ({
        id: String(f.id || f.unique || i),
        status: String(f.severity || f.kind || "info").toLowerCase().includes("err") || String(f.kind || "").toLowerCase().includes("race")
          ? "violated"
          : "inconclusive_due_to_gap",
        code: String(f.id || f.kind || f.cwe || "finding"),
        message: String(f.msg || f.what || ""),
        location: f.file ? { path: String(f.file), line: Number(f.line || 0), col: Number(f.column || 0) } : null,
      })),
    };
  }
  if (panelType === "timeseries" && Array.isArray(result.series)) {
    return {
      kind: "timeseries",
      samples: result.series.slice(0, 128),
    };
  }
  if (panelType === "table" && Array.isArray(result.events)) {
    return {
      kind: "table",
      columns: ["seq", "op", "path", "bytes", "latency_us", "status"],
      rows: result.events.slice(0, 256).map((r) => ({
        seq: String(r.seq ?? ""),
        op: String(r.op ?? ""),
        path: String(r.path ?? ""),
        bytes: String(r.bytes ?? ""),
        latency_us: String(r.latency_us ?? ""),
        status: String(r.status ?? ""),
      })),
      summary: result.latency_us || null,
    };
  }
  const entries = [];
  for (const [k, v] of Object.entries(result)) {
    entries.push({
      key: k,
      value: typeof v === "object" && v !== null ? JSON.stringify(v) : String(v ?? ""),
      mono: true,
    });
  }
  return { kind: "kv_inspector", groups: [{ label: "Plugin Output", entries }] };
}

export function tokenizeFormalLine(line, lang = "tla") {
  const s = String(line ?? "");
  const trimmed = s.trimStart();
  if ((lang === "tla" && trimmed.startsWith("\\*")) || (lang === "smt" && trimmed.startsWith(";"))) {
    return [{ cls: "syn-com", text: s }];
  }
  const kwSet =
    lang === "smt"
      ? new Set(["set-logic", "declare-const", "declare-fun", "assert", "check-sat", "push", "pop", "and", "or", "not", "Int", "Bool", "QF_LIA"])
      : new Set(["MODULE", "EXTENDS", "VARIABLE", "VARIABLES", "CONSTANT", "CONSTANTS", "THEOREM", "Init", "Next", "Spec", "IF", "THEN", "ELSE", "LET", "IN", "TRUE", "FALSE"]);
  const tokens = [];
  const re = /("(?:\\.|[^"\\])*")|(\b[A-Za-z_][A-Za-z0-9_-]*\b)|(\b\d+\b)/g;
  let last = 0;
  let m;
  while ((m = re.exec(s)) !== null) {
    if (m.index > last) {
      tokens.push({ cls: "", text: s.slice(last, m.index) });
    }
    if (m[1]) {
      tokens.push({ cls: "syn-str", text: m[1] });
    } else if (m[2] && kwSet.has(m[2])) {
      tokens.push({ cls: "syn-kw", text: m[2] });
    } else if (m[3]) {
      tokens.push({ cls: "syn-num", text: m[3] });
    } else {
      tokens.push({ cls: "", text: m[0] });
    }
    last = re.lastIndex;
  }
  if (last < s.length) {
    tokens.push({ cls: "", text: s.slice(last) });
  }
  return tokens;
}

export function binarySearchStartIndex(items, minX) {
  let lo = 0;
  let hi = items.length;
  while (lo < hi) {
    const mid = (lo + hi) >>> 1;
    if (items[mid].x + items[mid].w < minX) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

export function triggerReasonPresentation(reason) {
  const key = String(reason || "").toLowerCase();
  if (key === "monitor_violated") {
    return { key: "monitor_violated", shortTag: "MON", label: "Monitor Violated", icon: "violation", glyph: "✕" };
  }
  if (key === "latency_spike") {
    return { key: "latency_spike", shortTag: "LAT", label: "Latency Spike", icon: "clock", glyph: "▲" };
  }
  if (key === "host_trigger") {
    return { key: "host_trigger", shortTag: "HOST", label: "Host API Trigger", icon: "bolt", glyph: "◆" };
  }
  if (key === "operator_trigger") {
    return { key: "operator_trigger", shortTag: "OPR", label: "Operator Trigger", icon: "flag", glyph: "●" };
  }
  return {
    key: "unknown",
    shortTag: "TRG",
    label: reason ? `Unknown Trigger (${reason})` : "Trigger",
    icon: "gap-warning",
    glyph: "▲",
  };
}

export function computeStateDeltaClient(prevStateStr, curStateStr) {
  let prevObj = null;
  let curObj = null;
  try {
    if (typeof prevStateStr === "string" && prevStateStr.trim().startsWith("{")) {
      const p = JSON.parse(prevStateStr);
      if (p && typeof p === "object" && !Array.isArray(p)) prevObj = p;
    }
  } catch {
    prevObj = null;
  }
  try {
    if (typeof curStateStr === "string" && curStateStr.trim().startsWith("{")) {
      const c = JSON.parse(curStateStr);
      if (c && typeof c === "object" && !Array.isArray(c)) curObj = c;
    }
  } catch {
    return [];
  }
  if (!curObj) return [];
  const deltas = [];
  const keys = [...new Set([...(prevObj ? Object.keys(prevObj) : []), ...Object.keys(curObj)])].sort();
  for (const k of keys) {
    const hasP = prevObj !== null && Object.prototype.hasOwnProperty.call(prevObj, k);
    const hasC = Object.prototype.hasOwnProperty.call(curObj, k);
    if (!hasP && hasC) {
      deltas.push({ key: k, kind: "added", before: "", after: JSON.stringify(curObj[k]) });
    } else if (hasP && !hasC) {
      deltas.push({ key: k, kind: "removed", before: JSON.stringify(prevObj[k]), after: "" });
    } else {
      const ps = JSON.stringify(prevObj[k]);
      const cs = JSON.stringify(curObj[k]);
      if (ps !== cs) {
        deltas.push({ key: k, kind: "changed", before: ps, after: cs });
      }
    }
  }
  return deltas;
}

export function validateCounterfactualPatchForm(form) {
  const tid = String(form?.target_event_id ?? "").trim();
  if (!/^[1-9][0-9]*$/.test(tid)) {
    return { ok: false, error: "target_event_id must be a positive decimal integer." };
  }
  const action = String(form?.action ?? "");
  const allowed = new Set(["drop", "duplicate", "delay_skew_ms", "inject_error", "override_rng", "mutate_payload"]);
  if (!allowed.has(action)) {
    return { ok: false, error: `unsupported patch action: ${action}` };
  }
  const patch = { target_event_id: tid, action };
  if (action === "delay_skew_ms" || action === "override_rng") {
    const raw = String(form?.value ?? "").trim();
    if (!/^-?(0|[1-9][0-9]*)$/.test(raw)) {
      return { ok: false, error: "value must be a strict decimal integer." };
    }
    patch.value = Number(raw);
    if (!Number.isSafeInteger(patch.value)) {
      return { ok: false, error: "value exceeds safe JS integer range." };
    }
  } else if (action === "inject_error") {
    const code = String(form?.error_code ?? "EIO").trim() || "EIO";
    if (code.length > 64) {
      return { ok: false, error: "error_code must be <= 64 characters." };
    }
    patch.error_code = code;
  } else if (action === "mutate_payload") {
    const rawJson = String(form?.payload_json ?? "").trim();
    if (!rawJson) {
      return { ok: false, error: "payload_json is required for mutate_payload." };
    }
    let parsed;
    try {
      parsed = JSON.parse(rawJson);
    } catch {
      return { ok: false, error: "payload_json must be valid RFC 8259 JSON." };
    }
    if (!parsed || typeof parsed !== "object") {
      return { ok: false, error: "payload_json must be a JSON object or array." };
    }
    patch.payload = parsed;
    if (form?.target_field && ["input", "output", "state"].includes(form.target_field)) {
      patch.target_field = form.target_field;
    }
  }
  return { ok: true, patch };
}

const RFSPEC_KW = new Set([
  "spec",
  "invariant",
  "contract",
  "on",
  "pre",
  "post",
  "per_actor",
  "require_all",
  "strict",
  "same_step",
  "scope",
  "and",
  "or",
  "not",
  "true",
  "false",
  "has",
  "enqueue",
  "dequeue",
  "write",
  "read",
  "key",
  "value",
  "version",
  "when",
]);
const RFSPEC_TEMPORAL = new Set([
  "always",
  "eventually_within",
  "precedes",
  "since",
  "monotonic",
  "conservation",
  "fifo",
  "linearizable",
]);

export function tokenizeRfspecLine(line) {
  const s = String(line ?? "");
  const out = [];
  let i = 0;
  while (i < s.length) {
    const ch = s[i];
    if (ch === "#" || (ch === "/" && s[i + 1] === "/")) {
      out.push({ cls: "syn-com", text: s.slice(i) });
      break;
    }
    if (ch === '"') {
      let j = i + 1;
      while (j < s.length) {
        if (s[j] === "\\" && j + 1 < s.length) {
          j += 2;
          continue;
        }
        if (s[j] === '"') {
          j += 1;
          break;
        }
        j += 1;
      }
      out.push({ cls: "syn-str", text: s.slice(i, j) });
      i = j;
      continue;
    }
    if (ch >= "0" && ch <= "9") {
      let j = i + 1;
      while (j < s.length && s[j] >= "0" && s[j] <= "9") j += 1;
      out.push({ cls: "syn-num", text: s.slice(i, j) });
      i = j;
      continue;
    }
    const two = s.slice(i, i + 2);
    if (["==", "!=", "<=", ">=", "->", "=>", "&&", "||"].includes(two)) {
      out.push({ cls: "syn-op", text: two });
      i += 2;
      continue;
    }
    if ("<>!+-:".includes(ch)) {
      out.push({ cls: "syn-op", text: ch });
      i += 1;
      continue;
    }
    if ((ch >= "a" && ch <= "z") || (ch >= "A" && ch <= "Z") || ch === "_") {
      let j = i + 1;
      while (
        j < s.length &&
        ((s[j] >= "a" && s[j] <= "z") ||
          (s[j] >= "A" && s[j] <= "Z") ||
          (s[j] >= "0" && s[j] <= "9") ||
          s[j] === "_")
      ) {
        j += 1;
      }
      const word = s.slice(i, j);
      if (RFSPEC_TEMPORAL.has(word)) out.push({ cls: "syn-kw-temporal", text: word });
      else if (RFSPEC_KW.has(word)) out.push({ cls: "syn-kw", text: word });
      else out.push({ cls: "", text: word });
      i = j;
      continue;
    }
    out.push({ cls: "", text: ch });
    i += 1;
  }
  return out;
}

export function deriveCiGateVerdict(report) {
  if (!report || typeof report !== "object") {
    return {
      verdict: "NONE",
      label: "NO GATE",
      glyph: "○",
      tone: "tone-muted",
      p50Delta: null,
      p99Delta: null,
    };
  }
  const v = String(report.verdict || "").toUpperCase();
  const baseLat = report.baseline_latency || {};
  const candLat = report.candidate_latency || {};
  const calcDelta = (bVal, cVal) => {
    if (!baseLat.available || !candLat.available) return null;
    const b = Number(bVal || 0);
    const c = Number(cVal || 0);
    const diff = c - b;
    const pct = b > 0 ? Math.round((diff * 1000) / b) / 10 : 0;
    const dir = diff > 0 ? "up" : diff < 0 ? "down" : "flat";
    const arrow = diff > 0 ? "▲" : diff < 0 ? "▼" : "=";
    return { base: b, cand: c, diff, pct, dir, arrow };
  };
  const p50Delta = calcDelta(baseLat.p50_us, candLat.p50_us);
  const p99Delta = calcDelta(baseLat.p99_us, candLat.p99_us);
  if (v === "PASS") {
    return { verdict: "PASS", label: "PASS", glyph: "✓", tone: "tone-ok", p50Delta, p99Delta };
  }
  if (v === "INCONCLUSIVE_DUE_TO_GAP") {
    return {
      verdict: "INCONCLUSIVE_DUE_TO_GAP",
      label: "GAP BLOCKED",
      glyph: "▲",
      tone: "tone-warn",
      p50Delta,
      p99Delta,
    };
  }
  return { verdict: v || "FAIL", label: "FAIL", glyph: "✕", tone: "tone-danger", p50Delta, p99Delta };
}

export function formatCiGateMarkdown(report) {
  if (!report || typeof report !== "object") return "";
  if (typeof report.markdown === "string" && report.markdown.trim()) {
    return report.markdown;
  }
  const v = String(report.verdict || "UNKNOWN");
  return [
    `### ReplayFold CI Regression Gate: **${v}**`,
    "",
    `- Baseline: \`${report.baseline_label || "baseline"}\` (${report.baseline_events ?? 0} events)`,
    `- Candidate: \`${report.candidate_label || "candidate"}\` (${report.candidate_events ?? 0} events)`,
    `- Monitor: \`${report.monitor_status || "unknown"}\``,
    `- Diff Segments: ${report.diff_segments ?? 0}`,
  ].join("\n");
}

export function matchPaletteQuery(query, items) {
  const q = String(query ?? "").trim().toLowerCase();
  const safe = Array.isArray(items) ? items : [];
  if (!q) {
    return safe.map((it) => ({ item: it, ranges: [] }));
  }
  const out = [];
  for (const it of safe) {
    const label = String(it?.label ?? "");
    const detail = String(it?.detail ?? "");
    const lowL = label.toLowerCase();
    const idx = lowL.indexOf(q);
    if (idx >= 0) {
      out.push({ item: it, score: idx === 0 ? 100 : 60, ranges: [[idx, idx + q.length]] });
    } else if (detail.toLowerCase().includes(q)) {
      out.push({ item: it, score: 25, ranges: [] });
    }
  }
  out.sort((a, b) => b.score - a.score);
  return out;
}
