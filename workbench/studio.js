/*
 * ReplayFold Flagship Dock-Based Engineering Workbench IDE.
 * 100% offline, zero external CDNs, zero innerHTML/eval/unsafe inline HTML.
 */

import { SpringCamera } from "./camera.js";
import {
  LAYOUT_PRESETS,
  activatePanel,
  findPanelLocation,
  firstGroupId,
  getPresetTree,
  insertPanel,
  listAllPanels,
  removePanel,
  reorderTab,
  updateSplitRatio,
} from "./dock.js";
import { clear, el, setGeom, svgEl, text } from "./dom.js";
import { icon } from "./icons.js";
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
} from "./studio_core.js";

const BASE_PANEL_META = Object.freeze({
  explorer: { title: "Explorer", icon: "explorer" },
  services: { title: "Services", icon: "topology" },
  timeline: { title: "Timeline", icon: "timeline" },
  diff: { title: "Diff", icon: "diff" },
  counterfactual: { title: "What-If", icon: "counterfactual-fork" },
  cause: { title: "Causal Cone", icon: "causal-cone" },
  bundle: { title: "Bundle", icon: "bundle" },
  rfspec: { title: ".rfspec", icon: "rfspec" },
  chaos: { title: "Chaos", icon: "chaos-explore" },
  gate: { title: "CI Gate", icon: "ci-gate" },
  inspector: { title: "Inspect", icon: "info" },
  protocol: { title: "Protocol", icon: "protocol" },
  problems: { title: "Problems", icon: "gap-warning" },
  git: { title: "Git", icon: "git-branch" },
  terminal: { title: "Terminal", icon: "terminal" },
});

const SAMPLES = Object.freeze([
  {
    key: "bq_fault",
    label: "Bounded Queue Fault",
    desc: "Invariant violation + backward causal cone + .rfbundle",
    preset: "fault",
    trace: "bounded_queue_fail.rftf",
    spec: "bounded_queue_spec.json",
    bundle: "bounded_queue_fail.rfbundle",
    diffBase: "bounded_queue_pass.rftf",
  },
  {
    key: "exchange",
    label: "4-Service Exchange",
    desc: "Stitched gateway → hub → matching → risk + wire32",
    preset: "distributed",
    trace: "exchange_fault.rftb",
    spec: "risk_spec.json",
    bundle: "exchange_fault.rfbundle",
    diffBase: "exchange_clean.rftb",
  },
  {
    key: "diff",
    label: "Pass-vs-Fail Diff",
    desc: "Sublinear Merkle diff & before/after state snapshots",
    preset: "formal",
    trace: "bounded_queue_fail.rftf",
    spec: "bounded_queue_spec.json",
    bundle: "bounded_queue_fail.rfbundle",
    diffBase: "bounded_queue_pass.rftf",
    focusPanel: "diff",
  },
  {
    key: "large",
    label: "131k Folded Trace",
    desc: "Progressive RFTF v1 LOD blocks & spring camera",
    preset: "fault",
    trace: "large_131072.rftf",
    spec: "",
    bundle: "",
    diffBase: "",
  },
  {
    key: "gap",
    label: "Gap-Inconclusive",
    desc: "Discontinuity gap honesty (INCONCLUSIVE_DUE_TO_GAP)",
    preset: "formal",
    trace: "gap_inconclusive.rftb",
    spec: "legacy_spec.json",
    bundle: "",
    diffBase: "",
  },
  {
    key: "legacy",
    label: "Legacy Conservation",
    desc: "C99/C++11 ledger fault packaged in .rfbundle v1",
    preset: "fault",
    trace: "legacy_fault.rftb",
    spec: "legacy_spec.json",
    bundle: "legacy_fault.rfbundle",
    diffBase: "",
  },
  {
    key: "flight_wrapped",
    label: "Flight Recorder (Wrapped)",
    desc: "Rolling ring dump w/ latency trigger & evicted prefix",
    preset: "fault",
    trace: "flight_wrapped_dump.rftb",
    spec: "",
    bundle: "",
    diffBase: "",
  },
  {
    key: "chaos_explore",
    label: "Chaos Explorer (PCT)",
    desc: "40 seeded schedules, convergence curve & minimized .rfbundle",
    preset: "formal",
    trace: "chaos_minimized.rftb",
    spec: "bounded_queue.rfspec",
    bundle: "chaos_win.rfbundle",
    diffBase: "",
    chaosReport: "explore_report.json",
    focusPanel: "chaos",
  },
  {
    key: "ci_gate_fail",
    label: "CI Regression Gate",
    desc: "Fail-closed baseline vs candidate scorecard + PR Markdown",
    preset: "formal",
    trace: "bounded_queue_fail_lat.rftf",
    spec: "bounded_queue.rfspec",
    bundle: "",
    diffBase: "bounded_queue_pass_lat.rftf",
    focusPanel: "gate",
  },
]);

const state = {
  theme: "dark",
  reducedMotion: window.matchMedia?.("(prefers-reduced-motion: reduce)").matches || false,
  presetKey: "fault",
  layoutTree: getPresetTree("fault"),
  maximizedPanel: null,
  activePanel: "timeline",
  activeSampleKey: "",
  closedStack: [],
  health: {
    terminal_enabled: false,
    plugin_exec_enabled: false,
    counterfactual_enabled: false,
    git_available: false,
    plugin_dirs_count: 0,
  },
  artifacts: [],
  plugins: [],
  pluginErrors: [],
  pluginResults: new Map(),
  tracePath: "",
  specPath: "",
  bundlePath: "",
  diffBasePath: "",
  summary: null,
  summaryError: null,
  blocks: [],
  totalLeaves: 0,
  startLeaf: 0,
  rangeEvents: [],
  rangeStart: 0,
  lodMode: "blocks",
  selectedEvent: null,
  selectedBlock: null,
  diffData: null,
  diffIndex: 0,
  diffSlice: null,
  topology: null,
  serviceFilter: null,
  ttCursorIdx: 0,
  ttPlaying: false,
  ttSpeed: 1,
  ttTimer: 0,
  watchKeys: ["size", "pos", "lat_us"],
  cfTargetEventId: "",
  cfAction: "drop",
  cfIntValue: "50",
  cfErrorCode: "EIO",
  cfPayloadJson: '{"qty":1}',
  cfTargetField: "state",
  cfResult: null,
  cfError: "",
  cfRunning: false,
  protocolResult: null,
  protocolInputHex: "",
  protocolInputText: "",
  protocolContentType: "application/octet-stream",
  gitStatus: null,
  gitLog: [],
  gitDiff: { diff: "", truncated: false },
  terminalStatus: { enabled: false, cwd_name: "workspace", shell: "powershell" },
  terminalToken: "",
  terminalLines: [],
  terminalHistory: [],
  terminalHistIdx: -1,
  terminalRunning: false,
  lastQueryMs: 0,
  lastRenderMs: 0,
  lastPrims: 0,
  fps: 0,
  loading: false,
  toastTimer: 0,
  openMenuKey: null,
  dragPanelId: null,
  dragHoverGroup: null,
  dragHoverZone: null,
  paletteItems: [],
  paletteIdx: 0,
  prevFocus: null,
  chaosData: null,
  chaosAnimStart: 0,
  rfspecData: null,
  gateData: null,
  gateError: "",
  gateLoading: false,
  webgl2Ready: false,
};

const camera = new SpringCamera({ panX: 0, zoom: 1, reducedMotion: state.reducedMotion });
let timelineCanvas = null;
let densityCanvas = null;
let diffCanvas = null;
let topologyCanvas = null;
let chaosCanvas = null;
let dragGhostEl = null;
const canvasSizeCache = new WeakMap();
let panelBodies = new Map();
let dirtyFlags = 0;
const DIRTY_STATIC = 1;
const DIRTY_CAMERA = 2;
const DIRTY_FLOW = 4;
const DIRTY_HOVER = 8;
let rafId = 0;
let lastFrameTs = 0;
let flowPhase = 0;
let pulseRemainingSec = 0;
let hoverPos = { x: -1, y: -1, inside: false };

function triggerFlowPulse(sec = 2.4) {
  if (state.reducedMotion || document.hidden) return;
  pulseRemainingSec = Math.max(pulseRemainingSec, sec);
  requestPaint(DIRTY_FLOW);
}
let lastHit = null;
let hatchCache = { key: "", pattern: null };
let resizeObservers = [];
let toastHideTimer = 0;

function $(id) {
  return document.getElementById(id);
}

function getPanelMeta(panelId) {
  if (BASE_PANEL_META[panelId]) return BASE_PANEL_META[panelId];
  if (panelId.startsWith("plugin:")) {
    const pid = panelId.slice(7);
    const shortNames = {
      "io.replayfold.system-telemetry": "Telemetry",
      "io.replayfold.cppcheck": "Cppcheck",
      "io.replayfold.valgrind": "Valgrind",
      "io.replayfold.filesystem": "I/O Trace",
      "io.replayfold.protocol-decoder": "Protocol",
    };
    const p = state.plugins.find((x) => x.id === pid);
    return { title: shortNames[pid] || (p ? p.name : pid), icon: "plugin" };
  }
  return { title: panelId, icon: "info" };
}

function currentVerdict() {
  return deriveSummaryVerdict(state.summary, state.summaryError);
}

function toast(msg) {
  const box = $("toast");
  clear(box);
  box.append(text(msg));
  box.hidden = false;
  clearTimeout(toastHideTimer);
  toastHideTimer = setTimeout(() => {
    box.hidden = true;
  }, 2400);
}

function copyText(val, label = "Copied") {
  if (!val) return;
  if (navigator.clipboard?.writeText) {
    navigator.clipboard.writeText(val).then(
      () => toast(`${label} to clipboard`),
      () => toast("Clipboard write unavailable")
    );
  } else {
    toast("Clipboard API unavailable");
  }
}

async function apiGet(url) {
  const t0 = performance.now();
  const res = await fetch(url, { credentials: "same-origin" });
  const data = await res.json();
  state.lastQueryMs = Math.round((performance.now() - t0) * 10) / 10;
  return { ok: res.ok, status: res.status, data };
}

async function apiPost(url, body, extraHeaders = {}) {
  const t0 = performance.now();
  const res = await fetch(url, {
    method: "POST",
    credentials: "same-origin",
    headers: {
      "Content-Type": "application/json",
      "X-ReplayFold-Client": "workbench",
      ...extraHeaders,
    },
    body: JSON.stringify(body),
  });
  const ct = (res.headers.get("Content-Type") || "").toLowerCase();
  if (ct.includes("application/x-ndjson")) {
    return { ok: res.ok, status: res.status, response: res };
  }
  const data = await res.json();
  state.lastQueryMs = Math.round((performance.now() - t0) * 10) / 10;
  return { ok: res.ok, status: res.status, data };
}

function setLoading(flag) {
  state.loading = flag;
  const chip = $("sbLoading");
  if (chip) chip.hidden = !flag;
}

function setTheme(theme) {
  state.theme = theme === "light" ? "light" : "dark";
  document.documentElement.dataset.theme = state.theme;
  hatchCache = { key: "", pattern: null };
  updateHeaderChrome();
  requestPaint(DIRTY_STATIC | DIRTY_FLOW);
}

function setReducedMotion(flag) {
  state.reducedMotion = Boolean(flag);
  document.documentElement.dataset.reducedMotion = state.reducedMotion ? "true" : "false";
  camera.setReducedMotion(state.reducedMotion);
  updateHeaderChrome();
  requestPaint(DIRTY_STATIC);
}

function saveLayout() {
  try {
    localStorage.setItem(
      "rf.wb.layout.v3",
      JSON.stringify({ presetKey: state.presetKey, tree: state.layoutTree })
    );
  } catch {
    // Ignore storage quota errors in sandboxed/private profiles.
  }
}

function applyPreset(key) {
  if (!LAYOUT_PRESETS[key]) return;
  state.presetKey = key;
  state.maximizedPanel = null;
  state.layoutTree = getPresetTree(key);
  $("presetSelect").value = key;
  saveLayout();
  renderDock();
  requestPaint(DIRTY_STATIC | DIRTY_CAMERA | DIRTY_FLOW);
}

function focusOrOpenPanel(panelId) {
  if (state.maximizedPanel && state.maximizedPanel !== panelId) {
    state.maximizedPanel = null;
  }
  const act = activatePanel(state.layoutTree, panelId);
  if (act.found) {
    state.layoutTree = act.tree;
  } else {
    const targetGrp = panelId.startsWith("plugin:")
      ? findPanelLocation(state.layoutTree, "terminal")?.groupId ||
        findPanelLocation(state.layoutTree, "problems")?.groupId ||
        firstGroupId(state.layoutTree)
      : firstGroupId(state.layoutTree);
    state.layoutTree = insertPanel(state.layoutTree, panelId, targetGrp, "center");
  }
  state.activePanel = panelId;
  state.closedStack = state.closedStack.filter((x) => x !== panelId);
  saveLayout();
  renderDock();
  updateActivityBar();
  requestPaint(DIRTY_STATIC | DIRTY_FLOW);
}

function closePanel(panelId) {
  const pruned = removePanel(state.layoutTree, panelId);
  if (!pruned) {
    toast("At least one panel must remain open");
    return;
  }
  state.closedStack.push(panelId);
  if (state.maximizedPanel === panelId) state.maximizedPanel = null;
  state.layoutTree = pruned;
  const remaining = listAllPanels(pruned);
  if (!remaining.includes(state.activePanel)) state.activePanel = remaining[0];
  saveLayout();
  renderDock();
  updateActivityBar();
}

function reopenClosedPanel() {
  const pid = state.closedStack.pop();
  if (!pid) {
    toast("No closed panels to reopen");
    return;
  }
  focusOrOpenPanel(pid);
}

function toggleMaximize(panelId = state.activePanel) {
  state.maximizedPanel = state.maximizedPanel === panelId ? null : panelId;
  renderDock();
  requestPaint(DIRTY_STATIC | DIRTY_CAMERA | DIRTY_FLOW);
}

function updateHeaderChrome() {
  const vp = currentVerdict();
  const pb = $("pinnedVerdictBadge");
  pb.className = `badge tone-${vp.tone}`;
  clear(pb);
  pb.append(text(`${vp.icon} ${vp.label}`));
  pb.title = vp.detail;

  const sbv = $("sbVerdict");
  clear(sbv);
  sbv.append(text(`${vp.icon} ${vp.label}`));

  const jv = $("jumpViolationBtn");
  jv.disabled = vp.key !== "violated" || !state.summary?.monitor?.first_violating_event_id;

  const chip = $("artifactChip");
  clear(chip);
  if (state.tracePath) {
    const cnt = state.summary?.trace?.event_count || "";
    chip.append(text(cnt ? `${state.tracePath} · ${Number(cnt).toLocaleString()} ev` : state.tracePath));
  } else if (state.bundlePath) {
    chip.append(text(state.bundlePath));
  } else {
    chip.append(text("Welcome — Choose a sample or artifact"));
  }

  const themeBtn = $("themeBtn");
  clear(themeBtn);
  themeBtn.append(icon(state.theme === "dark" ? "theme-sun" : "theme-moon", 15));

  const motBtn = $("motionBtn");
  clear(motBtn);
  motBtn.append(icon("motion", 15));
  motBtn.setAttribute("aria-pressed", state.reducedMotion ? "true" : "false");
  motBtn.title = state.reducedMotion ? "Reduced Motion: ON (click to enable)" : "Reduced Motion: OFF";

  const palBtn = $("paletteBtn");
  clear(palBtn);
  palBtn.append(icon("search", 15));

  updateStatusBar();
}

function updateStatusBar() {
  const sba = $("sbArtifact");
  clear(sba);
  if (state.tracePath) {
    const tr = state.summary?.trace;
    sba.append(
      text(
        tr
          ? `${(tr.format || "trace").toUpperCase()} · ${Number(tr.event_count || 0).toLocaleString()} ev${tr.folded ? ` · ${tr.leaf_count || 0} blks` : ""}`
          : state.tracePath
      )
    );
  } else {
    sba.append(text("No artifact"));
  }
  const sbp = $("sbPlugins");
  clear(sbp);
  sbp.append(text(`Plugins: ${state.plugins.length}`));

  const sbg = $("sbGit");
  clear(sbg);
  if (state.gitStatus?.available) {
    sbg.append(text(`Git: ${state.gitStatus.branch}${state.gitStatus.clean ? "" : "*"}`));
  } else {
    sbg.append(text("Git: —"));
  }

  const sbt = $("sbTerminal");
  clear(sbt);
  sbt.append(
    text(
      state.terminalStatus.enabled
        ? state.terminalToken
          ? "Terminal: unlocked"
          : "Terminal: auth req"
        : "Terminal: locked"
    )
  );

  $("sbDom").textContent = `DOM: ${document.getElementsByTagName("*").length}`;
  $("sbCanvas").textContent = `Prims: ${state.lastPrims}`;
  $("sbPerf").textContent = `${state.lastQueryMs}ms / ${state.lastRenderMs}ms`;
  $("sbFps").textContent = state.fps > 0 ? `${state.fps} fps` : "idle";
}

function updateActivityBar() {
  const bar = $("activityBar");
  clear(bar);
  const topItems = [
    ["explorer", "Explorer", "explorer"],
    ["services", "Distributed Services", "topology"],
    ["timeline", "Folded DAG & Timeline", "timeline"],
    ["diff", "Merkle Trace Diff", "diff"],
    ["cause", "First-Violation & Cone", "causal-cone"],
    ["chaos", "Chaos Explorer (PCT)", "chaos-explore"],
    ["rfspec", "Declarative .rfspec Studio", "rfspec"],
    ["gate", "CI Regression Gate", "ci-gate"],
    ["bundle", "Proof Bundle (.rfbundle)", "bundle"],
    ["protocol", "Protocol Decoder", "protocol"],
    ["git", "Git Source Control", "git-branch"],
    ["terminal", "Integrated Terminal", "terminal"],
  ];
  const top = el("div", { class: "activity-group" });
  for (const [pid, label, ic] of topItems) {
    const b = el(
      "button",
      {
        type: "button",
        class: `activity-btn${state.activePanel === pid ? " active" : ""}`,
        title: label,
        "aria-label": label,
      },
      icon(ic, 18),
      pid === "terminal" && !state.terminalStatus.enabled ? el("span", { class: "activity-dot", title: "Locked" }) : null
    );
    b.addEventListener("click", () => focusOrOpenPanel(pid));
    top.append(b);
  }
  const bot = el("div", { class: "activity-group" });
  const plugBtn = el(
    "button",
    { type: "button", class: "activity-btn", title: "Manage Plugins", "aria-label": "Manage Plugins" },
    icon("plugin", 18)
  );
  plugBtn.addEventListener("click", () => openPluginManager());
  const helpBtn = el(
    "button",
    { type: "button", class: "activity-btn", title: "Shortcuts & Legend (?)", "aria-label": "Shortcuts and Legend" },
    icon("info", 18)
  );
  helpBtn.addEventListener("click", () => $("helpDialog").showModal());
  bot.append(plugBtn, helpBtn);
  bar.append(top, bot);
}

/* --- Application Menu Bar (Dynamic Plugins Menu) --- */
function closeAllMenus() {
  state.openMenuKey = null;
  const layer = $("menuPopupLayer");
  clear(layer);
  layer.hidden = true;
  document.querySelectorAll(".menu-trigger").forEach((b) => b.setAttribute("aria-expanded", "false"));
}

function buildMenuDefinitions() {
  const sampleItems = SAMPLES.map((s) => ({
    label: s.label,
    action: () => loadSample(s),
  }));
  const pluginTree = buildPluginMenuTree(state.plugins);
  function treeToItems(node) {
    const out = [];
    for (const [, child] of [...node.children.entries()].sort((a, b) => a[0].localeCompare(b[0]))) {
      out.push({ label: child.label, submenu: treeToItems(child) });
    }
    for (const it of node.items) {
      out.push({
        label: it.label,
        shortcut: it.shortcut || (it.runtime === "native_c_abi" ? "C99 ABI" : ""),
        disabled: !it.enabled,
        action: () => openPluginPanelAndPrompt(it.pluginId, it.commandId),
      });
    }
    return out;
  }
  const dynamicPluginItems = treeToItems(pluginTree);
  if (dynamicPluginItems.length === 0) {
    dynamicPluginItems.push({ label: "No plugins discovered", disabled: true });
  }
  dynamicPluginItems.push({ sep: true });
  dynamicPluginItems.push({ label: "Manage Plugins…", action: () => openPluginManager() });
  dynamicPluginItems.push({ label: "Refresh Plugin Registry", action: () => loadPlugins(true) });

  return [
    {
      key: "file",
      label: "File",
      items: [
        { label: "Open Explorer…", shortcut: "Ctrl+O", action: () => focusOrOpenPanel("explorer") },
        { label: "Sample Workspaces", submenu: sampleItems },
        { sep: true },
        { label: "Close Artifact", disabled: !state.tracePath && !state.bundlePath, action: () => closeArtifact() },
        { label: "Copy TLA+ Preview", disabled: !state.summary?.bundle?.tla_preview, action: () => copyText(state.summary.bundle.tla_preview, "TLA+ preview copied") },
        { label: "Copy SMT-LIB2 Preview", disabled: !state.summary?.bundle?.smt_preview, action: () => copyText(state.summary.bundle.smt_preview, "SMT-LIB2 preview copied") },
      ],
    },
    {
      key: "edit",
      label: "Edit",
      items: [
        { label: "Copy Merkle Root", disabled: !state.summary?.trace?.merkle_root, action: () => copyText(state.summary.trace.merkle_root, "Merkle root copied") },
        { label: "Copy Selected Event JSON", disabled: !state.selectedEvent, action: () => copyText(JSON.stringify(state.selectedEvent, null, 2), "Event JSON copied") },
        { label: "Copy Repro CLI Command", disabled: !state.tracePath && !state.bundlePath, action: () => copyText(buildCliCommand(state.tracePath, state.specPath, state.bundlePath, state.diffBasePath, state.activePanel), "CLI command copied") },
        { sep: true },
        { label: `Switch to ${state.theme === "dark" ? "Light" : "Dark"} Theme`, shortcut: "t", action: () => setTheme(state.theme === "dark" ? "light" : "dark") },
        { label: `Reduced Motion: ${state.reducedMotion ? "ON" : "OFF"}`, action: () => setReducedMotion(!state.reducedMotion) },
      ],
    },
    {
      key: "view",
      label: "View",
      items: [
        { label: "Command Palette…", shortcut: "Ctrl+Shift+P", action: () => openCommandPalette() },
        {
          label: "Layout Presets",
          submenu: Object.entries(LAYOUT_PRESETS).map(([k, v], i) => ({
            label: `${state.presetKey === k ? "● " : ""}${v.label}`,
            shortcut: `Ctrl+Alt+${i + 1}`,
            action: () => applyPreset(k),
          })),
        },
        { label: "Reset Active Layout", action: () => applyPreset(state.presetKey) },
        { sep: true },
        ...Object.entries(BASE_PANEL_META).map(([id, m]) => ({
          label: `Show ${m.title}`,
          action: () => focusOrOpenPanel(id),
        })),
        { sep: true },
        { label: "Maximize / Restore Panel", shortcut: "Alt+M", action: () => toggleMaximize() },
        { label: "Reopen Closed Panel", shortcut: "Alt+Shift+T", disabled: state.closedStack.length === 0, action: () => reopenClosedPanel() },
        { label: "Keyboard Shortcuts & Legend", shortcut: "?", action: () => $("helpDialog").showModal() },
      ],
    },
    {
      key: "trace",
      label: "Trace",
      items: [
        { label: "Jump to First Violation", shortcut: "v", disabled: !state.summary?.monitor?.first_violating_event_id, action: () => jumpToViolation() },
        { label: "Toggle Backward Causal Cone", action: () => focusOrOpenPanel("cause") },
        { label: "Expand First Fold Block", disabled: !state.tracePath || state.blocks.length === 0, action: () => expandAt(0, 128) },
        { label: "Collapse to LOD Blocks", shortcut: "c", disabled: state.lodMode !== "events", action: () => collapseToBlocks() },
        { label: "Run Merkle Pass-vs-Fail Diff", shortcut: "Alt+Shift+D", disabled: !state.tracePath || !state.diffBasePath, action: () => runDiff() },
      ],
    },
    {
      key: "verify",
      label: "Verify",
      items: [
        { label: "Run Invariant Monitor", disabled: !state.tracePath || !state.specPath, action: () => loadSelection(state.tracePath, state.specPath, state.bundlePath, state.diffBasePath) },
        { label: "Verify .rfbundle (--require-causal-order)", disabled: !state.bundlePath, action: () => focusOrOpenPanel("bundle") },
        { label: "Inspect Backward Causal Cone", disabled: !state.summary?.monitor?.backward_cone_ids?.length, action: () => focusOrOpenPanel("cause") },
        { label: "Audit Discontinuities & Gaps", action: () => focusOrOpenPanel("problems") },
      ],
    },
    { key: "plugins", label: "Plugins", items: dynamicPluginItems },
    {
      key: "terminal",
      label: "Terminal",
      items: [
        { label: "Open / Focus Terminal", shortcut: "Ctrl+`", action: () => focusOrOpenPanel("terminal") },
        { label: "Clear Terminal Buffer", disabled: !state.terminalLines.length, action: () => { state.terminalLines = []; renderPanelIfMounted("terminal"); } },
        { label: "Kill Running Command", disabled: !state.terminalRunning, action: () => killTerminalCommand() },
      ],
    },
    {
      key: "git",
      label: "Git",
      items: [
        { label: "Refresh Status", action: () => loadGitData(true) },
        { label: "Branch & Commit History", action: () => { focusOrOpenPanel("git"); loadGitData(false); } },
        { label: "View Working-Tree Diff", action: () => { focusOrOpenPanel("git"); loadGitDiff(""); } },
        { label: "Correlate .rfbundle Commit", disabled: !state.bundlePath, action: () => { focusOrOpenPanel("git"); loadGitData(true); } },
      ],
    },
    {
      key: "help",
      label: "Help",
      items: [
        { label: "Quickstart Welcome", action: () => closeArtifact() },
        { label: "Visual Legend & Shortcuts", shortcut: "?", action: () => $("helpDialog").showModal() },
        { label: "MCP & Plugin Info", action: () => openPluginManager() },
        { sep: true },
        { label: "About ReplayFold", action: () => openAbout() },
      ],
    },
  ];
}

function renderPopupMenu(items, x, y, depth = 0) {
  const layer = $("menuPopupLayer");
  layer.hidden = false;
  const popup = el("div", { class: "menu-popup", role: "menu", dataset: { depth: String(depth) } });
  let subPopup = null;

  for (const item of items) {
    if (item.sep) {
      popup.append(el("div", { class: "menu-sep", role: "separator" }));
      continue;
    }
    const row = el(
      "button",
      {
        type: "button",
        class: "menu-item",
        role: "menuitem",
        disabled: Boolean(item.disabled),
        "aria-haspopup": item.submenu ? "menu" : null,
      },
      el("span", { class: "menu-item-left" }, text(item.label)),
      item.submenu
        ? icon("chevron-right", 13)
        : item.shortcut
          ? el("span", { class: "menu-shortcut" }, text(item.shortcut))
          : null
    );
    if (item.submenu) {
      const openSub = () => {
        if (subPopup) subPopup.remove();
        const r = row.getBoundingClientRect();
        subPopup = renderPopupMenu(item.submenu, r.right + 2, r.top - 4, depth + 1);
      };
      row.addEventListener("mouseenter", openSub);
      row.addEventListener("click", (e) => {
        e.stopPropagation();
        openSub();
      });
    } else if (!item.disabled && item.action) {
      row.addEventListener("click", () => {
        closeAllMenus();
        item.action();
      });
    }
    popup.append(row);
  }
  layer.append(popup);
  const pr = popup.getBoundingClientRect();
  const clampedX = Math.max(4, Math.min(window.innerWidth - pr.width - 4, x));
  const clampedY = Math.max(4, Math.min(window.innerHeight - pr.height - 4, y));
  popup.style.left = `${clampedX}px`;
  popup.style.top = `${clampedY}px`;
  return popup;
}

function renderMenuBar() {
  const bar = $("menuBar");
  clear(bar);
  const defs = buildMenuDefinitions();
  defs.forEach((m) => {
    const btn = el(
      "button",
      {
        type: "button",
        class: "menu-trigger",
        role: "menuitem",
        "aria-expanded": state.openMenuKey === m.key ? "true" : "false",
        dataset: { menuKey: m.key },
      },
      text(m.label)
    );
    btn.addEventListener("click", (e) => {
      e.stopPropagation();
      if (state.openMenuKey === m.key) {
        closeAllMenus();
        return;
      }
      closeAllMenus();
      state.openMenuKey = m.key;
      btn.setAttribute("aria-expanded", "true");
      const r = btn.getBoundingClientRect();
      renderPopupMenu(buildMenuDefinitions().find((x) => x.key === m.key).items, r.left, r.bottom + 2, 0);
    });
    bar.append(btn);
  });
}

/* --- Data Loading --- */
async function loadHealthAndInit() {
  try {
    const [h, art, term] = await Promise.all([
      apiGet("/api/health"),
      apiGet("/api/artifacts"),
      apiGet("/api/terminal/status"),
    ]);
    if (h.ok) state.health = h.data;
    if (art.ok) state.artifacts = art.data.artifacts || [];
    if (term.ok) state.terminalStatus = term.data;
  } catch (err) {
    toast(`Bridge unreachable: ${err}`);
  }
  await Promise.all([loadPlugins(false), loadGitData(false)]);
  updateHeaderChrome();
  updateActivityBar();
  renderMenuBar();
  renderDock();
}

async function loadPlugins(announce) {
  try {
    const r = await apiGet("/api/plugins");
    if (r.ok) {
      state.plugins = r.data.plugins || [];
      state.pluginErrors = r.data.errors || [];
      if (announce) toast(`Discovered ${state.plugins.length} plugin(s)`);
    }
  } catch {
    state.plugins = [];
  }
  renderMenuBar();
  updateStatusBar();
  renderPanelIfMounted("problems");
}

async function loadGitData(announce) {
  try {
    const q = state.bundlePath ? `?bundle=${encodeURIComponent(state.bundlePath)}` : "";
    const [st, lg] = await Promise.all([apiGet(`/api/git/status${q}`), apiGet("/api/git/log?limit=20")]);
    if (st.ok) state.gitStatus = st.data;
    if (lg.ok) state.gitLog = lg.data.commits || [];
    if (announce && state.gitStatus?.available) toast(`Git: ${state.gitStatus.branch} @ ${state.gitStatus.head}`);
  } catch {
    state.gitStatus = { available: false };
  }
  updateStatusBar();
  renderPanelIfMounted("git");
}

async function loadGitDiff(commitOrEmpty) {
  try {
    const q = commitOrEmpty ? `?commit=${encodeURIComponent(commitOrEmpty)}` : "";
    const r = await apiGet(`/api/git/diff${q}`);
    if (r.ok) state.gitDiff = r.data;
  } catch {
    state.gitDiff = { diff: "Failed to load diff", truncated: false };
  }
  renderPanelIfMounted("git");
}

async function loadChaosReport(reportPath = "explore_report.json") {
  try {
    const r = await apiGet(`/api/chaos?report=${encodeURIComponent(reportPath)}`);
    if (r.ok && r.data) {
      state.chaosData = r.data;
      state.chaosAnimStart = performance.now();
      renderPanelIfMounted("chaos");
      requestPaint(DIRTY_STATIC);
    }
  } catch {
    // Keep empty state gracefully if report absent.
  }
}

async function loadRfspecFile(specPath) {
  const sp = specPath || state.specPath || "bounded_queue.rfspec";
  try {
    const r = await apiGet(`/api/spec?spec=${encodeURIComponent(sp)}`);
    if (r.ok && r.data) {
      state.rfspecData = r.data;
      renderPanelIfMounted("rfspec");
    }
  } catch {
    // Leave prior data untouched.
  }
}

async function runCiGateQuery() {
  const base = state.diffBasePath || "bounded_queue_pass.rftf";
  const cand = state.tracePath || "bounded_queue_fail.rftf";
  const sp = state.specPath || "bounded_queue.rfspec";
  state.gateLoading = true;
  state.gateError = "";
  renderPanelIfMounted("gate");
  try {
    const qs = new URLSearchParams({
      baseline: base,
      candidate: cand,
      spec: sp,
      max_diff_segments: "0",
    });
    const r = await apiGet(`/api/gate?${qs.toString()}`);
    if (r.data && typeof r.data.verdict === "string") {
      state.gateData = r.data;
    } else {
      state.gateError = r.data?.diagnostic?.message || r.data?.message || `HTTP ${r.status}`;
    }
  } catch (err) {
    state.gateError = String(err);
  } finally {
    state.gateLoading = false;
    renderPanelIfMounted("gate");
  }
}

async function loadSample(sample) {
  state.activeSampleKey = sample.key;
  if (!sample.chaosReport) state.chaosData = null;
  if (!sample.spec || !sample.spec.toLowerCase().endsWith(".rfspec")) state.rfspecData = null;
  if (sample.focusPanel !== "gate") {
    state.gateData = null;
    state.gateError = "";
  }
  applyPreset(sample.preset);
  await loadSelection(sample.trace, sample.spec, sample.bundle, sample.diffBase);
  if (sample.chaosReport) {
    await loadChaosReport(sample.chaosReport);
  }
  if (sample.spec && sample.spec.toLowerCase().endsWith(".rfspec")) {
    await loadRfspecFile(sample.spec);
  }
  if (sample.focusPanel === "gate") {
    await runCiGateQuery();
  }
  if (sample.focusPanel) {
    focusOrOpenPanel(sample.focusPanel);
  }
  if (sample.diffBase && sample.focusPanel === "diff") {
    await runDiff();
  }
}

async function closeArtifact() {
  state.activeSampleKey = "";
  state.tracePath = "";
  state.specPath = "";
  state.bundlePath = "";
  state.diffBasePath = "";
  state.summary = null;
  state.summaryError = null;
  state.blocks = [];
  state.rangeEvents = [];
  state.selectedEvent = null;
  state.selectedBlock = null;
  state.diffData = null;
  state.diffSlice = null;
  state.topology = null;
  state.serviceFilter = null;
  state.lodMode = "blocks";
  camera.setImmediate(0, 1);
  updateHeaderChrome();
  renderDock();
  requestPaint(DIRTY_STATIC);
}

async function loadSelection(traceP, specP, bundleP, diffBaseP) {
  state.tracePath = traceP || "";
  state.specPath = specP || "";
  state.bundlePath = bundleP || "";
  state.diffBasePath = diffBaseP || "";
  state.selectedEvent = null;
  state.selectedBlock = null;
  state.diffData = null;
  state.diffSlice = null;
  state.topology = null;
  state.serviceFilter = null;
  state.lodMode = "blocks";
  camera.setImmediate(0, 1);
  if (!state.tracePath && !state.bundlePath) {
    updateHeaderChrome();
    renderDock();
    return;
  }
  setLoading(true);
  updateHeaderChrome();
  try {
    const qs = new URLSearchParams();
    if (state.tracePath) qs.set("trace", state.tracePath);
    if (state.specPath) qs.set("spec", state.specPath);
    if (state.bundlePath) qs.set("bundle", state.bundlePath);
    qs.set("enforce_causal_order", "1");
    const r = await apiGet(`/api/summary?${qs.toString()}`);
    if (!r.ok) {
      state.summary = null;
      state.summaryError = r.data?.diagnostic?.message || r.data?.message || `HTTP ${r.status}`;
      toast(`Verification failed: ${state.summaryError}`);
    } else {
      state.summary = r.data;
      state.summaryError = null;
    }
    if (state.tracePath) {
      const [blkR, topR] = await Promise.all([
        apiGet(`/api/blocks?trace=${encodeURIComponent(state.tracePath)}&start_leaf=0&limit=256`),
        apiGet(`/api/topology?trace=${encodeURIComponent(state.tracePath)}`),
      ]);
      if (blkR.ok) {
        state.blocks = blkR.data.blocks || [];
        state.totalLeaves = Number(blkR.data.leaf_count || state.blocks.length);
        state.startLeaf = 0;
      }
      if (topR.ok) {
        state.topology = topR.data;
      }
      const evCnt = Number(state.summary?.trace?.event_count || 0);
      if (evCnt > 0 && evCnt <= 128) {
        await expandAt(0, evCnt);
      }
    }
    if (state.bundlePath) {
      loadGitData(false);
    }
  } catch (err) {
    toast(`Load failed: ${err}`);
  } finally {
    setLoading(false);
  }
  updateHeaderChrome();
  renderAllPanels();
  requestPaint(DIRTY_STATIC | DIRTY_CAMERA | DIRTY_FLOW);
}

async function expandAt(startPos, count = 128) {
  if (!state.tracePath) return;
  setLoading(true);
  try {
    const r = await apiGet(
      `/api/range?trace=${encodeURIComponent(state.tracePath)}&start=${Math.max(0, startPos)}&count=${Math.min(512, count)}`
    );
    if (r.ok) {
      state.rangeEvents = r.data.events || [];
      state.rangeStart = startPos;
      state.lodMode = "events";
      camera.setImmediate(0, 1);
      renderPanelIfMounted("timeline");
      requestPaint(DIRTY_STATIC | DIRTY_CAMERA | DIRTY_FLOW);
    }
  } finally {
    setLoading(false);
  }
}

function collapseToBlocks() {
  state.lodMode = "blocks";
  camera.setImmediate(0, 1);
  requestPaint(DIRTY_STATIC | DIRTY_CAMERA);
  renderPanelIfMounted("inspector");
}

async function jumpToViolation() {
  const vid = state.summary?.monitor?.first_violating_event_id;
  if (!vid || !state.tracePath) return;
  const vpos = Number(state.summary?.monitor?.first_violating_step ?? state.summary?.monitor?.first_violating_pos ?? 0);
  const start = Math.max(0, vpos - 24);
  if (state.lodMode !== "events" || vpos < state.rangeStart || vpos >= state.rangeStart + state.rangeEvents.length) {
    await expandAt(start, 96);
  }
  const ev = state.rangeEvents.find((e) => String(e.event_id) === String(vid));
  if (ev) state.selectedEvent = ev;
  const idx = Math.max(0, state.rangeEvents.findIndex((e) => String(e.event_id) === String(vid)));
  const viewW = timelineCanvas?.clientWidth || 800;
  const targetPan = Math.max(-60, idx * (76 * 1.15) - (viewW * 0.42 - 124));
  focusOrOpenPanel("timeline");
  camera.jumpTo(targetPan, 1.15, 12);
  triggerFlowPulse(2.4);
  renderPanelIfMounted("inspector");
  renderPanelIfMounted("cause");
  requestPaint(DIRTY_STATIC | DIRTY_CAMERA | DIRTY_FLOW);
}

async function fetchDiffSlice() {
  const ranges = state.diffData?.ranges || [];
  if (!ranges.length || !state.tracePath || !state.diffBasePath) {
    state.diffSlice = null;
    return;
  }
  const seg = ranges[state.diffIndex] || ranges[0];
  const start = Math.max(0, Number(seg.start || 0));
  const count = Math.min(16, Math.max(1, Number(seg.count || 1)));
  try {
    const [bRes, cRes] = await Promise.all([
      apiGet(`/api/range?trace=${encodeURIComponent(state.diffBasePath)}&start=${start}&count=${count}`),
      apiGet(`/api/range?trace=${encodeURIComponent(state.tracePath)}&start=${start}&count=${count}`),
    ]);
    state.diffSlice = {
      start,
      count,
      baseline: bRes.ok ? bRes.data.events || [] : [],
      candidate: cRes.ok ? cRes.data.events || [] : [],
    };
  } catch {
    state.diffSlice = null;
  }
  renderPanelIfMounted("diff");
}

async function runDiff() {
  if (!state.tracePath || !state.diffBasePath) {
    toast("Select both a Trace and Diff Baseline in Explorer");
    return;
  }
  setLoading(true);
  try {
    const r = await apiGet(
      `/api/diff?a=${encodeURIComponent(state.diffBasePath)}&b=${encodeURIComponent(state.tracePath)}&max_ranges=128`
    );
    if (r.ok) {
      state.diffData = r.data;
      state.diffIndex = 0;
      state.diffSlice = null;
      focusOrOpenPanel("diff");
      await fetchDiffSlice();
      renderPanelIfMounted("diff");
      requestPaint(DIRTY_STATIC);
    } else {
      toast(r.data?.message || "Diff failed");
    }
  } finally {
    setLoading(false);
  }
}

async function invokePluginCommand(pluginId, commandId, argsObj = {}) {
  const r = await apiPost("/api/plugins/run", {
    plugin_id: pluginId,
    command: commandId,
    args: argsObj,
  });
  state.pluginResults.set(pluginId, { ok: r.ok, commandId, data: r.data });
  if (pluginId === "io.replayfold.protocol-decoder") {
    state.protocolResult = r.data;
    renderPanelIfMounted("protocol");
  }
  renderPanelIfMounted(`plugin:${pluginId}`);
  return r;
}

function openPluginPanelAndPrompt(pluginId, commandId) {
  if (pluginId === "io.replayfold.protocol-decoder") {
    focusOrOpenPanel("protocol");
    if (commandId === "describe") invokePluginCommand(pluginId, "describe", {});
    return;
  }
  const panelId = `plugin:${pluginId}`;
  focusOrOpenPanel(panelId);
  if (pluginId === "io.replayfold.system-telemetry") {
    invokePluginCommand(pluginId, "capture_snapshot", { samples: 4, interval_ms: 0 });
  }
}

/* --- Dock Tree Rendering --- */
function clearResizeObservers() {
  for (const ro of resizeObservers) ro.disconnect();
  resizeObservers = [];
}

function renderDock() {
  clearResizeObservers();
  panelBodies.clear();
  timelineCanvas = null;
  densityCanvas = null;
  diffCanvas = null;
  topologyCanvas = null;
  chaosCanvas = null;

  const root = $("dockRoot");
  clear(root);
  const tree = state.maximizedPanel
    ? { kind: "tabs", id: "max", tabs: [state.maximizedPanel], active: state.maximizedPanel }
    : state.layoutTree;
  root.append(buildDockNode(tree));
  root.querySelectorAll('.dock-tab[aria-selected="true"]').forEach((tab) => {
    tab.scrollIntoView?.({ inline: "nearest", block: "nearest" });
  });
  updateActivityBar();
  updateStatusBar();
  requestPaint(DIRTY_STATIC | DIRTY_CAMERA | DIRTY_FLOW);
}

function buildDockNode(node) {
  if (!node) return el("div");
  if (node.kind === "split") {
    const splitEl = el("div", { class: `dock-split dir-${node.dir}` });
    const branchA = el("div", { class: "dock-branch-a" }, buildDockNode(node.a));
    setGeom(branchA, "--ratio", `${(node.ratio * 100).toFixed(2)}%`);
    const branchB = el("div", { class: "dock-branch-b" }, buildDockNode(node.b));

    const splitter = el("div", {
      class: "dock-splitter",
      role: "separator",
      tabindex: "0",
      "aria-orientation": node.dir === "row" ? "vertical" : "horizontal",
      "aria-valuemin": "14",
      "aria-valuemax": "86",
      "aria-valuenow": String(Math.round(node.ratio * 100)),
      "aria-label": "Resize pane",
    });
    splitter.addEventListener("dblclick", () => {
      state.layoutTree = updateSplitRatio(state.layoutTree, node.id, 0.5);
      saveLayout();
      renderDock();
    });
    splitter.addEventListener("keydown", (e) => {
      const dec = node.dir === "row" ? "ArrowLeft" : "ArrowUp";
      const inc = node.dir === "row" ? "ArrowRight" : "ArrowDown";
      const step = e.shiftKey ? 0.08 : 0.02;
      if (e.key === dec) {
        e.preventDefault();
        state.layoutTree = updateSplitRatio(state.layoutTree, node.id, node.ratio - step);
        saveLayout();
        renderDock();
      } else if (e.key === inc) {
        e.preventDefault();
        state.layoutTree = updateSplitRatio(state.layoutTree, node.id, node.ratio + step);
        saveLayout();
        renderDock();
      }
    });
    splitter.addEventListener("pointerdown", (e) => {
      e.preventDefault();
      splitter.classList.add("dragging");
      splitter.setPointerCapture(e.pointerId);
      const sr = splitEl.getBoundingClientRect();
      let pendingRatio = node.ratio;
      let splitRaf = 0;
      const onMove = (ev) => {
        const raw =
          node.dir === "row"
            ? (ev.clientX - sr.left) / Math.max(1, sr.width)
            : (ev.clientY - sr.top) / Math.max(1, sr.height);
        pendingRatio = Math.max(0.14, Math.min(0.86, raw));
        if (!splitRaf) {
          splitRaf = requestAnimationFrame(() => {
            splitRaf = 0;
            setGeom(branchA, "--ratio", `${(pendingRatio * 100).toFixed(2)}%`);
            node.ratio = pendingRatio;
            splitter.setAttribute("aria-valuenow", String(Math.round(pendingRatio * 100)));
            requestPaint(DIRTY_STATIC);
          });
        }
      };
      const onUp = () => {
        if (splitRaf) {
          cancelAnimationFrame(splitRaf);
          splitRaf = 0;
          node.ratio = pendingRatio;
          setGeom(branchA, "--ratio", `${(pendingRatio * 100).toFixed(2)}%`);
        }
        splitter.classList.remove("dragging");
        splitter.removeEventListener("pointermove", onMove);
        splitter.removeEventListener("pointerup", onUp);
        state.layoutTree = updateSplitRatio(state.layoutTree, node.id, node.ratio);
        saveLayout();
        requestPaint(DIRTY_STATIC);
      };
      splitter.addEventListener("pointermove", onMove);
      splitter.addEventListener("pointerup", onUp);
    });
    splitEl.append(branchA, splitter, branchB);
    return splitEl;
  }

  const groupEl = el("section", { class: "dock-group", dataset: { groupId: node.id } });
  const preview = el("div", { class: "dock-drop-preview", hidden: true });
  const tabScroll = el("div", { class: "dock-tabs-scroll", role: "tablist" });
  node.tabs.forEach((pid, idx) => {
    const meta = getPanelMeta(pid);
    const active = node.active === pid;
    const tab = el(
      "button",
      {
        type: "button",
        class: "dock-tab",
        role: "tab",
        draggable: "true",
        "aria-selected": active ? "true" : "false",
        dataset: { panelId: pid },
      },
      icon(meta.icon, 13),
      text(meta.title)
    );
    tab.addEventListener("click", () => {
      node.active = pid;
      state.activePanel = pid;
      state.layoutTree = activatePanel(state.layoutTree, pid).tree;
      saveLayout();
      renderDock();
    });
    tab.addEventListener("dragstart", (e) => {
      state.dragPanelId = pid;
      e.dataTransfer?.setData("text/plain", pid);
      if (dragGhostEl) dragGhostEl.remove();
      dragGhostEl = el("div", { class: "dock-tab-ghost" }, text(meta.title));
      document.body.append(dragGhostEl);
      e.dataTransfer?.setDragImage?.(dragGhostEl, 12, 12);
    });
    tab.addEventListener("dragend", () => {
      state.dragPanelId = null;
      preview.hidden = true;
      if (dragGhostEl) {
        dragGhostEl.remove();
        dragGhostEl = null;
      }
    });
    tab.addEventListener("keydown", (e) => {
      if (e.altKey && e.shiftKey && e.key === "ArrowLeft") {
        e.preventDefault();
        state.layoutTree = reorderTab(state.layoutTree, node.id, pid, -1);
        saveLayout();
        renderDock();
      } else if (e.altKey && e.shiftKey && e.key === "ArrowRight") {
        e.preventDefault();
        state.layoutTree = reorderTab(state.layoutTree, node.id, pid, 1);
        saveLayout();
        renderDock();
      } else if (e.key === "ArrowRight") {
        const next = node.tabs[(idx + 1) % node.tabs.length];
        focusOrOpenPanel(next);
      } else if (e.key === "ArrowLeft") {
        const prev = node.tabs[(idx - 1 + node.tabs.length) % node.tabs.length];
        focusOrOpenPanel(prev);
      }
    });
    tabScroll.append(tab);
  });

  const actions = el("div", { class: "dock-tab-actions" });
  const moveBtn = el(
    "button",
    { type: "button", class: "icon-btn", title: "Move tab (Ctrl+Alt+M)", "aria-label": "Move tab" },
    icon("split", 12)
  );
  moveBtn.addEventListener("click", () => openMoveTabDialog(node.active));
  const maxBtn = el(
    "button",
    {
      type: "button",
      class: "icon-btn",
      title: state.maximizedPanel ? "Restore panel (Alt+M)" : "Maximize panel (Alt+M)",
      "aria-label": state.maximizedPanel ? "Restore panel" : "Maximize panel",
    },
    icon(state.maximizedPanel ? "restore" : "maximize", 12)
  );
  maxBtn.addEventListener("click", () => toggleMaximize(node.active));
  const closeBtn = el(
    "button",
    { type: "button", class: "icon-btn", title: "Close tab (Alt+X)", "aria-label": "Close tab" },
    icon("close", 12)
  );
  closeBtn.addEventListener("click", () => closePanel(node.active));
  actions.append(moveBtn, maxBtn, closeBtn);

  const tabBar = el("div", { class: "dock-tabbar" }, tabScroll, actions);
  const body = el("div", { class: "dock-body", role: "tabpanel" });
  panelBodies.set(node.active, body);
  renderPanelInto(node.active, body);

  groupEl.addEventListener("dragover", (e) => {
    if (!state.dragPanelId) return;
    e.preventDefault();
    const r = groupEl.getBoundingClientRect();
    const rx = (e.clientX - r.left) / Math.max(1, r.width);
    const ry = (e.clientY - r.top) / Math.max(1, r.height);
    let zone = "center";
    if (rx < 0.22) zone = "left";
    else if (rx > 0.78) zone = "right";
    else if (ry < 0.24) zone = "top";
    else if (ry > 0.76) zone = "bottom";
    state.dragHoverZone = zone;
    preview.className = `dock-drop-preview zone-${zone}`;
    preview.hidden = false;
  });
  groupEl.addEventListener("dragleave", (e) => {
    if (!groupEl.contains(e.relatedTarget)) preview.hidden = true;
  });
  groupEl.addEventListener("drop", (e) => {
    if (!state.dragPanelId) return;
    e.preventDefault();
    preview.hidden = true;
    const pid = state.dragPanelId;
    const zone = state.dragHoverZone || "center";
    state.dragPanelId = null;
    if (!state.maximizedPanel) {
      state.layoutTree = insertPanel(state.layoutTree, pid, node.id, zone);
      state.activePanel = pid;
      saveLayout();
      renderDock();
    }
  });

  groupEl.append(tabBar, body, preview);
  return groupEl;
}

function renderAllPanels() {
  for (const [pid, body] of panelBodies.entries()) {
    renderPanelInto(pid, body);
  }
  updateStatusBar();
}

function renderPanelIfMounted(panelId) {
  const body = panelBodies.get(panelId);
  if (body) {
    renderPanelInto(panelId, body);
    updateStatusBar();
  }
}

function makeFormalPre(code, lang) {
  const pre = el("pre", { class: "code-box" });
  const lines = String(code || "—").split("\n").slice(0, 120);
  lines.forEach((ln, idx) => {
    if (idx > 0) pre.append(text("\n"));
    for (const tok of tokenizeFormalLine(ln, lang)) {
      if (tok.cls) pre.append(el("span", { class: tok.cls }, text(tok.text)));
      else pre.append(text(tok.text));
    }
  });
  return pre;
}

function makeKvList(entries) {
  const dl = el("dl", { class: "kv-list mono" });
  for (const [k, v] of entries) {
    dl.append(el("dt", null, text(k)), el("dd", null, text(v ?? "—")));
  }
  return dl;
}

function makeWelcomeView() {
  const cards = el("div", { class: "sample-cards" });
  for (const s of SAMPLES) {
    const c = el(
      "button",
      { type: "button", class: "sample-card", dataset: { sample: s.key } },
      el("strong", null, text(s.label)),
      el("span", null, text(s.desc))
    );
    c.addEventListener("click", () => loadSample(s));
    cards.append(c);
  }
  return el(
    "div",
    { class: "welcome-view" },
    el(
      "div",
      { class: "welcome-hero-wrap" },
      el("img", { src: "/hero-causal-folds.svg", class: "welcome-backdrop", alt: "" }),
      el(
        "div",
        { class: "welcome-hero-content" },
        el("img", { src: "/brand-mark.svg", class: "welcome-brand", alt: "ReplayFold" }),
        el("h1", { class: "welcome-title" }, text("ReplayFold Workbench")),
        el(
          "p",
          { class: "welcome-sub" },
          text("Select a real C++ sample workspace below, inspect causal DAGs, decode wire32/FIX packets, or open the dynamic Plugins menu.")
        )
      )
    ),
    cards
  );
}

function attachCanvasResize(canvas) {
  const ro = new ResizeObserver((entries) => {
    for (const entry of entries) {
      const cr = entry.contentRect;
      canvasSizeCache.set(canvas, {
        w: Math.max(1, Math.floor(cr.width)),
        h: Math.max(1, Math.floor(cr.height)),
      });
    }
    requestPaint(DIRTY_STATIC);
  });
  if (canvas.parentElement) ro.observe(canvas.parentElement);
  resizeObservers.push(ro);
}

function renderPanelInto(panelId, body) {
  clear(body);
  if (panelId === "explorer") {
    const wrap = el("div", { class: "panel-pad" });
    wrap.append(el("h3", { class: "section-title" }, text("Samples")));
    const slist = el("ul", { class: "item-list" });
    for (const s of SAMPLES) {
      const b = el(
        "button",
        { type: "button", class: `list-row${state.activeSampleKey === s.key ? " active" : ""}` },
        el("span", null, text(s.label))
      );
      b.addEventListener("click", () => loadSample(s));
      slist.append(el("li", null, b));
    }
    wrap.append(slist, el("h3", { class: "section-title" }, text("Workspace Artifacts")));
    const alist = el("ul", { class: "item-list mono" });
    for (const a of state.artifacts) {
      const b = el(
        "button",
        { type: "button", class: `list-row${state.tracePath === a.path || state.bundlePath === a.path ? " active" : ""}` },
        el("span", null, text(a.path)),
        el("span", { class: "menu-shortcut" }, text(a.kind))
      );
      b.addEventListener("click", () => {
        state.activeSampleKey = "";
        if (a.kind === "bundle") loadSelection(state.tracePath, state.specPath, a.path, state.diffBasePath);
        else if (a.kind === "spec") loadSelection(state.tracePath, a.path, state.bundlePath, state.diffBasePath);
        else loadSelection(a.path, state.specPath, state.bundlePath, state.diffBasePath);
      });
      alist.append(el("li", null, b));
    }
    if (!state.artifacts.length) alist.append(el("li", null, text("No artifacts found in root.")));
    wrap.append(alist);
    body.append(wrap);
    return;
  }

  if (panelId === "timeline") {
    if (!state.tracePath && !state.bundlePath) {
      body.append(makeWelcomeView());
      return;
    }
    const tb = el("div", { class: "panel-toolbar" });
    const evTotal = Number(state.summary?.trace?.event_count || state.rangeEvents.length);
    const firstEvId = state.rangeEvents[0]?.event_id;
    const lastEvId = state.rangeEvents[state.rangeEvents.length - 1]?.event_id;
    const isIdOrdinal =
      state.rangeEvents.length > 0 &&
      String(firstEvId) === String(state.rangeStart + 1) &&
      String(lastEvId) === String(state.rangeStart + state.rangeEvents.length);
    const evRangeText =
      state.lodMode === "blocks"
        ? `LOD: ${state.blocks.length}/${state.totalLeaves} blocks (${evTotal.toLocaleString()} ev)`
        : isIdOrdinal
          ? `Loaded e${firstEvId}–e${lastEvId} of ${evTotal}`
          : `Loaded ${state.rangeStart + 1}–${state.rangeStart + state.rangeEvents.length} of ${evTotal}${state.rangeEvents.length ? ` (e${firstEvId}–e${lastEvId})` : ""}`;
    tb.append(el("span", { class: "mono" }, text(evRangeText)));
    const grp = el("div", { class: "toolbar-group" });
    const posIn = el("input", { class: "input-field", type: "text", size: "7", placeholder: "start pos", "aria-label": "Jump to event position" });
    const goBtn = el("button", { type: "button", class: "btn-subtle" }, text("Expand"));
    goBtn.addEventListener("click", () => expandAt(Math.max(0, parseInt(posIn.value, 10) || 0), 128));
    const colBtn = el("button", { type: "button", class: "btn-subtle", disabled: state.lodMode !== "events" }, text("LOD (c)"));
    colBtn.addEventListener("click", () => collapseToBlocks());
    const zOut = el("button", { type: "button", class: "btn-subtle", "aria-label": "Zoom out" }, text("−"));
    zOut.addEventListener("click", () => {
      camera.jumpTo(camera.panX, camera.zoom / 1.35, 16);
      requestPaint(DIRTY_CAMERA);
    });
    const zIn = el("button", { type: "button", class: "btn-subtle", "aria-label": "Zoom in" }, text("+"));
    zIn.addEventListener("click", () => {
      camera.jumpTo(camera.panX, camera.zoom * 1.35, 16);
      requestPaint(DIRTY_CAMERA);
    });
    grp.append(posIn, goBtn, colBtn, zOut, zIn);
    if (state.serviceFilter) {
      const clrSvc = el("button", { type: "button", class: "btn-subtle" }, text(`Clear filter: ${state.serviceFilter}`));
      clrSvc.addEventListener("click", () => {
        state.serviceFilter = null;
        renderPanelIfMounted("timeline");
        requestPaint(DIRTY_STATIC);
      });
      grp.append(clrSvc);
    }
    if (state.lodMode === "events" && state.rangeEvents.length > 0) {
      state.ttCursorIdx = Math.max(0, Math.min(state.rangeEvents.length - 1, state.ttCursorIdx));
      if (!state.selectedEvent) state.selectedEvent = state.rangeEvents[state.ttCursorIdx];
    }
    const tr = state.summary?.trace;
    if (tr?.flight_recorder && tr.trigger_step !== null && tr.trigger_step !== undefined) {
      triggerFlowPulse(2.4);
    }
    const frWrapBanner = tr?.window_wrapped
      ? el(
          "div",
          { class: "fr-wrap-banner", role: "alert", "aria-live": "assertive" },
          el(
            "span",
            { class: "fr-wrap-title" },
            icon("window-wrap-warning", 14),
            text("WINDOW WRAPPED (PRE-WINDOW HISTORY EVICTED)")
          ),
          el(
            "span",
            { class: "mono" },
            text(
              `evicted: ${Number(tr.evicted_events || 0).toLocaleString()} · retained: ${Number(tr.event_count || 0).toLocaleString()}${tr.trigger_reason ? ` · trigger: ${tr.trigger_reason}` : ""}`
            )
          )
        )
      : null;

    if (tr?.trigger_reason) {
      const tp = triggerReasonPresentation(tr.trigger_reason);
      const tBtn = el(
        "button",
        {
          type: "button",
          class: "fr-trig-pill",
          dataset: { reason: tp.key },
          title: `Jump to ${tr.trigger_reason} trigger${tr.trigger_latency_us && tr.trigger_latency_us !== "0" ? ` (${tr.trigger_latency_us}µs > ${tr.trigger_threshold_us}µs)` : ""} (Shortcut: G)`,
        },
        icon(tp.icon, 12),
        text(`${tr.trigger_reason}${tr.trigger_event_id && tr.trigger_event_id !== "0" ? ` @ e${tr.trigger_event_id}` : ""} [G]`)
      );
      tBtn.addEventListener("click", () => jumpToTrigger());
      grp.append(tBtn);
    }
    tb.append(grp);

    const shell = el("div", { class: "canvas-shell" });
    const cv = el("canvas", { tabindex: "0", role: "application", "aria-label": "Folded causal DAG and swimlane timeline" });
    shell.append(cv);
    const dShell = el("div", { class: "canvas-shell density" });
    const dcv = el("canvas", { "aria-label": "Trace density overview strip" });
    dShell.append(dcv);

    // Time-Travel Scrubber Rail
    const evs = state.lodMode === "events" ? state.rangeEvents : [];
    const curEv = evs[state.ttCursorIdx] || null;
    const prevEv = state.ttCursorIdx > 0 ? evs[state.ttCursorIdx - 1] : null;
    const ttBar = el("div", { class: "tt-bar" });
    const backBtn = el(
      "button",
      { type: "button", class: "icon-btn", title: "Step Back ([)", "aria-label": "Step back", disabled: evs.length === 0 || state.ttCursorIdx <= 0 },
      icon("step-back", 14)
    );
    backBtn.addEventListener("click", () => stepTimeTravel(-1));
    const playBtn = el(
      "button",
      { type: "button", class: "icon-btn", title: "Play / Pause (Space)", "aria-label": state.ttPlaying ? "Pause playback" : "Play trace", "aria-pressed": state.ttPlaying ? "true" : "false", disabled: evs.length < 2 },
      icon(state.ttPlaying ? "pause" : "play", 14)
    );
    playBtn.addEventListener("click", () => togglePlayback());
    const fwdBtn = el(
      "button",
      { type: "button", class: "icon-btn", title: "Step Forward (])", "aria-label": "Step forward", disabled: evs.length === 0 || state.ttCursorIdx >= evs.length - 1 },
      icon("step-next", 14)
    );
    fwdBtn.addEventListener("click", () => stepTimeTravel(1));
    const spdSel = el(
      "select",
      { class: "preset-select", "aria-label": "Playback speed" },
      el("option", { value: "0.5" }, text("0.5×")),
      el("option", { value: "1" }, text("1×")),
      el("option", { value: "2" }, text("2×")),
      el("option", { value: "4" }, text("4×"))
    );
    spdSel.value = String(state.ttSpeed);
    spdSel.addEventListener("change", () => {
      state.ttSpeed = Number(spdSel.value) || 1;
      if (state.ttPlaying) {
        stopPlayback();
        startPlayback();
      }
    });
    const scrubber = el("input", {
      type: "range",
      class: "tt-scrubber",
      min: "0",
      max: String(Math.max(0, evs.length - 1)),
      value: String(state.ttCursorIdx),
      disabled: evs.length < 2,
      "aria-label": "Time-travel event scrubber",
      "aria-valuetext": curEv ? `e${curEv.event_id} · ${curEv.op || curEv.kind}` : "no events loaded",
    });
    scrubber.addEventListener("input", () => {
      stopPlayback();
      setTimeTravelIndex(Number(scrubber.value) || 0, true);
    });
    const ttReadout = el(
      "span",
      { class: "tt-readout" },
      text(curEv ? `e${curEv.event_id} (${state.ttCursorIdx + 1}/${evs.length})` : "Scrub: expand events")
    );
    ttBar.append(backBtn, playBtn, fwdBtn, spdSel, scrubber, ttReadout);

    // State-Diff Deltas & Watch-Pin Chips
    const watchBar = el("div", { class: "tt-watch-bar" });
    const prevIsGapOrStart = !prevEv || String(prevEv.kind || "") === "discontinuity_gap";
    const deltas = curEv ? computeStateDeltaClient(prevEv?.state || "", curEv.state || "") : [];
    const deltaMap = new Map(deltas.map((d) => [d.key, d]));
    let curObj = null;
    try {
      if (curEv?.state && curEv.state.trim().startsWith("{")) curObj = JSON.parse(curEv.state);
    } catch {
      curObj = null;
    }
    const watchStrip = el("div", { class: "watch-strip" });
    for (const wk of state.watchKeys) {
      if (curObj && !Object.prototype.hasOwnProperty.call(curObj, wk) && !deltaMap.has(wk)) continue;
      const val = curObj && Object.prototype.hasOwnProperty.call(curObj, wk) ? JSON.stringify(curObj[wk]) : "—";
      const d = deltaMap.get(wk);
      const unpin = el("button", { type: "button", "aria-label": `Unpin ${wk}`, title: `Unpin ${wk}` }, text("×"));
      unpin.addEventListener("click", () => {
        state.watchKeys = state.watchKeys.filter((k) => k !== wk);
        renderPanelIfMounted("timeline");
      });
      const tag = d ? (prevIsGapOrStart ? " · base" : d.kind === "added" ? " · new" : d.kind === "removed" ? " · del" : " · Δ") : "";
      watchStrip.append(
        el("span", { class: "watch-chip", title: `Pinned watch key: ${wk}` }, icon("pin", 11), text(`${wk}=${val}${tag}`), unpin)
      );
    }
    const deltaList = el("div", { class: "delta-list" });
    for (const d of deltas.slice(0, 6)) {
      const code = prevIsGapOrStart && d.kind === "added" ? "base" : d.kind === "added" ? "add" : d.kind === "removed" ? "del" : "chg";
      const sym = code === "base" ? "•" : code === "add" ? "+" : code === "del" ? "−" : "~";
      const txt =
        code === "base"
          ? `base ${d.key}: ${d.after}`
          : code === "add"
            ? `${sym} ${d.key}: ${d.after}`
            : code === "del"
              ? `${sym} ${d.key}: ${d.before}`
              : `${sym} ${d.key}: ${d.before} → ${d.after}`;
      deltaList.append(el("span", { class: `delta-row${state.ttPlaying ? " flash" : ""}`, dataset: { delta: code } }, text(txt)));
    }
    if (watchStrip.childNodes.length || deltaList.childNodes.length) {
      if (watchStrip.childNodes.length) watchBar.append(watchStrip);
      if (deltaList.childNodes.length) watchBar.append(deltaList);
    }

    timelineCanvas = cv;
    densityCanvas = dcv;
    bindTimelineInteraction(cv);
    attachCanvasResize(cv);
    attachCanvasResize(dcv);

    const strip = el(
      "div",
      { class: "detail-strip mono" },
      text(
        state.lodMode === "blocks"
          ? "Click a folded block pill to expand events · Wheel zooms · Drag/←/→ pans · v violation · g trigger"
          : "[ / ] step · Space play/pause · Click node to inspect or send to What-If (Alt+Shift+W)"
      )
    );
    if (frWrapBanner) body.append(frWrapBanner);
    body.append(tb, shell, dShell, ttBar);
    if (watchBar.childNodes.length) body.append(watchBar);
    body.append(strip);
    return;
  }

  if (panelId === "counterfactual") {
    const pad = el("div", { class: "panel-pad" });
    if (!state.tracePath) {
      pad.append(el("span", { class: "mono" }, text("Load a trace first, then select any event or packet to test a Counterfactual What-If patch.")));
      body.append(pad);
      return;
    }
    const targetId = state.cfTargetEventId || (state.selectedEvent ? String(state.selectedEvent.event_id) : state.summary?.monitor?.first_violating_event_id || "1");
    if (!state.cfTargetEventId) state.cfTargetEventId = targetId;

    const headRow = el(
      "div",
      { class: "section-head" },
      el("h3", { class: "section-title" }, text("Counterfactual \"What-If\" Seam Patch")),
      state.health.counterfactual_enabled
        ? el("span", { class: "badge tone-ok" }, text("● REPLAY ENABLED"))
        : el("span", { class: "cf-gate-badge" }, icon("lock", 11), text("GATED · READ-ONLY"))
    );
    pad.append(headRow);

    if (!state.health.counterfactual_enabled) {
      const cmd = "python tools/studio_server.py --root <dir> --allow-counterfactual";
      const cpBtn = el("button", { type: "button", class: "btn-subtle" }, text("Copy Launch Flag"));
      cpBtn.addEventListener("click", () => copyText(cmd, "Launch command copied"));
      pad.append(
        el(
          "div",
          { class: "lock-card" },
          el("span", { class: "badge tone-warn" }, icon("lock", 12), text("COUNTERFACTUAL REPLAY GATED")),
          el("p", null, text("Live deterministic seam replay is disabled by default. Restart the local 127.0.0.1 bridge with --allow-counterfactual to compare Original vs. patched What-If branches.")),
          el("pre", { class: "code-box" }, text(cmd)),
          cpBtn
        )
      );
      body.append(pad);
      return;
    }

    const tidIn = el("input", { class: "input-field", type: "text", size: "6", value: state.cfTargetEventId, "aria-label": "Target event ID", placeholder: "event_id" });
    tidIn.addEventListener("input", () => (state.cfTargetEventId = tidIn.value.trim()));
    const actSel = el(
      "select",
      { class: "preset-select", "aria-label": "Seam patch action" },
      el("option", { value: "drop" }, text("Drop event (gap marker)")),
      el("option", { value: "duplicate" }, text("Duplicate delivery")),
      el("option", { value: "delay_skew_ms" }, text("Clock skew (ms)")),
      el("option", { value: "inject_error" }, text("Inject error code")),
      el("option", { value: "override_rng" }, text("Override PRNG u64")),
      el("option", { value: "mutate_payload" }, text("Mutate JSON payload"))
    );
    actSel.value = state.cfAction;
    actSel.addEventListener("change", () => {
      state.cfAction = actSel.value;
      renderPanelIfMounted("counterfactual");
    });

    const form = el(
      "div",
      { class: "cf-form" },
      el("span", { class: "cf-field-label" }, text("Event e")),
      tidIn,
      el("span", { class: "cf-field-label" }, text("Action")),
      actSel
    );
    if (state.cfAction === "delay_skew_ms" || state.cfAction === "override_rng") {
      const valIn = el("input", { class: "input-field", type: "text", size: "8", value: state.cfIntValue, "aria-label": "Integer patch value" });
      valIn.addEventListener("input", () => (state.cfIntValue = valIn.value));
      form.append(valIn);
    } else if (state.cfAction === "inject_error") {
      const errIn = el("input", { class: "input-field", type: "text", size: "8", value: state.cfErrorCode, "aria-label": "Error code" });
      errIn.addEventListener("input", () => (state.cfErrorCode = errIn.value));
      form.append(errIn);
    }
    const runBtn = el("button", { type: "button", class: "btn-primary", disabled: state.cfRunning }, text(state.cfRunning ? "Replaying…" : "Run What-If"));
    runBtn.addEventListener("click", () => runCounterfactualReplay());
    form.append(runBtn);
    pad.append(form);

    if (state.cfAction === "mutate_payload") {
      const tfSel = el(
        "select",
        { class: "preset-select", "aria-label": "Target JSON field" },
        el("option", { value: "state" }, text("state snapshot")),
        el("option", { value: "input" }, text("input bytes")),
        el("option", { value: "output" }, text("output bytes"))
      );
      tfSel.value = state.cfTargetField;
      tfSel.addEventListener("change", () => (state.cfTargetField = tfSel.value));
      const pjIn = el("textarea", { class: "code-box wrap", rows: "2", "aria-label": "Replacement JSON payload" });
      pjIn.value = state.cfPayloadJson;
      pjIn.addEventListener("input", () => (state.cfPayloadJson = pjIn.value));
      pad.append(tfSel, pjIn);
    }

    if (state.cfError) {
      pad.append(el("div", { class: "cf-div-banner", role: "alert" }, text(state.cfError)));
    }
    if (state.cfResult) {
      const cr = state.cfResult;
      const divStep = cr.first_divergence_step;
      const rangeCnt = (cr.diff_ranges || []).length;
      const makeBranchBadge = (v, sawGap) => {
        const vp = verdictPresentation(String(v || "no_monitor"), Boolean(sawGap), false);
        return el("span", { class: `badge tone-${vp.tone}` }, icon(vp.svgIcon, 11), text(vp.label));
      };
      pad.append(
        el(
          "div",
          { class: "cf-div-banner" },
          el(
            "span",
            null,
            text(
              cr.identical_merkle
                ? "◆ IDENTICAL Merkle roots"
                : `◆ FIRST DIVERGENCE @ step ${divStep} (pruned ${cr.subtrees_pruned} subtrees)`
            )
          ),
          el("span", { class: "mono" }, text(`${rangeCnt} divergent ${rangeCnt === 1 ? "range" : "ranges"}`))
        ),
        el(
          "div",
          { class: "side-by-side" },
          el(
            "div",
            { class: "cf-pane", dataset: { branch: "original" } },
            el(
              "div",
              { class: "section-head" },
              el("span", { class: "cf-branch-tag" }, text("● ORIGINAL")),
              cr.has_monitor ? makeBranchBadge(cr.original_verdict, cr.original_saw_gap) : null
            ),
            makeKvList([
              ["events", String(cr.baseline_events)],
              ["merkle_root", `${shortDigest(cr.baseline_merkle_root, 16)}…`],
              ["rule", cr.original_rule_id || "all rules pass"],
              ["viol_event", cr.original_violating_event_id && cr.original_violating_event_id !== "0" ? `e${cr.original_violating_event_id}` : "—"],
              ["saw_gap", String(Boolean(cr.original_saw_gap))],
            ])
          ),
          el(
            "div",
            { class: "cf-pane", dataset: { branch: "counterfactual" } },
            el(
              "div",
              { class: "section-head" },
              el("span", { class: "cf-branch-tag" }, text("○ COUNTERFACTUAL")),
              cr.has_monitor ? makeBranchBadge(cr.counterfactual_verdict, cr.counterfactual_saw_gap) : null
            ),
            makeKvList([
              ["events", String(cr.counterfactual_events)],
              ["merkle_root", `${shortDigest(cr.counterfactual_merkle_root, 16)}…`],
              ["rule", cr.counterfactual_rule_id || (cr.counterfactual_verdict === "satisfied" ? "all rules pass" : "—")],
              ["viol_event", cr.counterfactual_violating_event_id && cr.counterfactual_violating_event_id !== "0" ? `e${cr.counterfactual_violating_event_id}` : "—"],
              ["saw_gap", String(Boolean(cr.counterfactual_saw_gap))],
            ])
          )
        )
      );
    }
    body.append(pad);
    return;
  }

  if (panelId === "services") {
    const shell = el("div", { class: "canvas-shell topology" });
    const cv = el("canvas", { "aria-label": "Distributed service topology graph" });
    shell.append(cv);
    topologyCanvas = cv;
    bindTopologyInteraction(cv);
    attachCanvasResize(cv);
    const pad = el("div", { class: "panel-pad" });
    pad.append(el("h3", { class: "section-title" }, text("Cross-Service Packets")));
    if (!state.topology?.packets?.length) {
      pad.append(el("span", { class: "mono" }, text("Load the 4-Service Exchange sample to inspect stitched service hops.")));
    } else {
      const list = el("ul", { class: "item-list mono" });
      for (const pk of state.topology.packets.slice(0, 20)) {
        const b = el(
          "button",
          { type: "button", class: "packet-row mono", title: pk.preview },
          el(
            "div",
            { class: "packet-head" },
            el("strong", null, text(`e${pk.event_id}`)),
            el("span", { class: "meta-pill" }, text(pk.actor)),
            el("span", null, text(pk.op))
          ),
          el("span", { class: "packet-preview" }, text(pk.preview))
        );
        b.addEventListener("click", () => {
          state.protocolInputText = pk.preview;
          state.protocolContentType = pk.preview.trim().startsWith("{") ? "application/json" : "application/octet-stream";
          focusOrOpenPanel("protocol");
        });
        list.append(el("li", null, b));
      }
      pad.append(list);
    }
    body.append(shell, pad);
    return;
  }

  if (panelId === "diff") {
    const tb = el("div", { class: "panel-toolbar" });
    tb.append(
      el(
        "span",
        { class: "mono" },
        text(
          state.diffData
            ? state.diffData.identical
              ? "IDENTICAL Merkle roots"
              : `${(state.diffData.ranges || []).length} divergent range(s)${state.diffData.truncated ? " (truncated)" : ""}`
            : "Load a baseline trace to run Merkle Diff."
        )
      )
    );
    const grp = el("div", { class: "toolbar-group" });
    const runBtn = el("button", { type: "button", class: "btn-primary", disabled: !state.tracePath || !state.diffBasePath }, text("Run Diff"));
    runBtn.addEventListener("click", () => runDiff());
    const prevBtn = el("button", { type: "button", class: "btn-subtle", disabled: !state.diffData?.ranges?.length }, text("Prev (p)"));
    prevBtn.addEventListener("click", () => {
      const len = state.diffData?.ranges?.length || 1;
      state.diffIndex = (state.diffIndex - 1 + len) % len;
      fetchDiffSlice();
      requestPaint(DIRTY_STATIC);
    });
    const nextBtn = el("button", { type: "button", class: "btn-subtle", disabled: !state.diffData?.ranges?.length }, text("Next (n)"));
    nextBtn.addEventListener("click", () => {
      const len = state.diffData?.ranges?.length || 1;
      state.diffIndex = (state.diffIndex + 1) % len;
      fetchDiffSlice();
      requestPaint(DIRTY_STATIC);
    });
    grp.append(runBtn, prevBtn, nextBtn);
    tb.append(grp);

    const shell = el("div", { class: "canvas-shell diff" });
    const cv = el("canvas", { "aria-label": "Merkle trace diff heatmap" });
    shell.append(cv);
    diffCanvas = cv;
    attachCanvasResize(cv);

    const pad = el("div", { class: "panel-pad" });
    const segs = alignDiffSegments(state.diffData);
    const baseTxt = state.diffSlice?.baseline?.length
      ? JSON.stringify(state.diffSlice.baseline, null, 2)
      : state.diffData?.identical
        ? "Identical Merkle root."
        : "—";
    const candTxt = state.diffSlice?.candidate?.length
      ? JSON.stringify(state.diffSlice.candidate, null, 2)
      : state.diffData?.identical
        ? "Identical Merkle root."
        : "—";
    pad.append(
      el(
        "div",
        { class: "side-by-side" },
        el(
          "div",
          null,
          el("h3", { class: "section-title" }, text(`Baseline Snapshot${state.diffSlice ? ` (pos ${state.diffSlice.start})` : ""}`)),
          el("pre", { class: "code-box" }, text(baseTxt))
        ),
        el(
          "div",
          null,
          el("h3", { class: "section-title" }, text(`Candidate Snapshot${state.diffSlice ? ` (pos ${state.diffSlice.start})` : ""}`)),
          el("pre", { class: "code-box" }, text(candTxt))
        )
      ),
      el("h3", { class: "section-title" }, text(`Divergent Ranges (${segs.length})`))
    );
    const rl = el("ul", { class: "item-list mono" });
    for (const seg of segs.slice(0, 32)) {
      rl.append(el("li", { class: "list-row" }, text(`Range #${seg.index}: pos ${seg.start} (+${seg.count} ev)`)));
    }
    pad.append(rl);
    body.append(tb, shell, pad);
    return;
  }

  if (panelId === "cause") {
    const pad = el("div", { class: "panel-pad" });
    const vp = currentVerdict();
    const mon = state.summary?.monitor;
    const tr = state.summary?.trace;
    const hasMeta = Boolean(mon || tr);
    const chipRow = el("div", { class: "kv-chip-strip" });
    const metaPairs = [
      ["rule_id", mon?.first_violating_rule_id || "—"],
      ["violating_event", mon?.first_violating_event_id ? `e${mon.first_violating_event_id}` : "—"],
      ["saw_gap", hasMeta ? String(Boolean(mon?.saw_gap || tr?.saw_gap)) : "—"],
      ["truncated", hasMeta ? String(Boolean(mon?.saw_truncation || tr?.saw_truncation)) : "—"],
      ["lossy", hasMeta ? String(Boolean(tr?.lossy || tr?.lossy_folded)) : "—"],
      ["causal_order_checked", mon ? String(Boolean(mon.causal_order_checked)) : "—"],
    ];
    for (const [k, v] of metaPairs) {
      chipRow.append(el("span", { class: "kv-chip" }, el("span", null, text(`${k}:`)), text(v)));
    }
    const cone = mon?.backward_cone_ids || [];
    const coneBox = el("div", { class: "cone-chips" });
    const violId = String(mon?.first_violating_event_id || "");
    cone.forEach((cid, idx) => {
      if (idx > 0) coneBox.append(el("span", { class: "menu-shortcut" }, text("→")));
      const isV = violId !== "" && String(cid) === violId;
      const evObj = state.rangeEvents.find((e) => String(e.event_id) === String(cid));
      const label = evObj ? `e${cid} · ${evObj.op || evObj.kind}` : `e${cid}`;
      const chip = el(
        "button",
        { type: "button", class: `cone-chip${isV ? " violating" : ""}` },
        text(isV ? `✕ ${label}` : label)
      );
      chip.addEventListener("click", async () => {
        focusOrOpenPanel("timeline");
        if (state.lodMode !== "events") await expandAt(0, 128);
        const ev = state.rangeEvents.find((e) => String(e.event_id) === String(cid));
        if (ev) {
          state.selectedEvent = ev;
          renderPanelIfMounted("inspector");
          requestPaint(DIRTY_STATIC | DIRTY_FLOW);
        }
      });
      coneBox.append(chip);
    });
    if (!cone.length) coneBox.append(el("span", { class: "mono" }, text("No violation causal cone active.")));
    pad.append(
      el("div", { class: "section-head" }, el("span", { class: `badge tone-${vp.tone}` }, text(`${vp.icon} ${vp.label}`)), el("span", { class: "mono" }, text(vp.detail))),
      chipRow,
      el("h3", { class: "section-title" }, text(`Backward Causal Cone (${cone.length})`)),
      coneBox
    );
    body.append(pad);
    return;
  }

  if (panelId === "bundle") {
    const pad = el("div", { class: "panel-pad" });
    const bnd = state.summary?.bundle;
    if (!bnd) {
      pad.append(el("span", { class: "mono" }, text("No .rfbundle v1 loaded. Select a sample or bundle in Explorer.")));
      body.append(pad);
      return;
    }
    const vp = currentVerdict();
    const copyRootBtn = el("button", { type: "button", class: "btn-subtle" }, text("Copy Root"));
    copyRootBtn.addEventListener("click", () => copyText(bnd.trace_merkle_root, "Merkle root copied"));
    const copyTlaBtn = el("button", { type: "button", class: "btn-subtle", disabled: !bnd.tla_preview }, text("Copy TLA+"));
    copyTlaBtn.addEventListener("click", () => copyText(bnd.tla_preview, "TLA+ copied"));
    const copySmtBtn = el("button", { type: "button", class: "btn-subtle", disabled: !bnd.smt_preview }, text("Copy SMT"));
    copySmtBtn.addEventListener("click", () => copyText(bnd.smt_preview, "SMT-LIB2 copied"));

    const mpre = makeFormalPre(bnd.tla_preview, "tla");
    mpre.classList.add("wrap");
    const spre = makeFormalPre(bnd.smt_preview, "smt");
    spre.classList.add("wrap");
    pad.append(
      el("div", { class: "section-head" }, el("span", { class: `badge tone-${vp.tone}` }, text(`${vp.icon} ${vp.label}`)), copyRootBtn),
      makeKvList([
        ["verified", String(Boolean(bnd.verified))],
        ["trace_format", String(bnd.trace_format || "—")],
        ["trace_events", String(bnd.trace_event_count ?? "—")],
        ["monitor_status", String(bnd.monitor_status || "—")],
        ["monitor_rechecked", String(Boolean(bnd.monitor_rechecked))],
        ["minimized", bnd.minimized ? "true" : "false (irreducible)"],
        ["merkle_root", bnd.trace_merkle_root ? `${shortDigest(bnd.trace_merkle_root, 16)}…` : "—"],
        ["binding_hash_0x08", bnd.binding_hash ? `${shortDigest(bnd.binding_hash, 16)}…` : "—"],
        ["causal_order_checked", String(Boolean(bnd.causal_order_checked))],
      ]),
      el("div", { class: "section-head" }, el("h3", { class: "section-title" }, text("TLA+ Specification Preview")), copyTlaBtn),
      el("details", { open: false }, el("summary", null, text("trace.ndjson + TraceSpec.tla")), mpre),
      el("div", { class: "section-head" }, el("h3", { class: "section-title" }, text("SMT-LIB2 (QF_LIA) Query Preview")), copySmtBtn),
      el("details", { open: false }, el("summary", null, text("SMT-LIB2 assertion script")), spre)
    );
    body.append(pad);
    return;
  }

  if (panelId === "inspector") {
    const pad = el("div", { class: "panel-pad" });
    const tr = state.summary?.trace;
    const cliCmd = buildCliCommand(state.tracePath, state.specPath, state.bundlePath, state.diffBasePath, state.activePanel);
    const copyCli = el("button", { type: "button", class: "btn-subtle", disabled: !cliCmd }, text("Copy CLI"));
    copyCli.addEventListener("click", () => copyText(cliCmd, "CLI command copied"));
    pad.append(
      el("h3", { class: "section-title" }, text("Active Artifact")),
      makeKvList([
        ["trace", state.tracePath || "—"],
        ["format", tr?.format || "—"],
        ["events", tr ? String(tr.event_count) : "—"],
        ["merkle_root", tr?.merkle_root ? shortDigest(tr.merkle_root, 16) : "—"],
      ]),
      el("h3", { class: "section-title" }, text("Selected Item"))
    );
    if (state.selectedEvent) {
      const cfBtn = el("button", { type: "button", class: "btn-subtle" }, text("What-If…"));
      cfBtn.addEventListener("click", () => {
        state.cfTargetEventId = String(state.selectedEvent.event_id);
        focusOrOpenPanel("counterfactual");
      });
      pad.append(
        el("div", { class: "section-head" }, el("span", { class: "meta-pill" }, text(`Selected e${state.selectedEvent.event_id}`)), cfBtn),
        makeKvList([
          ["event_id", String(state.selectedEvent.event_id)],
          ["actor_id", String(state.selectedEvent.actor_id)],
          ["kind", String(state.selectedEvent.kind)],
          ["op", String(state.selectedEvent.op || state.selectedEvent.op_descriptor || "—")],
        ]),
        el("pre", { class: "code-box" }, text(JSON.stringify(state.selectedEvent, null, 2)))
      );
    } else if (state.selectedBlock) {
      pad.append(el("pre", { class: "code-box" }, text(JSON.stringify(state.selectedBlock, null, 2))));
    } else {
      pad.append(el("pre", { class: "code-box" }, text("Click a folded block pill or event node.")));
    }
    pad.append(
      el("div", { class: "section-head" }, el("h3", { class: "section-title" }, text("CLI Repro")), copyCli),
      el("pre", { class: "code-box" }, text(cliCmd || "—"))
    );
    body.append(pad);
    return;
  }

  if (panelId === "protocol") {
    const pad = el("div", { class: "panel-pad" });
    const ctSel = el("select", { class: "preset-select", "aria-label": "Payload content type" },
      el("option", { value: "application/octet-stream" }, text("Auto-detect")),
      el("option", { value: "application/x-replayfold-exchange" }, text("Exchange 72B")),
      el("option", { value: "application/x-replayfold-wire32" }, text("wire32 32B")),
      el("option", { value: "application/fix" }, text("FIX (SOH / |)")),
      el("option", { value: "application/json" }, text("JSON Order"))
    );
    ctSel.value = state.protocolContentType;
    ctSel.addEventListener("change", () => (state.protocolContentType = ctSel.value));

    const inp = el("textarea", {
      class: "code-box",
      rows: "3",
      "aria-label": "Protocol payload input",
      placeholder: 'Paste FIX (8=FIX.4.2|35=D|...), JSON ({"oid":1,"qty":10}), or hex wire32...',
    });
    inp.value = state.protocolInputText || state.protocolInputHex || '{"oid":1,"side":"buy","qty":4,"px":100}';
    const runBtn = el("button", { type: "button", class: "btn-primary" }, text("Decode via C99 Plugin"));
    runBtn.addEventListener("click", () => {
      const val = inp.value.trim();
      state.protocolInputText = val;
      const isHex = /^[0-9a-fA-F]+$/.test(val) && val.length >= 2 && val.length % 2 === 0;
      const args = isHex
        ? { content_type: state.protocolContentType, hex: val }
        : { content_type: state.protocolContentType, text: val };
      invokePluginCommand("io.replayfold.protocol-decoder", "decode", args);
    });
    const descBtn = el("button", { type: "button", class: "btn-subtle" }, text("Describe Formats"));
    descBtn.addEventListener("click", () => invokePluginCommand("io.replayfold.protocol-decoder", "describe", {}));

    pad.append(
      el("div", { class: "section-head" }, el("h3", { class: "section-title" }, text("Native C99 Protocol Decoder")), el("span", { class: "meta-pill", title: "Exported strictly via single C99 entry symbol rf_plugin_init_v1" }, text("rf_plugin_init_v1"))),
      el("div", { class: "toolbar-group" }, ctSel, runBtn, descBtn),
      inp,
      el("h3", { class: "section-title" }, text("Decoded Output")),
      el(
        "pre",
        { class: "code-box wrap tall" },
        text(
          state.protocolResult
            ? (() => {
                const clone = structuredClone(state.protocolResult);
                if (typeof clone?.result?.payload === "string") {
                  try {
                    clone.result.payload = JSON.parse(clone.result.payload);
                  } catch {
                    // keep string payload as-is
                  }
                }
                return JSON.stringify(clone, null, 2);
              })()
            : "Click 'Decode via C99 Plugin' to execute the native ABI decoder."
        )
      )
    );
    body.append(pad);
    return;
  }

  if (panelId === "problems") {
    const pad = el("div", { class: "panel-pad" });
    const items = [];
    const mon = state.summary?.monitor;
    const vp = currentVerdict();
    if (state.summaryError) {
      items.push(["tone-conflict", "CONFLICT", state.summaryError]);
    } else if (vp.key === "conflict") {
      items.push(["tone-conflict", "CONFLICT", vp.detail]);
    }
    if (mon?.status === "violated") {
      items.push(["tone-danger", "VIOLATED", `${mon.first_violating_rule_id} at event #${mon.first_violating_event_id}`]);
    }
    if (mon?.saw_gap || state.summary?.trace?.saw_gap) {
      items.push(["tone-warn", "GAP", "Dropped-event discontinuity present; safety certification blocked."]);
    }
    if (mon?.saw_truncation || state.summary?.trace?.saw_truncation) {
      items.push(["tone-warn", "TRUNCATED", "Payload truncation present."]);
    }
    if (state.summary?.trace?.lossy || state.summary?.trace?.lossy_folded) {
      items.push(["tone-warn", "LOSSY", "Lossy-folded trace; complete certification blocked."]);
    }
    for (const pe of state.pluginErrors) {
      items.push(["tone-danger", "PLUGIN", `${pe.code}: ${pe.message}`]);
    }
    const list = el("ul", { class: "item-list mono" });
    for (const [tone, tag, msg] of items) {
      list.append(el("li", { class: "list-row" }, el("span", { class: `badge ${tone}` }, text(tag)), el("span", null, text(msg))));
    }
    if (!items.length) list.append(el("li", { class: "list-row" }, text("No active problems, gaps, or plugin errors.")));
    pad.append(el("h3", { class: "section-title" }, text(`Problems & Honesty Audits (${items.length})`)), list);
    body.append(pad);
    return;
  }

  if (panelId === "git") {
    const tb = el("div", { class: "panel-toolbar" });
    tb.append(el("span", { class: "mono" }, text(state.gitStatus?.available ? `${state.gitStatus.branch} @ ${state.gitStatus.head}${state.gitStatus.clean ? " (clean)" : " (dirty)"}` : "Git unavailable")));
    const grp = el("div", { class: "toolbar-group" });
    const refBtn = el("button", { type: "button", class: "btn-subtle" }, text("Refresh"));
    refBtn.addEventListener("click", () => loadGitData(true));
    const diffBtn = el("button", { type: "button", class: "btn-subtle" }, text("Working Diff"));
    diffBtn.addEventListener("click", () => loadGitDiff(""));
    grp.append(refBtn, diffBtn);
    tb.append(grp);

    const pad = el("div", { class: "panel-pad" });
    if (state.gitStatus?.bundle_correlation) {
      const bc = state.gitStatus.bundle_correlation;
      const kv = makeKvList([
        ["bundle", bc.bundle],
        ["HEAD", bc.head],
        ["merkle_root", shortDigest(bc.merkle_root, 16)],
        ["note", bc.note],
      ]);
      const firstDd = kv.querySelector("dd");
      if (firstDd) {
        firstDd.classList.add("kv-ellipsis");
        firstDd.title = String(bc.bundle || "");
      }
      pad.append(el("h3", { class: "section-title" }, text("Bundle ↔ Commit Correlation")), kv);
    }
    pad.append(el("h3", { class: "section-title" }, text("Recent Commits")));
    const cl = el("ul", { class: "item-list mono" });
    for (const c of state.gitLog.slice(0, 12)) {
      const b = el("button", { type: "button", class: "list-row" }, el("span", null, text(`${c.short} ${c.subject}`)));
      b.addEventListener("click", () => loadGitDiff(c.sha));
      cl.append(el("li", null, b));
    }
    pad.append(cl);
    if (state.gitDiff?.diff) {
      pad.append(el("h3", { class: "section-title" }, text(`Diff${state.gitDiff.truncated ? " (truncated)" : ""}`)));
      const dbox = el("div", { class: "code-box tall" });
      for (const ln of state.gitDiff.diff.split("\n").slice(0, 200)) {
        const cls = ln.startsWith("+") && !ln.startsWith("+++") ? "add" : ln.startsWith("-") && !ln.startsWith("---") ? "del" : ln.startsWith("@@") ? "hunk" : "";
        dbox.append(el("span", { class: `git-diff-line ${cls}` }, text(ln)));
      }
      pad.append(dbox);
    }
    body.append(tb, pad);
    return;
  }

  if (panelId === "terminal") {
    if (!state.terminalStatus.enabled) {
      const flagCmd = "python tools/studio_server.py --root <dir> --enable-terminal";
      const cpBtn = el("button", { type: "button", class: "btn-subtle" }, text("Copy Launch Command"));
      cpBtn.addEventListener("click", () => copyText(flagCmd, "Launch command copied"));
      body.append(
        el(
          "div",
          { class: "lock-card" },
          el("span", { class: "badge tone-warn" }, icon("lock", 12), text("TERMINAL DISABLED")),
          el("p", null, text("The integrated shell terminal is disabled by default for security. Restart the local 127.0.0.1 bridge with --enable-terminal and supply the session bearer token printed to stderr.")),
          el("pre", { class: "code-box" }, text(flagCmd)),
          cpBtn
        )
      );
      return;
    }
    if (!state.terminalToken) {
      const tokIn = el("input", { class: "input-field", type: "password", placeholder: "Paste TERMINAL_TOKEN from stderr…", "aria-label": "Terminal session bearer token" });
      const unlockBtn = el("button", { type: "button", class: "btn-primary" }, text("Unlock Session"));
      unlockBtn.addEventListener("click", () => {
        state.terminalToken = tokIn.value.trim();
        if (!state.terminalToken) return;
        updateStatusBar();
        renderPanelIfMounted("terminal");
      });
      body.append(
        el(
          "div",
          { class: "lock-card" },
          el("span", { class: "badge tone-info" }, icon("lock", 12), text("SESSION AUTH REQUIRED")),
          el("p", null, text("Enter the per-session bearer token printed to stderr (kept strictly in memory, never saved to localStorage).")),
          el("div", { class: "toolbar-group" }, tokIn, unlockBtn)
        )
      );
      return;
    }
    const tb = el("div", { class: "panel-toolbar" });
    const grp = el("div", { class: "toolbar-group" });
    const qVer = el("button", { type: "button", class: "btn-subtle" }, text("replayfold --version"));
    qVer.addEventListener("click", () => runTerminalCommand("replayfold --version"));
    const qClr = el("button", { type: "button", class: "btn-subtle" }, text("Clear"));
    qClr.addEventListener("click", () => { state.terminalLines = []; renderPanelIfMounted("terminal"); });
    const qKill = el("button", { type: "button", class: "btn-subtle", disabled: !state.terminalRunning }, text("Kill"));
    qKill.addEventListener("click", () => killTerminalCommand());
    grp.append(qVer, qClr, qKill);
    tb.append(el("span", { class: "badge tone-ok" }, text("SESSION ACTIVE")), grp);

    const out = el("pre", { class: "terminal-output" });
    for (const ln of state.terminalLines) {
      out.append(el("span", { class: ln.cls || "" }, text(ln.text)));
    }
    const inp = el("input", { class: "terminal-input", type: "text", placeholder: "Enter workspace command…", "aria-label": "Terminal command input" });
    const runBtn = el("button", { type: "button", class: "btn-primary", disabled: state.terminalRunning }, text("Run"));
    const submit = () => {
      const cmd = inp.value.trim();
      if (!cmd) return;
      inp.value = "";
      runTerminalCommand(cmd);
    };
    runBtn.addEventListener("click", submit);
    inp.addEventListener("keydown", (e) => {
      if (e.key === "Enter") submit();
      else if (e.key === "ArrowUp" && state.terminalHistory.length) {
        state.terminalHistIdx = Math.max(0, state.terminalHistIdx < 0 ? state.terminalHistory.length - 1 : state.terminalHistIdx - 1);
        inp.value = state.terminalHistory[state.terminalHistIdx];
      } else if (e.key === "ArrowDown" && state.terminalHistory.length) {
        state.terminalHistIdx = Math.min(state.terminalHistory.length - 1, state.terminalHistIdx + 1);
        inp.value = state.terminalHistory[state.terminalHistIdx];
      }
    });
    const row = el("div", { class: "terminal-input-row" }, el("span", { class: "terminal-prompt" }, text(`${state.terminalStatus.cwd_name}>`)), inp, runBtn);
    body.append(el("div", { class: "terminal-shell" }, tb, out, row));
    out.scrollTop = out.scrollHeight;
    return;
  }

  if (panelId === "chaos") {
    const pad = el("div", { class: "panel-pad" });
    const tb = el("div", { class: "panel-toolbar" });
    const loadBtn = el("button", { type: "button", class: "btn-subtle" }, icon("chaos-explore", 13), text(" Load Report"));
    loadBtn.addEventListener("click", () => loadChaosReport("explore_report.json"));
    const grp = el("div", { class: "toolbar-group" }, loadBtn);
    tb.append(el("span", { class: "mono" }, text("PCT Chaos Explorer")), grp);
    pad.append(tb);

    if (!state.chaosData) {
      const empty = el(
        "div",
        { class: "chaos-empty-frame" },
        el("img", { src: "/chaos-empty-motif.svg", class: "chaos-empty-motif", alt: "" }),
        el("strong", null, text("No chaos exploration report loaded")),
        el("span", { class: "mono" }, text("Run replayfold explore --out-dir ... or click Load Report above."))
      );
      pad.append(empty);
      body.append(pad);
      return;
    }

    const rep = state.chaosData;
    const kpis = el(
      "div",
      { class: "ci-metric-grid" },
      el("div", { class: "kpi-card" }, el("span", null, text("Trials")), el("strong", { class: "num" }, text(String(rep.trials_run ?? 0)))),
      el("div", { class: "kpi-card" }, el("span", null, text("Unique States")), el("strong", { class: "num" }, text(String(rep.unique_states_total ?? 0)))),
      el("div", { class: "kpi-card" }, el("span", null, text("Violations")), el("strong", { class: `num${Number(rep.violations_found || 0) > 0 ? " tone-danger-text" : " tone-ok-text"}` }, text(String(rep.violations_found ?? 0)))),
      el("div", { class: "kpi-card" }, el("span", null, text("Winning Seed")), el("strong", { class: "num" }, text(rep.found_violation ? String(rep.winning_seed) : "—")))
    );
    pad.append(kpis);

    const actionRow = el("div", { class: "chaos-action-row" });
    if (rep.found_violation && rep.bundle_path) {
      const irreducible = Number(rep.minimized_failing_events) >= Number(rep.original_failing_events);
      const minLabel = irreducible
        ? `Inspect .rfbundle (irreducible ${rep.minimized_failing_events}/${rep.original_failing_events} ev)`
        : `Inspect Minimized .rfbundle (${rep.minimized_failing_events}/${rep.original_failing_events} ev)`;
      const minBtn = el(
        "button",
        { type: "button", class: "chaos-min-pill" },
        icon("bundle", 12),
        text(minLabel)
      );
      minBtn.addEventListener("click", async () => {
        await loadSelection("chaos_minimized.rftb", "bounded_queue.rfspec", rep.bundle_path, "");
        await jumpToViolation();
      });
      actionRow.append(minBtn);
    }
    actionRow.append(
      el(
        "div",
        { class: "chaos-legend" },
        el("span", null, text("─ Unique states")),
        el("span", { class: "tone-danger-text" }, text("◆ Violation")),
        el("span", null, text("◎ Winning seed"))
      )
    );
    pad.append(actionRow);

    const shell = el("div", { class: "chaos-curve-shell" });
    const cv = el("canvas", { class: "chaos-curve-canvas", "aria-label": "Unique state coverage convergence curve" });
    shell.append(cv);
    chaosCanvas = cv;
    attachCanvasResize(cv);
    pad.append(shell);

    const tbl = el("table", { class: "data-table" });
    const head = el("tr");
    ["Trial", "Seed", "Events", "Unique", "Status"].forEach((h) => head.append(el("th", null, text(h))));
    tbl.append(el("thead", null, head));
    const tbEl = el("tbody");
    (rep.trials || []).slice(0, 60).forEach((pt) => {
      const tr = el("tr");
      const tone = pt.status === "violated" ? "tone-danger" : pt.status === "inconclusive_due_to_gap" ? "tone-warn" : "tone-ok";
      tr.append(
        el("td", { class: "num" }, text(String(pt.trial))),
        el("td", { class: "num" }, text(String(pt.seed))),
        el("td", { class: "num" }, text(String(pt.events))),
        el("td", { class: "num" }, text(String(pt.unique_states))),
        el("td", null, el("span", { class: `badge ${tone}` }, text(String(pt.status).toUpperCase())))
      );
      tbEl.append(tr);
    });
    tbl.append(tbEl);
    pad.append(tbl);
    body.append(pad);
    requestPaint(DIRTY_STATIC);
    return;
  }

  if (panelId === "rfspec") {
    const pad = el("div", { class: "panel-pad" });
    const tb = el("div", { class: "panel-toolbar" });
    const sel = el("select", { class: "preset-select", "aria-label": "Choose spec file" });
    const specFiles = state.artifacts.filter((a) => a.path.endsWith(".rfspec") || a.path.endsWith(".json")).slice(0, 24);
    const chosen = state.rfspecData?.path || state.specPath || "bounded_queue.rfspec";
    for (const sf of specFiles) {
      sel.append(el("option", { value: sf.path, selected: sf.path === chosen ? "selected" : null }, text(sf.path)));
    }
    const loadBtn = el("button", { type: "button", class: "btn-subtle" }, icon("rfspec", 13), text(" Parse"));
    loadBtn.addEventListener("click", () => loadRfspecFile(sel.value || chosen));
    tb.append(sel, loadBtn);
    pad.append(tb);

    if (!state.rfspecData) {
      pad.append(el("p", { class: "mono" }, text("Select a .rfspec file and click Parse for syntax coloring & verdict gutters.")));
      body.append(pad);
      return;
    }
    const sd = state.rfspecData;
    const ruleByLine = new Map();
    for (const rl of sd.parsed?.rules || []) {
      if (rl.line) ruleByLine.set(Number(rl.line), rl);
    }
    const violRule = String(state.summary?.monitor?.first_violating_rule_id || "");
    const violEv = state.summary?.monitor?.first_violating_event_id;
    const monStatus = String(state.summary?.monitor?.status || "");

    const metaRow = el(
      "div",
      { class: "toolbar-group" },
      el("span", { class: `badge ${sd.valid ? "tone-info" : "tone-danger"}` }, text(sd.valid ? "✓ SYNTAX OK" : "✕ SYNTAX ERROR")),
      violRule ? el("span", { class: "badge tone-danger" }, text(`✕ RUNTIME: ${violRule}`)) : null,
      el("span", { class: "meta-pill" }, text(`${sd.parsed?.rule_count ?? 0} rules`)),
      sd.parsed?.spec_hash ? el("span", { class: "meta-pill", title: sd.parsed.spec_hash }, text(`hash: ${shortDigest(sd.parsed.spec_hash, 12)}`)) : null
    );
    pad.append(metaRow);

    const ed = el("div", { class: "rfspec-editor", role: "region", "aria-label": ".rfspec source viewer" });
    const lines = String(sd.raw_text || "").split("\n").slice(0, 200);
    lines.forEach((ln, idx) => {
      const lnum = idx + 1;
      const rl = ruleByLine.get(lnum);
      const isViol = rl && violRule && rl.id === violRule;
      const gutterCls = !rl ? "" : isViol ? "fail" : monStatus === "inconclusive_due_to_gap" ? "gap" : monStatus === "satisfied" ? "ok" : "";
      const codeSpan = el("span", { class: "rfspec-code" });
      for (const tok of tokenizeRfspecLine(ln)) {
        if (tok.cls) codeSpan.append(el("span", { class: tok.cls }, text(tok.text)));
        else codeSpan.append(text(tok.text));
      }
      let badgeEl = null;
      if (isViol) {
        badgeEl = el("button", { type: "button", class: "badge tone-danger", title: "Jump to violating DAG event" }, text(`✕ e${violEv || "?"}`));
        badgeEl.addEventListener("click", () => jumpToViolation());
      } else if (rl && monStatus === "satisfied") {
        badgeEl = el("span", { class: "badge tone-ok" }, text("✓ OK"));
      }
      ed.append(
        el(
          "div",
          { class: `rfspec-line${isViol ? " violated" : ""}` },
          el("span", { class: `rfspec-ln${isViol ? " violated" : ""}` }, text(String(lnum))),
          el("span", { class: `rfspec-gutter ${gutterCls}` }),
          codeSpan,
          badgeEl
        )
      );
    });
    pad.append(ed);
    body.append(pad);
    return;
  }

  if (panelId === "gate") {
    const pad = el("div", { class: "panel-pad" });
    const tb = el("div", { class: "panel-toolbar" });
    const runBtn = el("button", { type: "button", class: "btn-primary", disabled: state.gateLoading }, icon("ci-gate", 13), text(state.gateLoading ? " Evaluating…" : " Run Gate"));
    runBtn.addEventListener("click", () => runCiGateQuery());
    const cpBtn = el(
      "button",
      { type: "button", class: "btn-subtle", disabled: !state.gateData },
      icon("copy-md", 13),
      text(" Copy PR Markdown")
    );
    cpBtn.addEventListener("click", () => copyText(formatCiGateMarkdown(state.gateData), "PR Markdown copied"));
    tb.append(runBtn, cpBtn);
    pad.append(tb);

    if (state.gateError) {
      pad.append(el("span", { class: "badge tone-danger" }, text(state.gateError)));
    }
    if (!state.gateData) {
      pad.append(el("p", { class: "mono" }, text("Click Run Gate to evaluate baseline vs candidate against the active .rfspec/JSON spec.")));
      body.append(pad);
      return;
    }
    const g = state.gateData;
    const pres = deriveCiGateVerdict(g);
    const heroCls = pres.verdict === "PASS" ? "pass" : pres.verdict === "INCONCLUSIVE_DUE_TO_GAP" ? "gap" : "fail";
    pad.append(
      el(
        "div",
        { class: `ci-hero-banner ${heroCls}`, role: "status" },
        el("strong", null, text(`${pres.glyph} CI Gate: ${pres.label}`)),
        el("span", { class: "mono" }, text(`${g.baseline_label} → ${g.candidate_label}`))
      )
    );
    pad.append(
      el(
        "div",
        { class: "ci-metric-grid" },
        el(
          "div",
          { class: "kpi-card" },
          el("span", null, text("Monitor")),
          el(
            "strong",
            {
              class:
                g.monitor_status === "violated"
                  ? "tone-danger-text"
                  : g.monitor_status === "inconclusive_due_to_gap"
                    ? "tone-warn-text"
                    : "tone-ok-text",
            },
            text(String(g.monitor_status || "—").toUpperCase())
          )
        ),
        el("div", { class: "kpi-card" }, el("span", null, text("Diff Segments")), el("strong", { class: "num" }, text(String(g.diff_segments ?? 0)))),
        el("div", { class: "kpi-card" }, el("span", null, text("Subtrees Pruned")), el("strong", { class: "num" }, text(String(g.subtrees_pruned ?? 0))))
      )
    );

    if (pres.p50Delta || pres.p99Delta) {
      const addBar = (lbl, d) => {
        if (!d) return null;
        const maxV = Math.max(1, d.base, d.cand);
        const bw = `${Math.round((d.base / maxV) * 100)}%`;
        const cw = `${Math.round((d.cand / maxV) * 100)}%`;
        const deltaCls = d.dir === "up" ? "ci-delta-up" : d.dir === "down" ? "ci-delta-down" : "ci-delta-flat";
        const bFill = el("div", { class: "ci-bar-fill base" });
        setGeom(bFill, "--bar-w", bw);
        const cFill = el("div", { class: `ci-bar-fill ${d.dir === "up" ? "reg" : "ok"}` });
        setGeom(cFill, "--bar-w", cw);
        return el(
          "div",
          null,
          el("div", { class: "ci-bar-row" }, el("span", null, text(`${lbl} base`)), el("div", { class: "ci-bar-track" }, bFill), el("span", { class: "num" }, text(`${d.base} us`))),
          el("div", { class: "ci-bar-row" }, el("span", null, text(`${lbl} cand`)), el("div", { class: "ci-bar-track" }, cFill), el("span", { class: deltaCls }, text(`${d.arrow} ${d.cand} us (${d.pct > 0 ? "+" : ""}${d.pct}%)`)))
        );
      };
      const b50 = addBar("p50", pres.p50Delta);
      const b99 = addBar("p99", pres.p99Delta);
      if (b50) pad.append(b50);
      if (b99) pad.append(b99);
    } else {
      pad.append(el("span", { class: "meta-pill" }, text("Latency percentiles: n/a (no lat_us / duration_us recorded)")));
    }

    if (Array.isArray(g.failure_reasons) && g.failure_reasons.length) {
      for (const r of g.failure_reasons) {
        const alertRow = el("div", { class: "ci-alert-row" }, icon("violation", 13), text(r));
        pad.append(alertRow);
      }
    }
    pad.append(
      el(
        "details",
        { open: false },
        el("summary", null, text("PR Markdown preview")),
        el("pre", { class: "code-box wrap" }, text(formatCiGateMarkdown(g)))
      )
    );
    body.append(pad);
    return;
  }

  if (panelId.startsWith("plugin:")) {
    renderDeclarativePluginPanel(panelId.slice(7), body);
    return;
  }
}

function renderDeclarativePluginPanel(pluginId, body) {
  const plugin = state.plugins.find((p) => p.id === pluginId);
  const pad = el("div", { class: "panel-pad" });
  if (!plugin) {
    pad.append(text(`Plugin '${pluginId}' not discovered.`));
    body.append(pad);
    return;
  }
  const tb = el("div", { class: "panel-toolbar" });
  tb.append(el("span", { class: "mono" }, text(`${plugin.id} v${plugin.version}`)));
  const grp = el("div", { class: "toolbar-group" });
  for (const cmd of plugin.ui?.commands || []) {
    const b = el("button", { type: "button", class: "btn-subtle" }, text(cmd.title || cmd.id));
    b.addEventListener("click", () => {
      const defArgs =
        cmd.id === "capture_snapshot"
          ? { samples: 4, interval_ms: 0 }
          : cmd.id === "ingest_io_log"
            ? { log_text: '{"op":"open","path":"wal.db","bytes":0,"latency_us":18,"status":0,"timestamp_ns":"100","actor_id":"1"}\n{"op":"fsync","path":"wal.db","bytes":4096,"latency_us":420,"status":0,"timestamp_ns":"200","actor_id":"1"}\n', format: "jsonl" }
            : cmd.id === "cppcheck.import_xml"
              ? { xml_text: '<?xml version="1.0"?><results version="2"><errors><error id="nullPointer" severity="error" msg="Possible null deref" cwe="476"><location file="src/app.cpp" line="42"/></error></errors></results>' }
              : cmd.id === "valgrind.import_xml"
                ? { xml_text: '<?xml version="1.0"?><valgrindoutput><protocolversion>4</protocolversion><tool>helgrind</tool><error><unique>0x1</unique><tid>2</tid><kind>Race</kind><xwhat><text>Possible data race</text></xwhat><stack><frame><fn>worker</fn><file>w.cpp</file><line>17</line></frame></stack></error></valgrindoutput>' }
                : {};
      invokePluginCommand(plugin.id, cmd.id, defArgs);
    });
    grp.append(b);
  }
  tb.append(grp);
  body.append(tb);

  const cached = state.pluginResults.get(pluginId);
  if (!cached) {
    pad.append(el("span", { class: "mono" }, text("Run a command above to populate this declarative plugin panel.")));
    body.append(pad);
    return;
  }
  if (!cached.ok) {
    pad.append(el("span", { class: "badge tone-danger" }, text("ERROR")), el("pre", { class: "code-box" }, text(JSON.stringify(cached.data, null, 2))));
    body.append(pad);
    return;
  }
  const viewType = plugin.ui?.panels?.[0]?.view_type || "kv_inspector";
  const schemaData = validatePluginPanelPayload(viewType, cached.data?.result);
  if (schemaData.kind === "diagnostics") {
    for (const item of schemaData.items) {
      const tone = item.status === "violated" ? "tone-danger" : "tone-warn";
      pad.append(
        el(
          "div",
          { class: "list-row" },
          el("span", { class: `badge ${tone}` }, text(item.code)),
          el("span", null, text(item.message)),
          item.location ? el("span", { class: "menu-shortcut" }, text(`${item.location.path}:${item.location.line}`)) : null
        )
      );
    }
  } else if (schemaData.kind === "timeseries") {
    const samples = schemaData.samples;
    const last = samples[samples.length - 1] || {};
    const vals = samples.map((s) => Number(s.rss_bytes || 0));
    const maxV = Math.max(1, ...vals);
    const minV = Math.min(...vals);
    const span = Math.max(1, maxV - minV);
    const kpis = el(
      "div",
      { class: "telemetry-kpis" },
      el("div", { class: "kpi-card" }, el("span", null, text("RSS")), el("strong", null, text(`${(Number(last.rss_bytes || 0) / (1024 * 1024)).toFixed(2)} MiB`))),
      el("div", { class: "kpi-card" }, el("span", null, text("PID")), el("strong", null, text(String(last.pid ?? "—")))),
      el("div", { class: "kpi-card" }, el("span", null, text("Handles")), el("strong", null, text(String(last.handle_count ?? "—")))),
      el("div", { class: "kpi-card" }, el("span", null, text("Threads")), el("strong", null, text(String(last.thread_count ?? "—"))))
    );
    const svg = svgEl("svg", { viewBox: "0 0 420 128", class: "plugin-chart-svg" });
    [22, 60, 98].forEach((gy) => {
      svg.append(svgEl("line", { x1: 48, y1: gy, x2: 404, y2: gy, stroke: "#3a4458", "stroke-width": 1, "stroke-dasharray": "2 4" }));
    });
    svg.append(svgEl("line", { x1: 48, y1: 98, x2: 404, y2: 98, stroke: "#64748b", "stroke-width": 1 }));
    const yMaxLbl = svgEl("text", { x: 4, y: 26, fill: "#949fb2", "font-size": 10, "font-family": "ui-monospace, monospace" });
    yMaxLbl.textContent = `${(maxV / (1024 * 1024)).toFixed(1)}M`;
    const yMinLbl = svgEl("text", { x: 4, y: 101, fill: "#949fb2", "font-size": 10, "font-family": "ui-monospace, monospace" });
    yMinLbl.textContent = `${(minV / (1024 * 1024)).toFixed(1)}M`;
    svg.append(yMaxLbl, yMinLbl);
    const coords = vals.map((v, i) => ({
      x: vals.length === 1 ? 226 : 56 + (i / (vals.length - 1)) * 340,
      y: 94 - ((v - minV) / span) * 68,
    }));
    svg.append(
      svgEl("polyline", {
        points: coords.map((c) => `${c.x.toFixed(1)},${c.y.toFixed(1)}`).join(" "),
        fill: "none",
        stroke: "#c084fc",
        "stroke-width": 2,
        "stroke-dasharray": "6 3",
      })
    );
    coords.forEach((c, i) => {
      svg.append(svgEl("circle", { cx: c.x.toFixed(1), cy: c.y.toFixed(1), r: i === coords.length - 1 ? 3.5 : 2.5, fill: "#c084fc" }));
      const xl = svgEl("text", { x: c.x.toFixed(1), y: 114, fill: "#949fb2", "font-size": 9.5, "text-anchor": "middle", "font-family": "ui-monospace, monospace" });
      xl.textContent = `#${i + 1}`;
      svg.append(xl);
    });
    pad.append(
      kpis,
      el("h3", { class: "section-title" }, text("RSS Memory (MiB, dashed)")),
      svg,
      el("details", { open: false }, el("summary", null, text(`Raw samples (${samples.length})`)), el("pre", { class: "code-box wrap" }, text(JSON.stringify(samples, null, 2))))
    );
  } else if (schemaData.kind === "table") {
    const tbl = el("table", { class: "data-table" });
    const hdr = el("tr");
    for (const c of schemaData.columns) hdr.append(el("th", null, text(c)));
    tbl.append(el("thead", null, hdr));
    const tbEl = el("tbody");
    for (const row of schemaData.rows) {
      const tr = el("tr");
      for (const c of schemaData.columns) tr.append(el("td", null, text(row[c])));
      tbEl.append(tr);
    }
    tbl.append(tbEl);
    pad.append(tbl);
  } else {
    pad.append(makeKvList(schemaData.groups[0].entries.map((e) => [e.key, e.value])));
  }
  body.append(pad);
}

/* --- Terminal Streaming --- */
function appendTerminalLine(cls, chunk) {
  state.terminalLines.push({ cls, text: chunk });
  if (state.terminalLines.length > 500) {
    state.terminalLines.splice(0, state.terminalLines.length - 500);
  }
  const termBody = panelBodies.get("terminal");
  const out = termBody?.querySelector(".terminal-output");
  if (out) {
    out.append(el("span", { class: cls || "" }, text(chunk)));
    out.scrollTop = out.scrollHeight;
  } else {
    renderPanelIfMounted("terminal");
  }
}

async function runTerminalCommand(cmd) {
  state.terminalHistory.push(cmd);
  state.terminalHistIdx = state.terminalHistory.length;
  state.terminalRunning = true;
  state.terminalLines.push({ cls: "terminal-line-meta", text: `> ${cmd}\n` });
  renderPanelIfMounted("terminal");
  try {
    const r = await apiPost(
      "/api/terminal/exec",
      { command: cmd },
      { Authorization: `Bearer ${state.terminalToken}` }
    );
    if (r.status === 401) {
      state.terminalToken = "";
      state.terminalLines.push({ cls: "terminal-line-err", text: "[unauthorized] invalid session token\n" });
      return;
    }
    if (!r.ok || !r.response?.body) {
      appendTerminalLine("terminal-line-err", `[error] ${JSON.stringify(r.data)}\n`);
      return;
    }
    const reader = r.response.body.getReader();
    const dec = new TextDecoder();
    let carry = "";
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      carry += dec.decode(value, { stream: true });
      let nl;
      while ((nl = carry.indexOf("\n")) >= 0) {
        const line = carry.slice(0, nl).trim();
        carry = carry.slice(nl + 1);
        if (!line) continue;
        try {
          const ev = JSON.parse(line);
          if (ev.type === "stdout") appendTerminalLine("", ev.data);
          else if (ev.type === "stderr") appendTerminalLine("terminal-line-err", ev.data);
          else if (ev.type === "exit") {
            appendTerminalLine(
              "terminal-line-meta",
              `[exit ${ev.exit_code} in ${ev.duration_ms}ms${ev.truncated ? ", truncated" : ""}${ev.timed_out ? ", timed_out" : ""}]\n`
            );
          }
        } catch {
          appendTerminalLine("", line + "\n");
        }
      }
    }
  } catch (err) {
    appendTerminalLine("terminal-line-err", `[stream error] ${err}\n`);
  } finally {
    state.terminalRunning = false;
    renderPanelIfMounted("terminal");
  }
}

async function killTerminalCommand() {
  if (!state.terminalToken) return;
  await apiPost("/api/terminal/kill", {}, { Authorization: `Bearer ${state.terminalToken}` });
  toast("Sent kill signal to terminal process tree");
}

/* --- HiDPI Canvas Rendering & Dirty-Flag Scheduler --- */
function syncCanvasDpr(canvas) {
  const parent = canvas.parentElement;
  if (!parent) return null;
  let cached = canvasSizeCache.get(canvas);
  if (!cached) {
    const rect = parent.getBoundingClientRect();
    cached = { w: Math.max(1, Math.floor(rect.width)), h: Math.max(1, Math.floor(rect.height)) };
    canvasSizeCache.set(canvas, cached);
  }
  const { w, h } = cached;
  const dpr = Math.min(window.devicePixelRatio || 1, 3);
  const pw = Math.round(w * dpr);
  const ph = Math.round(h * dpr);
  if (canvas.width !== pw || canvas.height !== ph) {
    canvas.width = pw;
    canvas.height = ph;
  }
  const ctx = canvas.getContext("2d");
  if (!ctx) return null;
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  return { ctx, w, h, dpr };
}

function getHatchPattern(ctx, dpr) {
  const key = `${state.theme}:${dpr}`;
  if (hatchCache.key === key && hatchCache.pattern) return hatchCache.pattern;
  const tile = document.createElement("canvas");
  tile.width = Math.max(8, Math.round(8 * dpr));
  tile.height = Math.max(8, Math.round(8 * dpr));
  const tctx = tile.getContext("2d");
  if (!tctx) return null;
  tctx.strokeStyle = state.theme === "dark" ? "rgba(245,158,11,0.22)" : "rgba(180,83,9,0.18)";
  tctx.lineWidth = Math.max(1, 1.5 * dpr);
  tctx.beginPath();
  tctx.moveTo(0, tile.height);
  tctx.lineTo(tile.width, 0);
  tctx.stroke();
  const pat = ctx.createPattern(tile, "repeat");
  hatchCache = { key, pattern: pat };
  return pat;
}

function requestPaint(flags = DIRTY_STATIC) {
  dirtyFlags |= flags;
  if (!rafId) {
    rafId = requestAnimationFrame(paintFrame);
  }
}

function paintFrame(ts) {
  rafId = 0;
  const t0 = performance.now();
  const dt = lastFrameTs ? Math.min((ts - lastFrameTs) / 1000, 0.05) : 0.016;
  lastFrameTs = ts;
  const flags = dirtyFlags;
  dirtyFlags = 0;

  let keepAnimating = false;
  const units = state.lodMode === "blocks" ? Math.max(1, state.blocks.length) : Math.max(1, state.rangeEvents.length);
  const viewW = timelineCanvas?.clientWidth || 800;
  const unitW = state.lodMode === "blocks" ? 116 : 76;
  const springActive = camera.step(dt, (px, z) => clampViewport(px, z, units, viewW, unitW));
  if (springActive) keepAnimating = true;

  const isV = state.summary?.monitor?.status === "violated";
  const hasFlow =
    !state.reducedMotion &&
    !document.hidden &&
    pulseRemainingSec > 0 &&
    ((state.lodMode === "events" && (state.summary?.monitor?.backward_cone_ids?.length || 0) > 0) ||
      (state.summary?.trace?.trigger_step !== null && state.summary?.trace?.trigger_step !== undefined) ||
      (topologyCanvas && isV));
  if (hasFlow) {
    flowPhase += dt;
    pulseRemainingSec = Math.max(0, pulseRemainingSec - dt);
    keepAnimating = true;
  } else if (pulseRemainingSec > 0 && (state.reducedMotion || document.hidden)) {
    pulseRemainingSec = 0;
  }

  let prims = 0;
  const onlyHover = (flags & ~DIRTY_HOVER) === 0 && !springActive && !hasFlow;
  if (timelineCanvas && (flags || springActive || hasFlow)) {
    prims += drawTimeline(timelineCanvas);
  }
  if (!onlyHover && densityCanvas && (flags || springActive)) {
    prims += drawDensityStrip(densityCanvas);
  }
  if (!onlyHover && diffCanvas && flags) {
    prims += drawDiffCanvas(diffCanvas);
  }
  if (!onlyHover && topologyCanvas && (flags || hasFlow)) {
    prims += drawTopology(topologyCanvas);
  }
  let chaosAnim = false;
  if (!onlyHover && chaosCanvas && (flags || state.chaosAnimStart > 0)) {
    const out = drawChaosCurve(chaosCanvas, ts);
    prims += out.prims;
    chaosAnim = out.animating;
  }

  state.lastPrims = prims;
  state.lastRenderMs = Math.round((performance.now() - t0) * 100) / 100;
  state.fps = dt > 0 ? Math.min(120, Math.round(1 / Math.max(dt, 0.008))) : 0;
  if (flags & (DIRTY_STATIC | DIRTY_CAMERA)) {
    $("sbCanvas").textContent = `Prims: ${state.lastPrims}`;
    $("sbPerf").textContent = `${state.lastQueryMs}ms / ${state.lastRenderMs}ms`;
    if (flags & DIRTY_STATIC) updateStatusBar();
  }

  if (keepAnimating || chaosAnim) {
    dirtyFlags |= DIRTY_FLOW;
    rafId = requestAnimationFrame(paintFrame);
  } else {
    state.fps = 0;
    lastFrameTs = 0;
  }
}

function drawChaosCurve(canvas, nowTs) {
  const info = syncCanvasDpr(canvas);
  if (!info) return { prims: 0, animating: false };
  const { ctx, w, h } = info;
  const dark = state.theme === "dark";
  ctx.fillStyle = dark ? "#11151d" : "#f8fafc";
  ctx.fillRect(0, 0, w, h);
  const trials = state.chaosData?.trials || [];
  if (!trials.length) {
    return { prims: 1, animating: false };
  }
  const padL = 38;
  const padR = 14;
  const padT = 14;
  const padB = 22;
  const plotW = Math.max(10, w - padL - padR);
  const plotH = Math.max(10, h - padT - padB);
  const maxU = Math.max(1, Number(state.chaosData?.unique_states_total || trials[trials.length - 1].unique_states || 1));

  // Ease-out-quart trace-in (360ms; instant under reduced motion).
  let progress = 1;
  let animating = false;
  if (!state.reducedMotion && state.chaosAnimStart > 0) {
    const elapsed = Math.max(0, (nowTs || performance.now()) - state.chaosAnimStart);
    const t = Math.min(1, elapsed / 360);
    progress = 1 - Math.pow(1 - t, 4);
    if (t < 1) animating = true;
    else state.chaosAnimStart = 0;
  }

  // Horizontal grid lines (high-contrast ticks)
  ctx.strokeStyle = dark ? "#252c38" : "#e2e8f0";
  ctx.lineWidth = 1;
  ctx.font = "600 10px ui-monospace, Menlo, Consolas, monospace";
  ctx.fillStyle = dark ? "#aeb6c6" : "#3d4657";
  for (let i = 0; i <= 2; ++i) {
    const gy = padT + (plotH * i) / 2;
    ctx.beginPath();
    ctx.moveTo(padL, gy);
    ctx.lineTo(w - padR, gy);
    ctx.stroke();
    ctx.fillText(String(Math.round(maxU * (1 - i / 2))), 6, gy + 3);
  }

  const count = Math.max(1, Math.min(trials.length, Math.ceil(trials.length * progress)));
  const xs = new Float32Array(count);
  const ys = new Float32Array(count);
  for (let i = 0; i < count; ++i) {
    const fracX = trials.length > 1 ? i / (trials.length - 1) : 0;
    xs[i] = padL + fracX * plotW;
    ys[i] = padT + plotH - (Number(trials[i].unique_states || 0) / maxU) * plotH;
  }

  // Area fill under curve
  ctx.fillStyle = dark ? "rgba(56,189,248,0.14)" : "rgba(2,132,199,0.12)";
  ctx.beginPath();
  ctx.moveTo(xs[0], padT + plotH);
  for (let i = 0; i < count; ++i) ctx.lineTo(xs[i], ys[i]);
  ctx.lineTo(xs[count - 1], padT + plotH);
  ctx.closePath();
  ctx.fill();

  // Stroke convergence line
  ctx.strokeStyle = dark ? "#38bdf8" : "#0284c7";
  ctx.lineWidth = 2;
  ctx.beginPath();
  ctx.moveTo(xs[0], ys[0]);
  for (let i = 1; i < count; ++i) ctx.lineTo(xs[i], ys[i]);
  ctx.stroke();

  // Bug-hit diamond markers (+ distinct halo ring for winning seed)
  const winSeed = String(state.chaosData?.winning_seed || "");
  let hits = 0;
  for (let i = 0; i < count; ++i) {
    if (trials[i].status === "violated") {
      const isWin = state.chaosData?.found_violation && String(trials[i].seed) === winSeed;
      if (isWin) {
        ctx.strokeStyle = dark ? "#38bdf8" : "#0284c7";
        ctx.lineWidth = 1.6;
        ctx.beginPath();
        ctx.arc(xs[i], ys[i], 9, 0, Math.PI * 2);
        ctx.stroke();
      }
      ctx.fillStyle = dark ? "#fda4af" : "#e11d48";
      ctx.strokeStyle = dark ? "#b4233c" : "#881337";
      ctx.lineWidth = 1.2;
      ctx.beginPath();
      ctx.moveTo(xs[i], ys[i] - 5);
      ctx.lineTo(xs[i] + 5, ys[i]);
      ctx.lineTo(xs[i], ys[i] + 5);
      ctx.lineTo(xs[i] - 5, ys[i]);
      ctx.closePath();
      ctx.fill();
      ctx.stroke();
      ++hits;
    }
  }
  ctx.fillStyle = dark ? "#aeb6c6" : "#3d4657";
  ctx.fillText(`trials: 1..${trials.length}`, padL, h - 6);
  ctx.textAlign = "right";
  ctx.fillText(`states: ${maxU} · hits: ${hits}`, w - padR, h - 6);
  ctx.textAlign = "left";
  return { prims: count + hits + 6, animating };
}

function drawTimeline(canvas) {
  const info = syncCanvasDpr(canvas);
  if (!info) return 0;
  const { ctx, w, h, dpr } = info;
  const dark = state.theme === "dark";
  const bg = dark ? "#181c24" : "#ffffff";
  const railBg = dark ? "#141820" : "#f4f6f9";
  const textFg = dark ? "#e6eaf2" : "#161b26";
  const mutedFg = dark ? "#949fb2" : "#535e73";
  const gridCol = dark ? "#252c38" : "#e2e8f0";
  const coneCol = dark ? "#38bdf8" : "#0284c7";
  const violCol = dark ? "#fb7185" : "#be123c";
  const gapCol = dark ? "#f2be4e" : "#a16207";
  const neutralEdge = dark ? "#5b677b" : "#8b98ab";

  ctx.fillStyle = bg;
  ctx.fillRect(0, 0, w, h);
  let prims = 1;

  const actorLabels = new Map();
  for (const nd of state.topology?.nodes || []) {
    if (nd && nd.id !== undefined && nd.label) {
      actorLabels.set(String(nd.id), String(nd.label));
    }
  }
  for (const a of state.summary?.trace?.actors || []) {
    if (a && typeof a === "object" && a.id !== undefined) {
      actorLabels.set(String(a.id), String(a.label || `actor_${a.id}`));
    }
  }

  let layout;
  const hitCandidates = [];
  if (state.lodMode === "blocks") {
    const actors = [...new Set(state.blocks.flatMap((b) => (b.actors || []).map(String)))];
    layout = computeBlockLayout(state.blocks, actors, { width: w, zoom: camera.zoom, panX: camera.panX, laneHeight: 56, topPad: 40, leftPad: 124 });
    const pat = getHatchPattern(ctx, dpr);

    // Layer 1: Lane rails & headers
    layout.actors.forEach((aid, i) => {
      const y = layout.topPad + i * layout.laneH;
      const lbl = actorLabels.get(aid) || `actor_${aid}`;
      const dim = state.serviceFilter && lbl !== state.serviceFilter;
      ctx.globalAlpha = dim ? 0.35 : 1;
      ctx.fillStyle = i % 2 === 0 ? railBg : bg;
      ctx.fillRect(0, y, w, layout.laneH);
      ctx.strokeStyle = gridCol;
      ctx.beginPath();
      ctx.moveTo(0, y + layout.laneH);
      ctx.lineTo(w, y + layout.laneH);
      ctx.stroke();
      ctx.fillStyle = laneColorForActor(lbl, i, state.theme);
      ctx.fillRect(0, y + 6, 3, layout.laneH - 12);
      ctx.fillStyle = textFg;
      ctx.font = "600 11px ui-monospace, Menlo, Consolas, monospace";
      ctx.fillText(lbl, 12, y + layout.laneH * 0.5 + 4);
      ctx.globalAlpha = 1;
      prims += 4;
    });

    // Layer 3: Folded block pills
    for (const r of layout.rects) {
      ctx.fillStyle = r.hasFault
        ? dark ? "#331219" : "#fdecef"
        : r.hasGap
          ? pat || (dark ? "#2e2208" : "#fef7e0")
          : dark ? "#1e2430" : "#eef2f7";
      ctx.strokeStyle = r.hasFault ? violCol : r.hasGap ? gapCol : dark ? "#3a4458" : "#b8c4d4";
      ctx.lineWidth = r.hasFault ? 1.75 : 1;
      if (r.hasGap) ctx.setLineDash([4, 3]);
      else ctx.setLineDash([]);
      ctx.beginPath();
      ctx.roundRect(r.x, r.y, r.w, r.h, 6);
      ctx.fill();
      ctx.stroke();
      ctx.setLineDash([]);
      if (r.w >= 44) {
        ctx.fillStyle = textFg;
        ctx.font = "600 11px ui-monospace, Menlo, Consolas, monospace";
        ctx.fillText(`×${r.eventCount}`, r.x + 8, r.y + 18);
        ctx.fillStyle = mutedFg;
        ctx.font = "10px ui-monospace, Menlo, Consolas, monospace";
        ctx.fillText(r.hashPrefix, r.x + 8, r.y + 32);
      }
      hitCandidates.push({ kind: "block", x: r.x, y: r.y, w: r.w, h: r.h, data: r });
      prims += 3;
    }
  } else {
    layout = computeEventLayout(state.rangeEvents, state.summary?.monitor, { width: w, zoom: camera.zoom, panX: camera.panX, laneHeight: 56, topPad: 40, leftPad: 124 });
    // Rails
    layout.actors.forEach((aid, i) => {
      const y = layout.topPad + i * layout.laneH;
      const rawLbl = actorLabels.get(aid) || (aid === "18446742974197923841" ? "flight_gap" : `actor_${aid}`);
      const lbl = rawLbl.length > 15 ? `${rawLbl.slice(0, 14)}…` : rawLbl;
      const dim = state.serviceFilter && rawLbl !== state.serviceFilter;
      ctx.globalAlpha = dim ? 0.32 : 1;
      ctx.fillStyle = i % 2 === 0 ? railBg : bg;
      ctx.fillRect(0, y, w, layout.laneH);
      ctx.strokeStyle = gridCol;
      ctx.beginPath();
      ctx.moveTo(0, y + layout.laneH);
      ctx.lineTo(w, y + layout.laneH);
      ctx.stroke();
      ctx.fillStyle = laneColorForActor(rawLbl, i, state.theme);
      ctx.fillRect(0, y + 6, 3, layout.laneH - 12);
      ctx.save();
      ctx.beginPath();
      ctx.rect(6, y, 114, layout.laneH);
      ctx.clip();
      ctx.fillStyle = textFg;
      ctx.font = "600 11px ui-monospace, Menlo, Consolas, monospace";
      ctx.fillText(lbl, 12, y + layout.laneH * 0.5 + 4);
      ctx.restore();
      ctx.globalAlpha = 1;
      prims += 4;
    });

    // Edges (neutral dimmed when cone active, then cone flow pulse + arrowheads)
    const hasCone = (state.summary?.monitor?.backward_cone_ids?.length || 0) > 0;
    const drawArrowHead = (x1, y1, x2, y2, col) => {
      const ang = Math.atan2(y2 - y1, x2 - x1);
      const ax = x2 - Math.cos(ang) * 9;
      const ay = y2 - Math.sin(ang) * 9;
      ctx.fillStyle = col;
      ctx.beginPath();
      ctx.moveTo(ax, ay);
      ctx.lineTo(ax - Math.cos(ang - 0.5) * 6, ay - Math.sin(ang - 0.5) * 6);
      ctx.lineTo(ax - Math.cos(ang + 0.5) * 6, ay - Math.sin(ang + 0.5) * 6);
      ctx.closePath();
      ctx.fill();
    };
    for (const ed of layout.edges) {
      if (ed.inCone) continue;
      ctx.strokeStyle = neutralEdge;
      ctx.globalAlpha = hasCone ? 0.25 : 0.55;
      ctx.lineWidth = 1.25;
      ctx.beginPath();
      const mx = (ed.x1 + ed.x2) * 0.5;
      ctx.moveTo(ed.x1, ed.y1);
      ctx.bezierCurveTo(mx, ed.y1, mx, ed.y2, ed.x2, ed.y2);
      ctx.stroke();
      drawArrowHead(mx, ed.y2, ed.x2, ed.y2, neutralEdge);
      prims += 1;
    }
    ctx.globalAlpha = 1;
    for (const ed of layout.edges) {
      if (!ed.inCone) continue;
      const mx = (ed.x1 + ed.x2) * 0.5;
      ctx.strokeStyle = coneCol;
      ctx.globalAlpha = state.reducedMotion ? 0.25 : 0.22 + 0.12 * Math.sin(flowPhase * 4);
      ctx.lineWidth = 5;
      ctx.beginPath();
      ctx.moveTo(ed.x1, ed.y1);
      ctx.bezierCurveTo(mx, ed.y1, mx, ed.y2, ed.x2, ed.y2);
      ctx.stroke();
      ctx.globalAlpha = 1;
      ctx.lineWidth = 2;
      if (!state.reducedMotion) {
        ctx.setLineDash([6, 6]);
        ctx.lineDashOffset = -flowPhase * 28;
      }
      ctx.beginPath();
      ctx.moveTo(ed.x1, ed.y1);
      ctx.bezierCurveTo(mx, ed.y1, mx, ed.y2, ed.x2, ed.y2);
      ctx.stroke();
      ctx.setLineDash([]);
      drawArrowHead(mx, ed.y2, ed.x2, ed.y2, coneCol);
      prims += 2;
    }

    // Event nodes (crisp flat discs for baseline; halos strictly for cone/violation; diamond for violation)
    for (const nd of layout.nodes) {
      if (!nd.visible) continue;
      const rad = nd.isViolating ? 9 : 6.5;
      ctx.globalAlpha = hasCone && !nd.inCone && !nd.isViolating && !nd.isGap ? 0.45 : 1;
      if (nd.inCone || nd.isViolating) {
        ctx.fillStyle = nd.isViolating
          ? dark ? "rgba(251,113,133,0.22)" : "rgba(190,18,60,0.16)"
          : dark ? "rgba(56,189,248,0.20)" : "rgba(2,132,199,0.16)";
        ctx.beginPath();
        ctx.arc(nd.x, nd.y, rad + 5, 0, Math.PI * 2);
        ctx.fill();
      }
      ctx.fillStyle = nd.isViolating ? violCol : nd.isGap ? gapCol : nd.inCone ? coneCol : dark ? "#4f729f" : "#3b6bb5";
      ctx.strokeStyle = dark ? "#141820" : "#ffffff";
      ctx.lineWidth = 1;
      ctx.beginPath();
      if (nd.isGap) {
        ctx.moveTo(nd.x, nd.y - rad);
        ctx.lineTo(nd.x + rad, nd.y + rad);
        ctx.lineTo(nd.x - rad, nd.y + rad);
        ctx.closePath();
      } else if (nd.isViolating) {
        ctx.moveTo(nd.x, nd.y - rad - 1);
        ctx.lineTo(nd.x + rad + 1, nd.y);
        ctx.lineTo(nd.x, nd.y + rad + 1);
        ctx.lineTo(nd.x - rad - 1, nd.y);
        ctx.closePath();
      } else {
        ctx.arc(nd.x, nd.y, rad, 0, Math.PI * 2);
      }
      ctx.fill();
      ctx.stroke();
      ctx.globalAlpha = 1;
      hitCandidates.push({ kind: "event", x: nd.x - 14, y: nd.y - 14, w: 28, h: 28, data: nd });
      prims += 2;
    }
  }

  // Flight-Recorder Window-Wrapped Left Boundary Curtain
  if (state.summary?.trace?.window_wrapped) {
    const grad = ctx.createLinearGradient(124, 0, 148, 0);
    grad.addColorStop(0, dark ? "rgba(240,180,41,0.22)" : "rgba(180,83,9,0.16)");
    grad.addColorStop(1, "rgba(240,180,41,0)");
    ctx.fillStyle = grad;
    ctx.fillRect(124, layout.topPad, 24, h - layout.topPad);
    ctx.fillStyle = gapCol;
    ctx.fillRect(124, layout.topPad, 3, h - layout.topPad);
    ctx.fillStyle = dark ? "#2e2208" : "#fef7e0";
    ctx.strokeStyle = gapCol;
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.roundRect(129, 10, 56, 18, 4);
    ctx.fill();
    ctx.stroke();
    ctx.fillStyle = dark ? "#fde68a" : "#713f12";
    ctx.font = "700 9px ui-monospace, Menlo, Consolas, monospace";
    ctx.fillText("WRAPPED", 135, 22);
    prims += 4;
  }

  // Flight-Recorder Trigger Beacon Line (drawn behind node labels)
  const trigEid = String(state.summary?.trace?.trigger_event_id || "0");
  if (state.lodMode === "events" && trigEid !== "0") {
    const tNode = layout.nodes.find((n) => n.eventId === trigEid);
    if (tNode && tNode.visible) {
      const trigCol = dark ? "#c084fc" : "#7e22ce";
      ctx.fillStyle = dark ? "rgba(192,132,252,0.10)" : "rgba(126,34,206,0.08)";
      ctx.fillRect(tNode.x - 4, 28, 8, h - 28);
      ctx.strokeStyle = trigCol;
      ctx.lineWidth = 1.5;
      ctx.setLineDash([4, 3]);
      ctx.beginPath();
      ctx.moveTo(tNode.x, 28);
      ctx.lineTo(tNode.x, h);
      ctx.stroke();
      ctx.setLineDash([]);
      ctx.fillStyle = trigCol;
      ctx.beginPath();
      ctx.moveTo(tNode.x - 7, 16);
      ctx.lineTo(tNode.x + 7, 16);
      ctx.lineTo(tNode.x, 28);
      ctx.closePath();
      ctx.fill();
      ctx.font = "700 9px ui-monospace, Menlo, Consolas, monospace";
      ctx.fillText("TRIG", tNode.x + 9, 24);
      ctx.strokeStyle = trigCol;
      ctx.lineWidth = 1.75;
      ctx.beginPath();
      ctx.moveTo(tNode.x, tNode.y - 14);
      ctx.lineTo(tNode.x + 14, tNode.y);
      ctx.lineTo(tNode.x, tNode.y + 14);
      ctx.lineTo(tNode.x - 14, tNode.y);
      ctx.closePath();
      ctx.stroke();
      prims += 4;
    }
  }

  // Time-Travel Cursor Line (drawn behind node labels)
  if (state.lodMode === "events" && state.rangeEvents.length > 0 && state.ttCursorIdx < layout.nodes.length) {
    const cNode = layout.nodes[state.ttCursorIdx];
    if (cNode && cNode.visible) {
      ctx.strokeStyle = dark ? "rgba(107,168,255,0.65)" : "rgba(29,94,214,0.55)";
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.moveTo(cNode.x, layout.topPad);
      ctx.lineTo(cNode.x, h);
      ctx.stroke();
      // Subtle selection ring on active cursor node
      ctx.strokeStyle = dark ? "#6ba8ff" : "#1d5ed6";
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.arc(cNode.x, cNode.y, 12, 0, Math.PI * 2);
      ctx.stroke();
      prims += 2;
    }
  }

  // Node ID pill halos drawn ON TOP of vertical guide lines for razor legibility
  if (state.lodMode === "events") {
    ctx.font = "600 10px ui-monospace, Menlo, Consolas, monospace";
    for (const nd of layout.nodes) {
      if (!nd.visible) continue;
      const rad = nd.isViolating ? 9 : 6.5;
      const txt = nd.isViolating ? `e${nd.eventId}!` : nd.isGap ? `GAP e${nd.eventId}` : `e${nd.eventId}`;
      const tw = ctx.measureText(txt).width;
      const lx = Math.max(128, nd.x - tw * 0.5);
      const ly = nd.y + rad + 13;
      ctx.fillStyle = dark ? "rgba(20,24,32,0.90)" : "rgba(255,255,255,0.92)";
      ctx.beginPath();
      ctx.roundRect(lx - 3, ly - 9, tw + 6, 12, 3);
      ctx.fill();
      ctx.fillStyle = nd.isViolating ? violCol : nd.isGap ? gapCol : mutedFg;
      ctx.fillText(txt, lx, ly);
      prims += 1;
    }
  }

  // Axis left mask header
  ctx.fillStyle = railBg;
  ctx.fillRect(0, 0, 124, layout.topPad);
  ctx.fillStyle = mutedFg;
  ctx.font = "600 10px ui-monospace, Menlo, Consolas, monospace";
  ctx.fillText("ACTOR / SERVICE", 12, 24);
  ctx.strokeStyle = gridCol;
  ctx.beginPath();
  ctx.moveTo(124, 0);
  ctx.lineTo(124, h);
  ctx.stroke();

  canvas._hits = hitCandidates;
  if (hoverPos.inside) {
    let hit = null;
    for (let i = hitCandidates.length - 1; i >= 0; --i) {
      const c = hitCandidates[i];
      if (hoverPos.x >= c.x && hoverPos.x <= c.x + c.w && hoverPos.y >= c.y && hoverPos.y <= c.y + c.h) {
        hit = c;
        break;
      }
    }
    lastHit = hit;
    const tip = $("hoverTooltip");
    if (hit) {
      clear(tip);
      const msg =
        hit.kind === "block"
          ? `Block #${hit.data.leafIndex}\nEvents: ${hit.data.eventCount}\nHash: ${hit.data.hashPrefix}${hit.data.hasFault ? "\n[FAULT]" : ""}${hit.data.hasGap ? "\n[GAP]" : ""}`
          : `Event #${hit.data.eventId} (pos ${hit.data.pos})\n${hit.data.raw.op || hit.data.raw.op_descriptor || hit.data.raw.kind}${hit.data.isViolating ? "\n[VIOLATED]" : ""}${hit.data.isGap ? "\n[GAP]" : ""}`;
      tip.append(text(msg));
      tip.hidden = false;
      tip.style.transform = `translate3d(${Math.round(hoverPos.clientX + 12)}px, ${Math.round(hoverPos.clientY + 12)}px, 0)`;
    } else {
      tip.hidden = true;
    }
  }
  return prims;
}

function drawDensityStrip(canvas) {
  const info = syncCanvasDpr(canvas);
  if (!info) return 0;
  const { ctx, w, h } = info;
  const dark = state.theme === "dark";
  ctx.fillStyle = dark ? "#141820" : "#f4f6f9";
  ctx.fillRect(0, 0, w, h);
  const blocks = state.blocks;
  const totalEvents = Math.max(1, Number(state.summary?.trace?.event_count || 1));
  if (blocks.length) {
    const n = blocks.length;
    for (let i = 0; i < n; ++i) {
      const b = blocks[i];
      const x = (i / n) * w;
      const bw = Math.max(2, w / n - 1.5);
      ctx.fillStyle = b.has_fault ? (dark ? "#fb7185" : "#be123c") : b.has_gap ? (dark ? "#f2be4e" : "#a16207") : dark ? "#2a3548" : "#cbd5e1";
      ctx.fillRect(x, b.has_fault ? 4 : 9, bw, h - (b.has_fault ? 8 : 18));
    }
  }
  // Viewport indicator window synced to camera
  const units = state.lodMode === "blocks" ? Math.max(1, blocks.length) : Math.max(1, state.rangeEvents.length);
  const unitW = state.lodMode === "blocks" ? 116 : 76;
  const viewW = timelineCanvas?.clientWidth || 600;
  const fracStart = Math.max(0, Math.min(1, camera.panX / Math.max(1, units * unitW * camera.zoom)));
  const fracWidth = Math.max(0.06, Math.min(1 - fracStart, viewW / Math.max(1, units * unitW * camera.zoom)));
  ctx.fillStyle = dark ? "rgba(107,168,255,0.20)" : "rgba(29,94,214,0.14)";
  ctx.strokeStyle = dark ? "#6ba8ff" : "#1d5ed6";
  ctx.lineWidth = 1;
  ctx.fillRect(fracStart * w, 2, fracWidth * w, h - 4);
  ctx.strokeRect(fracStart * w + 0.5, 2.5, Math.max(6, fracWidth * w - 1), h - 5);

  // Violation tick mark
  const vstep = state.summary?.monitor?.first_violating_step;
  if (vstep !== undefined && vstep !== null && state.summary?.monitor?.status === "violated") {
    const vx = Math.max(4, Math.min(w - 4, (Number(vstep) / totalEvents) * w));
    ctx.fillStyle = dark ? "#fb7185" : "#be123c";
    ctx.fillRect(vx - 1.5, 0, 3, h);
  }
  // Flight-Recorder trigger tick mark
  const tstep = state.summary?.trace?.trigger_step;
  if (tstep !== undefined && tstep !== null) {
    const tx = Math.max(4, Math.min(w - 4, (Number(tstep) / totalEvents) * w));
    ctx.fillStyle = dark ? "#c084fc" : "#7e22ce";
    ctx.fillRect(tx - 1.5, 0, 3, h);
  }
  // Time-travel playhead tick (drawn LAST on top so gap/trigger ticks never occlude it)
  if (state.lodMode === "events" && state.rangeEvents.length > 0) {
    const px = Math.max(3, Math.min(w - 3, ((state.rangeStart + state.ttCursorIdx + 0.5) / totalEvents) * w));
    ctx.fillStyle = dark ? "#6ba8ff" : "#1d5ed6";
    ctx.fillRect(px - 1.5, 0, 3, h);
  }
  return blocks.length + 3;
}

function drawDiffCanvas(canvas) {
  const info = syncCanvasDpr(canvas);
  if (!info) return 0;
  const { ctx, w, h } = info;
  const dark = state.theme === "dark";
  ctx.fillStyle = dark ? "#181c24" : "#ffffff";
  ctx.fillRect(0, 0, w, h);
  const ranges = state.diffData?.ranges || [];
  const total = Math.max(
    Number(state.diffData?.baseline_events || 0),
    Number(state.diffData?.candidate_events || 0),
    Number(state.summary?.trace?.event_count || 0),
    1
  );
  ctx.fillStyle = dark ? "#132b24" : "#e6f6ef";
  ctx.fillRect(16, 22, w - 32, h - 44);
  for (let i = 0; i < ranges.length; ++i) {
    const r = ranges[i];
    const start = Number(r.start || 0);
    const cnt = Math.max(1, Number(r.count || 1));
    const x = 16 + (start / total) * (w - 32);
    const rw = Math.max(6, (cnt / total) * (w - 32));
    ctx.fillStyle = i === state.diffIndex ? "#fb7185" : dark ? "#be123c" : "#e11d48";
    ctx.fillRect(x, 18, rw, h - 36);
  }
  return ranges.length + 2;
}

function drawTopology(canvas) {
  const info = syncCanvasDpr(canvas);
  if (!info) return 0;
  const { ctx, w, h } = info;
  const dark = state.theme === "dark";
  ctx.fillStyle = dark ? "#181c24" : "#ffffff";
  ctx.fillRect(0, 0, w, h);
  if (!state.topology?.nodes?.length) {
    ctx.fillStyle = dark ? "#949fb2" : "#535e73";
    ctx.font = "12px ui-monospace, Menlo, Consolas, monospace";
    ctx.fillText("Load a trace (e.g. 4-Service Exchange) to render live service topology.", 18, h * 0.5);
    return 1;
  }
  const lay = computeTopologyLayout(state.topology, w, h);
  const violId = state.summary?.monitor?.first_violating_event_id ? String(state.summary.monitor.first_violating_event_id) : "";
  const violActor = violId ? String(state.rangeEvents.find((e) => String(e.event_id) === violId)?.actor_id || "") : "";
  const boxW = Math.min(126, Math.max(88, Math.floor((w - 80) / Math.max(1, lay.nodes.length)) - 20));
  const boxH = w < 440 ? 34 : 52;
  const hits = [];

  const pairCounts = new Map();
  for (const ed of lay.edges) {
    const pk = ed.srcId < ed.dstId ? `${ed.srcId}|${ed.dstId}` : `${ed.dstId}|${ed.srcId}`;
    pairCounts.set(pk, (pairCounts.get(pk) || 0) + 1);
  }
  const pairSeen = new Map();

  for (const ed of lay.edges) {
    const pk = ed.srcId < ed.dstId ? `${ed.srcId}|${ed.dstId}` : `${ed.dstId}|${ed.srcId}`;
    const totalInPair = pairCounts.get(pk) || 1;
    const idxInPair = pairSeen.get(pk) || 0;
    pairSeen.set(pk, idxInPair + 1);
    const dx = ed.x2 - ed.x1;
    const dy = ed.y2 - ed.y1;
    const segLen = Math.hypot(dx, dy) || 1;
    // Canonical normal based on min->max endpoint order so bidirectional pairs always split apart.
    const fwd = ed.srcId < ed.dstId;
    const cdx = fwd ? dx : -dx;
    const cdy = fwd ? dy : -dy;
    const nx = -cdy / segLen;
    const ny = cdx / segLen;
    const sep = totalInPair > 1 ? (idxInPair - (totalInPair - 1) * 0.5) * 34 : 0;
    const cx1 = ed.x1 + dx * 0.35 + nx * sep;
    const cy1 = ed.y1 + dy * 0.35 + ny * sep;
    const cx2 = ed.x1 + dx * 0.65 + nx * sep;
    const cy2 = ed.y1 + dy * 0.65 + ny * sep;
    const isFaultPath = Boolean(ed.hasFault) || (violActor !== "" && (ed.srcId === violActor || ed.dstId === violActor));
    const edgeCol = isFaultPath ? (dark ? "#fb7185" : "#e11d48") : dark ? "#5b677b" : "#8b98ab";
    ctx.strokeStyle = edgeCol;
    ctx.lineWidth = isFaultPath ? 2 : 1.5;
    ctx.beginPath();
    ctx.moveTo(ed.x1, ed.y1);
    ctx.bezierCurveTo(cx1, cy1, cx2, cy2, ed.x2, ed.y2);
    ctx.stroke();
    // Place count pill cleanly on the curve midpoint (bezier at t=0.5).
    const lx = 0.125 * ed.x1 + 0.375 * cx1 + 0.375 * cx2 + 0.125 * ed.x2;
    const ly = 0.125 * ed.y1 + 0.375 * cy1 + 0.375 * cy2 + 0.125 * ed.y2 + (totalInPair > 1 ? 0 : -11);
    const lbl = `${ed.count}`;
    ctx.font = "600 10px ui-monospace, Menlo, Consolas, monospace";
    const pw = Math.max(16, ctx.measureText(lbl).width + 8);
    ctx.fillStyle = dark ? "#181c24" : "#ffffff";
    ctx.strokeStyle = isFaultPath ? (dark ? "rgba(251,113,133,0.45)" : "rgba(225,29,72,0.35)") : dark ? "#343d4f" : "#d0d7de";
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.roundRect(lx - pw * 0.5, ly - 8, pw, 16, 4);
    ctx.fill();
    ctx.stroke();
    ctx.fillStyle = dark ? "#e6eaf2" : "#161b26";
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";
    ctx.fillText(lbl, lx, ly + 0.5);
    ctx.textAlign = "left";
    ctx.textBaseline = "alphabetic";
    if (isFaultPath && !state.reducedMotion && pulseRemainingSec > 0) {
      const env = Math.min(1, pulseRemainingSec / 0.5);
      ctx.globalAlpha = env;
      for (let k = 0; k < 2; ++k) {
        const u = (flowPhase / 1.8 + k * 0.5) % 1;
        const mu = 1 - u;
        const px = mu * mu * mu * ed.x1 + 3 * mu * mu * u * cx1 + 3 * mu * u * u * cx2 + u * u * u * ed.x2;
        const py = mu * mu * mu * ed.y1 + 3 * mu * mu * u * cy1 + 3 * mu * u * u * cy2 + u * u * u * ed.y2;
        ctx.fillStyle = dark ? "#fda4af" : "#be123c";
        ctx.beginPath();
        ctx.arc(px, py, 3, 0, Math.PI * 2);
        ctx.fill();
      }
      ctx.globalAlpha = 1;
    }
  }
  for (const nd of lay.nodes) {
    const col = laneColorForActor(nd.label, nd.colorIndex, state.theme);
    const active = state.serviceFilter === nd.label;
    ctx.fillStyle = dark ? "#1e232e" : "#f4f6f9";
    ctx.strokeStyle = active ? (dark ? "#6ba8ff" : "#1d5ed6") : col;
    ctx.lineWidth = active ? 2.5 : 1.5;
    ctx.beginPath();
    ctx.roundRect(nd.x - boxW * 0.5, nd.y - boxH * 0.5, boxW, boxH, 8);
    ctx.fill();
    ctx.stroke();
    ctx.fillStyle = dark ? "#e6eaf2" : "#161b26";
    ctx.font = "600 11px ui-monospace, Menlo, Consolas, monospace";
    ctx.textAlign = "center";
    ctx.fillText(nd.label.slice(0, 14), nd.x, w < 440 ? nd.y + 4 : nd.y - 4);
    if (w >= 440) {
      ctx.fillStyle = dark ? "#949fb2" : "#535e73";
      ctx.font = "10px ui-monospace, Menlo, Consolas, monospace";
      ctx.fillText(`${nd.eventCount} events`, nd.x, nd.y + 13);
    }
    ctx.textAlign = "left";
    hits.push({ x: nd.x - boxW * 0.5, y: nd.y - boxH * 0.5, w: boxW, h: boxH, label: nd.label });
  }
  canvas._topoHits = hits;
  return lay.nodes.length * 4 + lay.edges.length * 2;
}

function bindTimelineInteraction(cv) {
  let dragging = false;
  let lastX = 0;
  let lastT = 0;
  let vel = 0;

  cv.addEventListener("pointerdown", (e) => {
    dragging = true;
    lastX = e.clientX;
    lastT = performance.now();
    vel = 0;
    cv.setPointerCapture(e.pointerId);
  });
  cv.addEventListener("pointermove", (e) => {
    const r = cv.getBoundingClientRect();
    hoverPos = { x: e.clientX - r.left, y: e.clientY - r.top, clientX: e.clientX, clientY: e.clientY, inside: true };
    if (dragging) {
      const dx = e.clientX - lastX;
      const dt = Math.max(1, performance.now() - lastT) / 1000;
      vel = -dx / dt;
      lastX = e.clientX;
      lastT = performance.now();
      camera.setImmediate(camera.panX - dx, camera.zoom);
      requestPaint(DIRTY_CAMERA | DIRTY_HOVER);
    } else {
      requestPaint(DIRTY_HOVER);
    }
  });
  cv.addEventListener("pointerup", () => {
    if (!dragging) return;
    dragging = false;
    const units = state.lodMode === "blocks" ? state.blocks.length : state.rangeEvents.length;
    const maxPan = Math.max(0, units * (state.lodMode === "blocks" ? 116 : 76) * camera.zoom - cv.clientWidth + 120);
    if (Math.abs(vel) > 80) {
      camera.applyFling(vel, -60, maxPan);
      requestPaint(DIRTY_CAMERA);
    }
  });
  cv.addEventListener("pointerleave", () => {
    hoverPos.inside = false;
    $("hoverTooltip").hidden = true;
  });
  cv.addEventListener("wheel", (e) => {
    e.preventDefault();
    const r = cv.getBoundingClientRect();
    camera.applyWheelZoom(e.deltaY, e.clientX - r.left, 124);
    requestPaint(DIRTY_CAMERA);
  }, { passive: false });
  cv.addEventListener("click", (e) => {
    const r = cv.getBoundingClientRect();
    const x = e.clientX - r.left;
    const y = e.clientY - r.top;
    const hits = cv._hits || [];
    for (let i = hits.length - 1; i >= 0; --i) {
      const c = hits[i];
      if (x >= c.x && x <= c.x + c.w && y >= c.y && y <= c.y + c.h) {
        if (c.kind === "block") {
          state.selectedBlock = c.data.raw;
          expandAt(Number(c.data.startPos || 0), Math.min(256, Math.max(64, Number(c.data.eventCount || 64))));
        } else {
          state.selectedEvent = c.data.raw;
          renderPanelIfMounted("inspector");
          requestPaint(DIRTY_STATIC);
        }
        return;
      }
    }
  });
  cv.addEventListener("keydown", (e) => {
    if (e.key === "ArrowLeft" || e.key === "a" || e.key === "A") {
      camera.jumpTo(camera.panX - 120, camera.zoom, 18);
      requestPaint(DIRTY_CAMERA);
    } else if (e.key === "ArrowRight" || e.key === "d" || e.key === "D") {
      camera.jumpTo(camera.panX + 120, camera.zoom, 18);
      requestPaint(DIRTY_CAMERA);
    } else if (e.key === "+" || e.key === "=") {
      camera.jumpTo(camera.panX, camera.zoom * 1.35, 18);
      requestPaint(DIRTY_CAMERA);
    } else if (e.key === "-") {
      camera.jumpTo(camera.panX, camera.zoom / 1.35, 18);
      requestPaint(DIRTY_CAMERA);
    } else if (e.key === "Home") {
      camera.jumpTo(0, camera.zoom, 16);
      requestPaint(DIRTY_CAMERA);
    }
  });
}

function bindTopologyInteraction(cv) {
  cv.addEventListener("click", (e) => {
    const r = cv.getBoundingClientRect();
    const x = e.clientX - r.left;
    const y = e.clientY - r.top;
    for (const nd of cv._topoHits || []) {
      if (x >= nd.x && x <= nd.x + nd.w && y >= nd.y && y <= nd.y + nd.h) {
        state.serviceFilter = state.serviceFilter === nd.label ? null : nd.label;
        renderPanelIfMounted("timeline");
        requestPaint(DIRTY_STATIC | DIRTY_FLOW);
        return;
      }
    }
  });
}

/* --- Dialogs: Command Palette, Plugin Manager, Move Tab, About --- */
function buildPaletteEntries() {
  const entries = [
    ...SAMPLES.map((s) => ({ group: "Samples", label: s.label, detail: s.desc, action: () => loadSample(s) })),
    ...Object.entries(BASE_PANEL_META).map(([id, m]) => ({ group: "Views & Panels", label: `Focus Panel: ${m.title}`, detail: id, action: () => focusOrOpenPanel(id) })),
    ...Object.entries(LAYOUT_PRESETS).map(([k, v]) => ({ group: "Layouts", label: `Layout: ${v.label}`, detail: "Dock preset", action: () => applyPreset(k) })),
    { group: "Actions", label: "Jump to First Violation", detail: "v", action: () => jumpToViolation() },
    { group: "Actions", label: "Run Merkle Pass-vs-Fail Diff", detail: "Alt+Shift+D", action: () => runDiff() },
    { group: "Actions", label: "Open Chaos Explorer (PCT)", detail: "Alt+Shift+C", action: () => { focusOrOpenPanel("chaos"); loadChaosReport("explore_report.json"); } },
    { group: "Actions", label: "Open .rfspec Studio", detail: "Alt+Shift+S", action: () => { focusOrOpenPanel("rfspec"); loadRfspecFile(state.specPath || "bounded_queue.rfspec"); } },
    { group: "Actions", label: "Run CI Regression Gate", detail: "Alt+Shift+G", action: () => { focusOrOpenPanel("gate"); runCiGateQuery(); } },
    { group: "Theme & Motion", label: `Switch Theme (${state.theme === "dark" ? "Light" : "Dark"})`, detail: "t", action: () => setTheme(state.theme === "dark" ? "light" : "dark") },
    { group: "Theme & Motion", label: `Toggle Reduced Motion (${state.reducedMotion ? "OFF" : "ON"})`, detail: "Motion", action: () => setReducedMotion(!state.reducedMotion) },
    { group: "Theme & Motion", label: "Keyboard Shortcuts & Visual Legend", detail: "?", action: () => $("helpDialog").showModal() },
    { group: "Plugins", label: "Manage Plugins…", detail: `${state.plugins.length} loaded`, action: () => openPluginManager() },
    { group: "Plugins", label: "About ReplayFold", detail: "v1.0.0", action: () => openAbout() },
    ...state.plugins.flatMap((p) =>
      (p.ui?.commands || []).map((c) => ({
        group: "Plugins",
        label: `${p.name} — ${c.title}`,
        detail: `${p.id} · ${c.capability}`,
        action: () => openPluginPanelAndPrompt(p.id, c.id),
      }))
    ),
  ];
  return entries;
}

function renderPaletteList(query) {
  const list = $("paletteList");
  clear(list);
  const matches = matchPaletteQuery(query, buildPaletteEntries()).slice(0, 48);
  state.paletteItems = matches.map((m) => m.item);
  state.paletteIdx = Math.min(state.paletteIdx, Math.max(0, state.paletteItems.length - 1));
  let lastGroup = "";
  matches.forEach((m, i) => {
    const it = m.item;
    if (!query.trim() && it.group !== lastGroup) {
      lastGroup = it.group;
      list.append(el("li", { class: "palette-group-header", role: "presentation" }, text(it.group)));
    }
    const labelSpan = el("span");
    const lbl = it.label;
    if (m.ranges.length > 0) {
      const [s, e] = m.ranges[0];
      labelSpan.append(text(lbl.slice(0, s)), el("mark", { class: "palette-hl" }, text(lbl.slice(s, e))), text(lbl.slice(e)));
    } else {
      labelSpan.append(text(lbl));
    }
    const li = el(
      "li",
      { class: `palette-item${i === state.paletteIdx ? " active" : ""}`, role: "option" },
      labelSpan,
      el("span", { class: "menu-shortcut" }, text(it.detail))
    );
    li.addEventListener("click", () => {
      $("paletteDialog").close();
      it.action();
    });
    list.append(li);
  });
}

function openCommandPalette() {
  state.prevFocus = document.activeElement;
  const dlg = $("paletteDialog");
  const inp = $("paletteInput");
  inp.value = "";
  state.paletteIdx = 0;
  renderPaletteList("");
  dlg.showModal();
  inp.focus();
}

function openPluginManager() {
  const body = $("pluginModalBody");
  clear(body);
  for (const p of state.plugins) {
    const card = el(
      "div",
      { class: "panel-pad" },
      el("div", { class: "section-head" }, el("strong", null, text(`${p.name} (${p.id})`)), el("span", { class: `badge ${p.enabled ? "tone-ok" : "tone-danger"}` }, text(p.enabled ? "ENABLED" : "DISABLED"))),
      el("span", { class: "mono" }, text(`v${p.version} · ${p.runtime} · caps: ${(p.effective_capabilities || []).join(", ") || "none"}`)),
      el("p", null, text(p.description || "")),
      el(
        "button",
        { type: "button", class: "btn-subtle" },
        text("Open Panel")
      )
    );
    card.lastChild.addEventListener("click", () => {
      $("pluginModal").close();
      openPluginPanelAndPrompt(p.id, p.ui?.commands?.[0]?.id || "");
    });
    body.append(card);
  }
  if (!state.plugins.length) body.append(el("p", null, text("No plugins discovered.")));
  $("pluginModal").showModal();
}

function openMoveTabDialog(panelId) {
  const body = $("moveTabBody");
  clear(body);
  const gId = findPanelLocation(state.layoutTree, panelId)?.groupId || firstGroupId(state.layoutTree);
  const row = el("div", { class: "toolbar-group" });
  for (const zone of ["left", "right", "top", "bottom"]) {
    const b = el("button", { type: "button", class: "btn-subtle" }, text(`Split ${zone}`));
    b.addEventListener("click", () => {
      state.layoutTree = insertPanel(state.layoutTree, panelId, gId, zone);
      saveLayout();
      $("moveTabDialog").close();
      renderDock();
    });
    row.append(b);
  }
  body.append(el("p", null, text(`Move '${getPanelMeta(panelId).title}' to a new split:`)), row);
  $("moveTabDialog").showModal();
}

function openAbout() {
  $("aboutRuntimeInfo").textContent = `Plugins: ${state.plugins.length} · Git: ${state.gitStatus?.available ? state.gitStatus.branch : "n/a"} · Terminal: ${state.terminalStatus.enabled ? "enabled" : "disabled"}`;
  $("aboutDialog").showModal();
}

function stopPlayback() {
  state.ttPlaying = false;
  if (state.ttTimer) {
    clearInterval(state.ttTimer);
    state.ttTimer = 0;
  }
}

function setTimeTravelIndex(idx, glide = true) {
  if (!state.rangeEvents.length) return;
  const clamped = Math.max(0, Math.min(state.rangeEvents.length - 1, idx));
  state.ttCursorIdx = clamped;
  state.selectedEvent = state.rangeEvents[clamped];
  if (glide) {
    const viewW = timelineCanvas?.clientWidth || 800;
    const z = camera.zoom;
    const targetPan = Math.max(-60, clamped * (76 * z) - (viewW * 0.42 - 124));
    camera.jumpTo(targetPan, z, 18);
  }
  triggerFlowPulse(1.4);
  renderPanelIfMounted("timeline");
  renderPanelIfMounted("inspector");
  requestPaint(DIRTY_STATIC | DIRTY_CAMERA | DIRTY_FLOW);
}

function stepTimeTravel(delta) {
  if (!state.rangeEvents.length) return;
  stopPlayback();
  setTimeTravelIndex(state.ttCursorIdx + delta, true);
}

function startPlayback() {
  if (state.rangeEvents.length < 2) return;
  state.ttPlaying = true;
  const ms = Math.max(120, Math.round(700 / Math.max(0.25, state.ttSpeed)));
  state.ttTimer = setInterval(() => {
    if (state.ttCursorIdx >= state.rangeEvents.length - 1) {
      stopPlayback();
      renderPanelIfMounted("timeline");
      return;
    }
    setTimeTravelIndex(state.ttCursorIdx + 1, true);
  }, ms);
  renderPanelIfMounted("timeline");
}

function togglePlayback() {
  if (state.ttPlaying) {
    stopPlayback();
    renderPanelIfMounted("timeline");
  } else {
    if (state.ttCursorIdx >= state.rangeEvents.length - 1) state.ttCursorIdx = 0;
    startPlayback();
  }
}

async function jumpToTrigger() {
  const tr = state.summary?.trace;
  if (!tr || tr.trigger_step === null || tr.trigger_step === undefined || !state.tracePath) return;
  const tpos = Number(tr.trigger_step);
  if (state.lodMode !== "events" || tpos < state.rangeStart || tpos >= state.rangeStart + state.rangeEvents.length) {
    await expandAt(Math.max(0, tpos - 16), 96);
  }
  focusOrOpenPanel("timeline");
  setTimeTravelIndex(Math.max(0, tpos - state.rangeStart), true);
  triggerFlowPulse(2.4);
}

async function runCounterfactualReplay() {
  const v = validateCounterfactualPatchForm({
    target_event_id: state.cfTargetEventId,
    action: state.cfAction,
    value: state.cfIntValue,
    error_code: state.cfErrorCode,
    payload_json: state.cfPayloadJson,
    target_field: state.cfTargetField,
  });
  if (!v.ok) {
    state.cfError = v.error;
    renderPanelIfMounted("counterfactual");
    return;
  }
  state.cfError = "";
  state.cfRunning = true;
  renderPanelIfMounted("counterfactual");
  try {
    const body = { trace: state.tracePath, patches: [v.patch] };
    if (state.specPath) body.spec = state.specPath;
    const r = await apiPost("/api/counterfactual", body);
    if (!r.ok) {
      state.cfError = r.data?.diagnostic?.message || r.data?.message || `HTTP ${r.status}`;
      state.cfResult = null;
    } else {
      state.cfResult = r.data;
      triggerFlowPulse(2.4);
    }
  } catch (err) {
    state.cfError = String(err);
  } finally {
    state.cfRunning = false;
    renderPanelIfMounted("counterfactual");
  }
}

/* --- Bootstrap & Global Event Wiring --- */
function init() {
  try {
    const probe = document.createElement("canvas");
    state.webgl2Ready = Boolean(probe.getContext?.("webgl2"));
  } catch {
    state.webgl2Ready = false;
  }
  const mql = window.matchMedia?.("(prefers-reduced-motion: reduce)");
  mql?.addEventListener?.("change", (ev) => setReducedMotion(ev.matches));
  try {
    const saved = JSON.parse(localStorage.getItem("rf.wb.layout.v3") || "null");
    if (saved && saved.tree && LAYOUT_PRESETS[saved.presetKey]) {
      state.presetKey = saved.presetKey;
      state.layoutTree = saved.tree;
    }
  } catch {
    // Ignore malformed saved layout.
  }
  $("presetSelect").value = state.presetKey;
  $("presetSelect").addEventListener("change", (e) => applyPreset(e.target.value));
  $("themeBtn").addEventListener("click", () => setTheme(state.theme === "dark" ? "light" : "dark"));
  $("motionBtn").addEventListener("click", () => setReducedMotion(!state.reducedMotion));
  $("paletteBtn").addEventListener("click", () => openCommandPalette());
  $("artifactChip").addEventListener("click", () => openCommandPalette());
  $("jumpViolationBtn").addEventListener("click", () => jumpToViolation());
  $("closeHelpBtn").addEventListener("click", () => $("helpDialog").close());
  $("closeAboutBtn").addEventListener("click", () => $("aboutDialog").close());
  $("closePluginModalBtn").addEventListener("click", () => $("pluginModal").close());
  $("closeMoveTabBtn").addEventListener("click", () => $("moveTabDialog").close());

  $("paletteInput").addEventListener("input", (e) => renderPaletteList(e.target.value));
  $("paletteInput").addEventListener("keydown", (e) => {
    if (e.key === "ArrowDown") {
      e.preventDefault();
      state.paletteIdx = Math.min(state.paletteItems.length - 1, state.paletteIdx + 1);
      renderPaletteList(e.target.value);
    } else if (e.key === "ArrowUp") {
      e.preventDefault();
      state.paletteIdx = Math.max(0, state.paletteIdx - 1);
      renderPaletteList(e.target.value);
    } else if (e.key === "Enter" && state.paletteItems[state.paletteIdx]) {
      e.preventDefault();
      $("paletteDialog").close();
      state.paletteItems[state.paletteIdx].action();
    }
  });
  $("paletteDialog").addEventListener("close", () => state.prevFocus?.focus?.());

  document.addEventListener("click", () => closeAllMenus());
  document.addEventListener("keydown", (e) => {
    if (e.key === "Escape") {
      closeAllMenus();
      return;
    }
    if ((e.ctrlKey && e.shiftKey && e.key.toLowerCase() === "p") || e.key === "F1") {
      e.preventDefault();
      openCommandPalette();
      return;
    }
    if (e.ctrlKey && e.key === "`") {
      e.preventDefault();
      focusOrOpenPanel("terminal");
      return;
    }
    if (e.ctrlKey && e.altKey && ["1", "2", "3", "4"].includes(e.key)) {
      e.preventDefault();
      applyPreset(["fault", "distributed", "formal", "compact"][Number(e.key) - 1]);
      return;
    }
    if (e.ctrlKey && e.altKey && e.key.toLowerCase() === "m") {
      e.preventDefault();
      openMoveTabDialog(state.activePanel);
      return;
    }
    if (e.altKey && e.key.toLowerCase() === "m") {
      e.preventDefault();
      toggleMaximize();
      return;
    }
    if (e.altKey && e.key.toLowerCase() === "x") {
      e.preventDefault();
      closePanel(state.activePanel);
      return;
    }
    if (e.altKey && e.shiftKey && e.key.toLowerCase() === "t") {
      e.preventDefault();
      reopenClosedPanel();
      return;
    }
    if (e.altKey && e.shiftKey && e.key.toLowerCase() === "d") {
      e.preventDefault();
      runDiff();
      return;
    }
    if (e.altKey && e.shiftKey && e.key.toLowerCase() === "w") {
      e.preventDefault();
      if (state.selectedEvent) state.cfTargetEventId = String(state.selectedEvent.event_id);
      focusOrOpenPanel("counterfactual");
      return;
    }
    if (e.altKey && e.shiftKey && e.key.toLowerCase() === "c") {
      e.preventDefault();
      focusOrOpenPanel("chaos");
      loadChaosReport("explore_report.json");
      return;
    }
    if (e.altKey && e.shiftKey && e.key.toLowerCase() === "s") {
      e.preventDefault();
      focusOrOpenPanel("rfspec");
      loadRfspecFile(state.specPath || "bounded_queue.rfspec");
      return;
    }
    if (e.altKey && e.shiftKey && e.key.toLowerCase() === "g") {
      e.preventDefault();
      focusOrOpenPanel("gate");
      runCiGateQuery();
      return;
    }
    const tag = (e.target?.tagName || "").toLowerCase();
    if (["input", "textarea", "select"].includes(tag) || document.querySelector("dialog[open]")) {
      return;
    }
    if (e.key === "t") setTheme(state.theme === "dark" ? "light" : "dark");
    else if (e.key === "?") $("helpDialog").showModal();
    else if (e.key === "v") {
      jumpToViolation();
      triggerFlowPulse(2.4);
    } else if (e.key === "g") jumpToTrigger();
    else if (e.key === "c") collapseToBlocks();
    else if (e.key === "[") stepTimeTravel(-1);
    else if (e.key === "]") stepTimeTravel(1);
    else if (e.key === " " && !["button", "a"].includes(tag) && e.target?.getAttribute?.("role") !== "tab") {
      e.preventDefault();
      togglePlayback();
    }
  });

  document.addEventListener("visibilitychange", () => {
    if (document.hidden) {
      pulseRemainingSec = 0;
      stopPlayback();
    } else {
      triggerFlowPulse(1.2);
    }
  });
  window.addEventListener("resize", () => requestPaint(DIRTY_STATIC));

  setReducedMotion(state.reducedMotion);
  loadHealthAndInit();
}

init();
