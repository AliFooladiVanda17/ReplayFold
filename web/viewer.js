/* ReplayFold Interactive Trace Viewer (ES2020, offline, zero dependencies)
 *
 * Security invariants:
 *   - Safe DOM APIs only: createElement / createElementNS / textContent.
 *   - Zero innerHTML, outerHTML, insertAdjacentHTML, document.write, eval, Function.
 *   - All 64-bit identifiers remain decimal strings; never coerced to Number.
 *   - Zero invented state transitions: renders strictly from embedded simulator JSON.
 */
(function () {
  "use strict";

  const SVG_NS = "http://www.w3.org/2000/svg";
  const TABLE_PAGE_SIZE = 50;
  const TRIAL_TABLE_PAGE_SIZE = 50;
  const PLAY_BASE_MS = 1100;
  const RF_ICON_PATHS = {
    ok: "M2 8a6 6 0 1 0 12 0a6 6 0 1 0 -12 0M5.5 8.2l1.7 1.7l3.5-3.6",
    vio: "M5.5 2h5L14 5.5v5L10.5 14h-5L2 10.5v-5ZM6 6l4 4M10 6l-4 4",
    div: "M3 6h10M3 10h10M10.5 3.5l-5 9",
    inv: "M8 2.5L14 13H2ZM8 6.8v2.4M8 11.2h.01",
    halt: "M2.5 8a5.5 5.5 0 1 0 11 0a5.5 5.5 0 1 0 -11 0M4.2 11.8l7.6-7.6",
    swap: "M3 5.5h9l-2.5-2.5M13 10.5H4l2.5 2.5",
    retry: "M3 10.5a5.5 5.5 0 1 0 0-5M3 2.6V5.5H5.9",
    sun: "M5.5 8a2.5 2.5 0 1 0 5 0a2.5 2.5 0 1 0 -5 0M8 1.5v1.3M8 13.2v1.3M1.5 8h1.3M13.2 8h1.3M3.4 3.4l.9.9M11.7 11.7l.9.9M12.6 3.4l-.9.9M4.3 11.7l-.9.9",
    moon: "M13.2 9.8A5.5 5.5 0 0 1 6.2 2.8a5.5 5.5 0 1 0 7 7Z",
    play: "M4.5 2.5L13 8l-8.5 5.5Z",
    pause: "M3.5 3h2.5v10H3.5ZM10 3h2.5v10H10Z",
    info: "M2 8a6 6 0 1 0 12 0a6 6 0 1 0 -12 0M8 5.2h.01M8 7.8v3.2",
  };

  function rfIcon(name, size) {
    const px = size || 13;
    const d = hasOwn(RF_ICON_PATHS, name) ? RF_ICON_PATHS[name] : RF_ICON_PATHS.info;
    const svg = svgEl("svg", {
      class: "rf-icon",
      viewBox: "0 0 16 16",
      width: String(px),
      height: String(px),
      fill: "none",
      stroke: "currentColor",
      "stroke-width": "1.5",
      "stroke-linecap": "round",
      "stroke-linejoin": "round",
      "aria-hidden": "true",
    });
    svg.appendChild(svgEl("path", { d: d }));
    return svg;
  }

  function getVerdictIconName(verdict) {
    switch (verdict) {
      case "clean":
        return "ok";
      case "target_reproduced":
      case "internal_error":
      case "malformed_input":
        return "vio";
      case "different_failure":
        return "div";
      case "invalid_history":
        return "inv";
      case "resource_exhaustion":
      case "budget_exhausted":
      case "cancelled":
        return "halt";
      default:
        return "info";
    }
  }

  function readSavedTheme() {
    try {
      const t = window.localStorage.getItem("rf-viewer-theme");
      if (t === "dark" || t === "light") {
        return t;
      }
    } catch (_err) {
      // Storage unavailable in restricted file:// contexts.
    }
    return null;
  }

  function applyTheme(theme, persist) {
    const resolved = theme === "light" ? "light" : "dark";
    document.documentElement.dataset.theme = resolved;
    if (persist) {
      try {
        window.localStorage.setItem("rf-viewer-theme", resolved);
      } catch (_err) {
        // Ignore storage write errors.
      }
    }
    const btn = document.getElementById("theme-toggle");
    const lbl = document.getElementById("theme-toggle-label");
    const iconSvg = document.getElementById("theme-toggle-icon");
    if (lbl) {
      lbl.textContent = resolved === "dark" ? "Light" : "Dark";
    }
    if (btn) {
      btn.setAttribute("aria-pressed", resolved === "light" ? "true" : "false");
      btn.setAttribute("aria-label", resolved === "dark" ? "Switch to Porcelain Light theme" : "Switch to Graphite Dark theme");
    }
    if (iconSvg) {
      const pathEl = iconSvg.querySelector("path");
      if (pathEl) {
        pathEl.setAttribute("d", resolved === "dark" ? RF_ICON_PATHS.sun : RF_ICON_PATHS.moon);
      }
    }
  }

  function initTheme() {
    const saved = readSavedTheme();
    const prefersLight = Boolean(window.matchMedia && window.matchMedia("(prefers-color-scheme: light)").matches);
    const initial = saved || (prefersLight ? "light" : "dark");
    applyTheme(initial, false);
    const btn = document.getElementById("theme-toggle");
    if (btn) {
      btn.addEventListener("click", function () {
        const cur = document.documentElement.dataset.theme === "light" ? "light" : "dark";
        const next = cur === "dark" ? "light" : "dark";
        applyTheme(next, true);
        announce("Switched to " + (next === "dark" ? "Graphite Dark" : "Porcelain Light") + " theme.");
      });
    }
  }

  const state = {
    bundle: null,
    isBundle: false,
    datasetId: null,
    viewKey: "reduced",
    frameIdx: 0,
    playing: false,
    playTimer: null,
    speed: 1,
    focusBay: null,
    focusActor: "all",
    searchQuery: "",
    filterMode: "all",
    tablePage: 0,
    trialPage: 0,
    selectedDeletionId: null,
    selectedTrialIdx: null,
    errorMessage: null,
  };

  // Persistent DOM references inside the current dataset/view shell so stepping
  // never destroys focus on playback buttons, slider, or search input.
  let refs = {};

  function hasOwn(obj, key) {
    return obj !== null && obj !== undefined && typeof obj === "object" && Object.prototype.hasOwnProperty.call(obj, key);
  }

  function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) {
      node.className = className;
    }
    if (text !== undefined && text !== null) {
      node.textContent = String(text);
    }
    return node;
  }

  function svgEl(tag, attrs, text) {
    const node = document.createElementNS(SVG_NS, tag);
    if (attrs) {
      const keys = Object.keys(attrs);
      for (let i = 0; i < keys.length; i += 1) {
        const k = keys[i];
        const v = attrs[k];
        if (v !== undefined && v !== null) {
          node.setAttribute(k, String(v));
        }
      }
    }
    if (text !== undefined && text !== null) {
      node.textContent = String(text);
    }
    return node;
  }

  function clearNode(node) {
    if (!node) {
      return;
    }
    while (node.firstChild) {
      node.removeChild(node.firstChild);
    }
  }

  function asStr(value, fallback) {
    if (value === undefined || value === null) {
      return fallback !== undefined ? fallback : "";
    }
    return String(value);
  }

  function announce(msg) {
    const live = document.getElementById("live-announcer");
    if (!live) {
      return;
    }
    live.textContent = "";
    // Defer slightly so screen readers consistently announce repeated messages.
    window.setTimeout(function () {
      live.textContent = msg;
    }, 20);
  }

  function getActiveDataset() {
    if (!state.bundle || !Array.isArray(state.bundle.datasets) || state.bundle.datasets.length === 0) {
      return null;
    }
    for (let i = 0; i < state.bundle.datasets.length; i += 1) {
      if (state.bundle.datasets[i].id === state.datasetId) {
        return state.bundle.datasets[i];
      }
    }
    return state.bundle.datasets[0];
  }

  function getActiveReport() {
    const ds = getActiveDataset();
    if (!ds || !ds.views) {
      return null;
    }
    if (ds.views[state.viewKey]) {
      return ds.views[state.viewKey];
    }
    const keys = Object.keys(ds.views);
    return keys.length > 0 ? ds.views[keys[0]] : null;
  }

  function getActiveReduction() {
    const report = getActiveReport();
    if (report && report.reduction && typeof report.reduction === "object") {
      return { record: report.reduction, fromView: state.viewKey };
    }
    const ds = getActiveDataset();
    if (ds && ds.views) {
      if (ds.views.reduced && ds.views.reduced.reduction) {
        return { record: ds.views.reduced.reduction, fromView: "reduced" };
      }
      if (ds.views.original && ds.views.original.reduction) {
        return { record: ds.views.original.reduction, fromView: "original" };
      }
    }
    return { record: null, fromView: null };
  }

  function getFrames(report) {
    return report && Array.isArray(report.frames) ? report.frames : [];
  }

  function findFrameIndexByEventId(frames, eventId) {
    if (!eventId) {
      return -1;
    }
    const target = String(eventId);
    for (let i = 0; i < frames.length; i += 1) {
      if (asStr(frames[i].event_id) === target) {
        return i;
      }
    }
    return -1;
  }

  function getVerdictGlyph(verdict) {
    switch (verdict) {
      case "clean":
        return "✓";
      case "target_reproduced":
        return "✗";
      case "different_failure":
        return "≠";
      case "invalid_history":
        return "⚠";
      case "resource_exhaustion":
      case "budget_exhausted":
      case "cancelled":
        return "⊘";
      case "malformed_input":
      case "internal_error":
        return "✗";
      default:
        return "•";
    }
  }

  function getVerdictBadgeClass(verdict) {
    switch (verdict) {
      case "clean":
        return "badge badge-ok";
      case "target_reproduced":
      case "internal_error":
      case "malformed_input":
        return "badge badge-vio";
      case "different_failure":
        return "badge badge-div";
      case "invalid_history":
        return "badge badge-inv";
      case "resource_exhaustion":
      case "budget_exhausted":
      case "cancelled":
        return "badge badge-halt";
      default:
        return "badge";
    }
  }

  function makeBadge(text, className, title, iconName) {
    const b = el("span", className || "badge");
    if (iconName) {
      b.appendChild(rfIcon(iconName, 12));
    }
    b.appendChild(document.createTextNode(String(text)));
    if (title) {
      b.title = title;
    }
    return b;
  }

  function formatPayloadSummary(frame) {
    if (!frame) {
      return "";
    }
    const parts = [];
    const p = frame.payload && typeof frame.payload === "object" ? frame.payload : {};
    if (p.bay !== undefined && p.bay !== null) {
      parts.push("bay=" + asStr(p.bay));
    }
    if (p.reservation_id !== undefined && p.reservation_id !== null) {
      parts.push("res=" + asStr(p.reservation_id));
    }
    if (p.command_id !== undefined && p.command_id !== null) {
      parts.push("cmd=" + asStr(p.command_id));
    }
    if (frame.causal_ref !== undefined && frame.causal_ref !== null) {
      parts.push("causal_ref=" + asStr(frame.causal_ref));
    }
    if (parts.length === 0) {
      return "—";
    }
    return parts.join(" ");
  }

  function isRetryEvent(frame, prevFrames) {
    if (!frame || frame.action !== "STEP") {
      return false;
    }
    const out = frame.faulty && asStr(frame.faulty.outcome);
    if (out === "retry_advanced" || out === "retry_noop") {
      return true;
    }
    const fixOut = frame.fixed && asStr(frame.fixed.outcome);
    if (fixOut === "retry_noop" || fixOut === "retry_advanced") {
      return true;
    }
    if (prevFrames) {
      const cmd = frame.payload && frame.payload.command_id;
      if (cmd !== undefined && cmd !== null && prevFrames.indexOf(frame.actor + ":" + cmd) !== -1) {
        return true;
      }
    }
    return false;
  }

  function getDefaultFrameIndex(report) {
    const frames = getFrames(report);
    if (frames.length === 0) {
      return 0;
    }
    const v = report.verdict || {};
    if (v.first_violation && v.first_violation.event_id) {
      const idx = findFrameIndexByEventId(frames, v.first_violation.event_id);
      if (idx >= 0) {
        return idx;
      }
    }
    for (let i = 0; i < frames.length; i += 1) {
      if (frames[i].is_violation) {
        return i;
      }
    }
    if (v.first_divergence && v.first_divergence.event_id) {
      const idx = findFrameIndexByEventId(frames, v.first_divergence.event_id);
      if (idx >= 0) {
        return idx;
      }
    }
    for (let i = 0; i < frames.length; i += 1) {
      if (frames[i].is_divergence) {
        return i;
      }
    }
    if (v.faulty_verdict === "invalid_history") {
      for (let i = 0; i < frames.length; i += 1) {
        if (frames[i].faulty && frames[i].faulty.status === "invalid_event") {
          return i;
        }
      }
    }
    return 0;
  }

  function getDefaultFocusBay(report) {
    const fk = report && report.verdict && report.verdict.failure_key;
    if (fk && fk.bay !== undefined && fk.bay !== null) {
      return asStr(fk.bay);
    }
    const bays = report && report.entities && Array.isArray(report.entities.bays) ? report.entities.bays : [];
    if (bays.length > 0) {
      return asStr(bays[0]);
    }
    return null;
  }

  function getReducedDisplayIndexMap(reduction) {
    const map = {};
    if (reduction && Array.isArray(reduction.retained_event_ids)) {
      for (let i = 0; i < reduction.retained_event_ids.length; i += 1) {
        map[asStr(reduction.retained_event_ids[i])] = i + 1;
      }
    }
    return map;
  }

  function getRetainedSet(reduction) {
    const set = {};
    if (reduction && Array.isArray(reduction.retained_event_ids)) {
      for (let i = 0; i < reduction.retained_event_ids.length; i += 1) {
        set[asStr(reduction.retained_event_ids[i])] = true;
      }
    }
    return set;
  }

  function getDisplayNumber(frame, fallbackIdx) {
    if (frame && typeof frame.display_index === "number" && Number.isFinite(frame.display_index)) {
      return frame.display_index + 1;
    }
    return fallbackIdx + 1;
  }

  function stopPlayback() {
    if (state.playTimer !== null) {
      window.clearInterval(state.playTimer);
      state.playTimer = null;
    }
    state.playing = false;
    updatePlayButton();
  }

  function startPlayback() {
    const report = getActiveReport();
    const frames = getFrames(report);
    if (frames.length <= 1) {
      return;
    }
    if (state.frameIdx >= frames.length - 1) {
      state.frameIdx = 0;
      renderDynamicFrame();
    }
    stopPlayback();
    state.playing = true;
    const intervalMs = Math.max(200, Math.round(PLAY_BASE_MS / state.speed));
    state.playTimer = window.setInterval(function () {
      const curFrames = getFrames(getActiveReport());
      if (state.frameIdx < curFrames.length - 1) {
        state.frameIdx += 1;
        renderDynamicFrame({ fromPlayback: true });
      } else {
        stopPlayback();
        announce("Playback reached end of trace.");
      }
    }, intervalMs);
    updatePlayButton();
    announce("Playback started at " + state.speed + "x speed.");
  }

  function updatePlayButton() {
    if (!refs.btnPlay) {
      return;
    }
    const frames = getFrames(getActiveReport());
    refs.btnPlay.disabled = frames.length <= 1;
    clearNode(refs.btnPlay);
    refs.btnPlay.appendChild(rfIcon(state.playing ? "pause" : "play", 13));
    refs.btnPlay.appendChild(document.createTextNode(state.playing ? "Pause" : "Play"));
    refs.btnPlay.setAttribute("aria-pressed", state.playing ? "true" : "false");
    refs.btnPlay.setAttribute("aria-label", state.playing ? "Pause trace playback" : "Play trace step by step");
  }

  function seekToFrame(idx, opts) {
    const report = getActiveReport();
    const frames = getFrames(report);
    if (frames.length === 0) {
      return;
    }
    const clamped = Math.max(0, Math.min(frames.length - 1, idx));
    const options = opts || {};
    if (!options.keepPlaying) {
      stopPlayback();
    }
    state.frameIdx = clamped;
    // Keep selected bay aligned if event touches another bay and user didn't lock another bay.
    const fr = frames[clamped];
    if (report.metadata && report.metadata.model === "dispatch" && options.syncBay) {
      const evBay = (fr.payload && fr.payload.bay) ||
        (fr.faulty && fr.faulty.state && fr.faulty.state.in_flight_release && fr.faulty.state.in_flight_release.bay);
      if (evBay !== undefined && evBay !== null) {
        state.focusBay = asStr(evBay);
      }
    }
    renderDynamicFrame(options);
    if (options.announce !== false) {
      const statusPart = fr.is_violation
        ? "violation"
        : fr.is_divergence
          ? "divergence"
          : (fr.faulty && fr.faulty.status === "invalid_event" ? "invalid event" : "step");
      const isWin = Boolean(report.metadata && report.metadata.sampling && report.metadata.sampling.windowed);
      const countLabel = isWin
        ? "Frame " + (clamped + 1) + " of " + frames.length + " sampled (source #" + getDisplayNumber(fr, clamped) + " of " + asStr(report.metadata.original_event_count) + ")"
        : "Frame " + (clamped + 1) + " of " + frames.length;
      announce(
        countLabel +
          ", event ID " + asStr(fr.event_id) + ", tick " + asStr(fr.tick) + ", " +
          asStr(fr.actor) + " " + asStr(fr.action) + ", " + statusPart + "."
      );
    }
    if (options.scrollToStage && refs.schematicSection) {
      refs.schematicSection.scrollIntoView({ behavior: "auto", block: "nearest" });
      if (refs.currentEventBar) {
        refs.currentEventBar.classList.remove("is-focus-pulse");
        void refs.currentEventBar.offsetWidth;
        refs.currentEventBar.classList.add("is-focus-pulse");
      }
    }
  }

  function normalizeEmbeddedData(raw) {
    if (!raw || typeof raw !== "object") {
      throw new Error("Embedded trace JSON is missing or not an object.");
    }
    if (raw.schema === "replayfold.viewer_bundle" && Array.isArray(raw.datasets) && raw.datasets.length > 0) {
      return { bundle: raw, isBundle: true };
    }
    if (raw.schema === "replayfold.report") {
      const model = raw.metadata && raw.metadata.model ? asStr(raw.metadata.model) : "trace";
      const label = model === "dispatch"
        ? "Case B: Loading Bay Dispatch"
        : model === "retry"
          ? "Case A: Command Retry"
          : "ReplayFold Trace Report";
      const wrapped = {
        schema: "replayfold.viewer_bundle",
        schema_version: 1,
        default_dataset_id: "single",
        tool_version: (raw.metadata && asStr(raw.metadata.tool_version)) || "1.0.0",
        static_precomputed: true,
        datasets: [
          {
            id: "single",
            label: label,
            short_label: label,
            subtitle: "Single embedded trace report",
            default_view: "report",
            commands: null,
            views: { report: raw },
          },
        ],
      };
      return { bundle: wrapped, isBundle: false };
    }
    throw new Error("Unsupported embedded JSON schema: " + asStr(raw.schema, "unknown"));
  }

  function loadEmbeddedData() {
    const scriptEl = document.getElementById("replayfold-data");
    if (!scriptEl) {
      state.errorMessage = "Missing <script id=\"replayfold-data\"> payload inside HTML.";
      return;
    }
    try {
      const text = scriptEl.textContent || "";
      if (!text.trim()) {
        throw new Error("Embedded JSON payload is empty.");
      }
      const parsed = JSON.parse(text);
      const norm = normalizeEmbeddedData(parsed);
      state.bundle = norm.bundle;
      state.isBundle = norm.isBundle;

      const defaultId = norm.bundle.default_dataset_id;
      let chosen = norm.bundle.datasets[0];
      for (let i = 0; i < norm.bundle.datasets.length; i += 1) {
        if (norm.bundle.datasets[i].id === defaultId) {
          chosen = norm.bundle.datasets[i];
          break;
        }
      }
      state.datasetId = chosen.id;
      state.viewKey = chosen.default_view && chosen.views[chosen.default_view]
        ? chosen.default_view
        : Object.keys(chosen.views)[0];
      const report = getActiveReport();
      state.frameIdx = getDefaultFrameIndex(report);
      state.focusBay = getDefaultFocusBay(report);
      const red = getActiveReduction().record;
      state.selectedDeletionId = red && Array.isArray(red.single_deletion_checks) && red.single_deletion_checks.length > 0
        ? asStr(red.single_deletion_checks[0].retained_event_id)
        : null;
    } catch (err) {
      state.errorMessage = err && err.message ? err.message : String(err);
    }
  }

  function switchDataset(datasetId) {
    stopPlayback();
    state.datasetId = datasetId;
    const ds = getActiveDataset();
    if (!ds) {
      return;
    }
    state.viewKey = ds.default_view && ds.views[ds.default_view]
      ? ds.default_view
      : Object.keys(ds.views)[0];
    const report = getActiveReport();
    state.frameIdx = getDefaultFrameIndex(report);
    state.focusBay = getDefaultFocusBay(report);
    state.focusActor = "all";
    state.searchQuery = "";
    state.filterMode = "all";
    state.tablePage = 0;
    state.trialPage = 0;
    state.selectedTrialIdx = null;
    const red = getActiveReduction().record;
    state.selectedDeletionId = red && Array.isArray(red.single_deletion_checks) && red.single_deletion_checks.length > 0
      ? asStr(red.single_deletion_checks[0].retained_event_id)
      : null;
    renderNav();
    renderWorkbench();
    announce("Switched to " + asStr(ds.label) + ", " + state.viewKey + " view.");
  }

  function switchView(viewKey) {
    const ds = getActiveDataset();
    if (!ds || !ds.views || !ds.views[viewKey] || state.viewKey === viewKey) {
      return;
    }
    stopPlayback();
    const prevReport = getActiveReport();
    const prevFrames = getFrames(prevReport);
    const prevEventId = prevFrames[state.frameIdx] ? asStr(prevFrames[state.frameIdx].event_id) : null;

    state.viewKey = viewKey;
    const report = getActiveReport();
    const nextFrames = getFrames(report);
    // Preserve exact event_id when toggling Original <-> Reduced if present.
    const matchingIdx = findFrameIndexByEventId(nextFrames, prevEventId);
    state.frameIdx = matchingIdx >= 0 ? matchingIdx : getDefaultFrameIndex(report);
    state.focusBay = getDefaultFocusBay(report);
    state.focusActor = "all";
    state.tablePage = Math.floor(state.frameIdx / TABLE_PAGE_SIZE);
    renderNav();
    renderWorkbench();
    announce("Switched to " + viewKey + " view (" + nextFrames.length + " frames loaded).");
  }

  function renderNav() {
    const navBar = document.getElementById("dataset-nav");
    const container = document.getElementById("dataset-nav-inner");
    clearNode(container);
    if (!state.bundle || state.errorMessage) {
      navBar.hidden = true;
      return;
    }
    const ds = getActiveDataset();
    const viewKeys = ds && ds.views ? Object.keys(ds.views) : [];
    const showTabs = state.bundle.datasets.length > 1;
    const showViewToggle = viewKeys.length > 1;
    if (!showTabs && !showViewToggle) {
      navBar.hidden = true;
      return;
    }
    navBar.hidden = false;

    if (showTabs) {
      const tabList = el("div", "tab-list");
      tabList.setAttribute("role", "tablist");
      tabList.setAttribute("aria-label", "Example trace cases");

      const tabButtons = [];
      state.bundle.datasets.forEach(function (item, idx) {
        const selected = item.id === state.datasetId;
        const btn = el("button", "tab-btn");
        btn.type = "button";
        btn.id = "tab-" + item.id;
        btn.setAttribute("role", "tab");
        btn.setAttribute("aria-selected", selected ? "true" : "false");
        btn.setAttribute("tabindex", selected ? "0" : "-1");
        btn.setAttribute("aria-controls", "main-content");
        btn.appendChild(el("span", "", asStr(item.short_label || item.label)));
        const red = item.views && item.views.reduced && item.views.reduced.reduction;
        if (red) {
          btn.appendChild(el("span", "tab-meta num", asStr(red.original_count) + "→" + asStr(red.reduced_count)));
        }
        btn.addEventListener("click", function () {
          switchDataset(item.id);
          const nextTab = document.getElementById("tab-" + item.id);
          if (nextTab) {
            nextTab.focus();
          }
        });
        btn.addEventListener("keydown", function (ev) {
          let targetIdx = -1;
          if (ev.key === "ArrowRight") {
            targetIdx = (idx + 1) % state.bundle.datasets.length;
          } else if (ev.key === "ArrowLeft") {
            targetIdx = (idx - 1 + state.bundle.datasets.length) % state.bundle.datasets.length;
          } else if (ev.key === "Home") {
            targetIdx = 0;
          } else if (ev.key === "End") {
            targetIdx = state.bundle.datasets.length - 1;
          }
          if (targetIdx >= 0) {
            ev.preventDefault();
            const targetItem = state.bundle.datasets[targetIdx];
            switchDataset(targetItem.id);
            const nextTab = document.getElementById("tab-" + targetItem.id);
            if (nextTab) {
              nextTab.focus();
            }
          }
        });
        tabButtons.push(btn);
        tabList.appendChild(btn);
      });
      container.appendChild(tabList);
    }

    if (showViewToggle && ds) {
      const group = el("div", "view-toggle");
      group.setAttribute("role", "group");
      group.setAttribute("aria-label", "Precomputed trace view");
      group.appendChild(el("span", "view-toggle-label", "View:"));

      const orderedKeys = ["reduced", "original"].filter(function (k) {
        return Boolean(ds.views[k]);
      });
      viewKeys.forEach(function (k) {
        if (orderedKeys.indexOf(k) === -1) {
          orderedKeys.push(k);
        }
      });

      orderedKeys.forEach(function (k) {
        const rep = ds.views[k];
        const total = k === "reduced"
          ? (rep.metadata && rep.metadata.reduced_event_count !== undefined
            ? rep.metadata.reduced_event_count
            : getFrames(rep).length)
          : (rep.metadata ? rep.metadata.original_event_count : getFrames(rep).length);
        const isWin = Boolean(rep.metadata && rep.metadata.sampling && rep.metadata.sampling.windowed);
        const labelBase = k === "reduced" ? "Reduced" : k === "original" ? "Original" : k;
        const label = labelBase + " (" + total + (isWin ? " · sampled" : "") + ")";
        const btn = el("button", "seg-btn", label);
        btn.type = "button";
        btn.setAttribute("aria-pressed", state.viewKey === k ? "true" : "false");
        btn.addEventListener("click", function () {
          switchView(k);
        });
        group.appendChild(btn);
      });
      container.appendChild(group);
    }
  }

  function renderErrorState(root) {
    clearNode(root);
    const panel = el("section", "panel hero-panel");
    panel.setAttribute("role", "alert");
    panel.appendChild(el("h2", "hero-title", "Could not load embedded trace data"));
    panel.appendChild(el("p", "qa-body", asStr(state.errorMessage)));
    panel.appendChild(
      el(
        "div",
        "notice notice-neutral",
        "Regenerate this offline HTML file with tools/report.py or replayfold report <trace.jsonl> --out <path.html>."
      )
    );
    root.appendChild(panel);
  }

  function buildHeroSummary(report, reductionInfo, ds) {
    const v = report.verdict || {};
    const m = report.metadata || {};
    const fk = v.failure_key || null;
    const frames = getFrames(report);
    const red = reductionInfo.record;
    const model = asStr(m.model, "unknown");
    const faultyV = asStr(v.faulty_verdict, "unknown");
    const fixedV = asStr(v.fixed_verdict, "unknown");

    let heroMod = "";
    if (faultyV === "clean") {
      heroMod = " hero-clean";
    } else if (faultyV === "invalid_history") {
      heroMod = " hero-invalid";
    } else if (faultyV === "resource_exhaustion" || faultyV === "cancelled" || faultyV === "budget_exhausted") {
      heroMod = " hero-halt";
    }

    const section = el("section", "panel hero-panel" + heroMod);
    section.setAttribute("aria-labelledby", "hero-title");

    // Badges row (restrained icon + label chips, no visual clutter)
    const badges = el("div", "hero-badges");
    badges.appendChild(
      makeBadge(
        "Faulty: " + faultyV,
        getVerdictBadgeClass(faultyV),
        "Verdict under faulty runtime policy",
        getVerdictIconName(faultyV)
      )
    );
    badges.appendChild(
      makeBadge(
        "Fixed: " + fixedV,
        getVerdictBadgeClass(fixedV),
        "Verdict under fixed runtime policy",
        getVerdictIconName(fixedV)
      )
    );
    if (red) {
      if (red.one_minimal_verified) {
        badges.appendChild(makeBadge("1-minimal verified", "badge badge-ok", null, "ok"));
      } else if (red.outcome === "budget_exhausted") {
        badges.appendChild(makeBadge("Budget exhausted (unverified)", "badge badge-halt", null, "halt"));
      } else if (red.outcome === "cancelled") {
        badges.appendChild(makeBadge("Cancelled (unverified)", "badge badge-halt", null, "halt"));
      } else if (red.outcome === "baseline_not_reproduced" || red.outcome === "empty_trace") {
        badges.appendChild(makeBadge(asStr(red.outcome), "badge"));
      } else {
        badges.appendChild(makeBadge("Unverified (" + asStr(red.outcome) + ")", "badge badge-div", null, "inv"));
      }
      if (red.cold_replay_verified) {
        badges.appendChild(makeBadge("Cold replay verified", "badge badge-ok", null, "ok"));
      } else {
        badges.appendChild(makeBadge("Cold replay not verified", "badge badge-div", null, "inv"));
      }
    }
    badges.appendChild(makeBadge("Model: " + model, "badge"));
    section.appendChild(badges);

    // Plain-English headline
    let headline = "Trace comparison ready";
    if (frames.length === 0 && faultyV === "clean") {
      headline = "Empty trace — 0 events, both policies clean";
    } else if (faultyV === "target_reproduced" && fk && fk.model === "dispatch") {
      const bay = asStr(fk.bay, "?");
      const claims = Array.isArray(fk.claims) ? fk.claims : [];
      const pairText = claims.length >= 2
        ? asStr(claims[0].actor) + "/" + asStr(claims[0].reservation_id) + " and " +
          asStr(claims[1].actor) + "/" + asStr(claims[1].reservation_id)
        : "two rovers";
      headline = "Stale release cleared bay " + bay + " — conflicting local claims (" + pairText + ")";
    } else if (faultyV === "target_reproduced" && fk && fk.model === "retry") {
      headline = "Restart dropped last_cmd_id — duplicate command " + asStr(fk.command_id) + " moved rover " + asStr(fk.actor) + " twice";
    } else if (faultyV === "clean") {
      headline = "No invariant violation detected under either policy";
    } else if (faultyV === "invalid_history") {
      headline = "Invalid history — input violates model legality rules";
    } else if (faultyV === "resource_exhaustion") {
      headline = "Stopped on resource limit — simulated queue or capacity exhausted";
    } else if (faultyV === "different_failure") {
      headline = "Faulty policy violated an invariant with a different failure key";
    } else if (faultyV === "cancelled") {
      headline = "Replay cancelled before completing";
    }
    const h2 = el("h2", "hero-title", headline);
    h2.id = "hero-title";
    section.appendChild(h2);

    // Compact meta row
    const metaRow = el("div", "hero-meta-row");
    function addMeta(label, value) {
      const span = el("span", "hero-meta-item num");
      span.appendChild(document.createTextNode(label + ": "));
      span.appendChild(el("strong", "mono", value));
      metaRow.appendChild(span);
    }
    if (red) {
      addMeta("Reduction", asStr(red.original_count) + " → " + asStr(red.reduced_count) + " events");
    } else {
      addMeta("Events", asStr(m.original_event_count, String(frames.length)));
    }
    addMeta("Seed", asStr(m.seed, "—"));
    if (fk && fk.model === "dispatch") {
      const actors = Array.isArray(fk.claims) ? fk.claims.map(function (c) { return asStr(c.actor); }).join(", ") : "—";
      addMeta("Failing entities", "Rovers " + actors + " · Bay " + asStr(fk.bay));
    } else if (fk && fk.model === "retry") {
      addMeta("Failing entity", "Rover " + asStr(fk.actor) + " · cmd " + asStr(fk.command_id));
    }
    const curMeta = el("span", "hero-meta-item num");
    curMeta.appendChild(document.createTextNode("Current position: "));
    const curStrong = el("strong", "mono", "—");
    refs.heroTick = curStrong;
    curMeta.appendChild(curStrong);
    metaRow.appendChild(curMeta);
    section.appendChild(metaRow);

    // Jump buttons
    const actions = el("div", "hero-actions");
    const divIdx = v.first_divergence ? findFrameIndexByEventId(frames, v.first_divergence.event_id) : -1;
    const vioIdx = v.first_violation ? findFrameIndexByEventId(frames, v.first_violation.event_id) : -1;

    const btnJumpVio = el("button", "btn btn-danger-outline");
    btnJumpVio.type = "button";
    btnJumpVio.disabled = vioIdx < 0;
    btnJumpVio.appendChild(rfIcon("vio", 14));
    btnJumpVio.appendChild(
      document.createTextNode(v.first_violation ? "Jump to violation (e" + asStr(v.first_violation.event_id) + ")" : "No violation")
    );
    btnJumpVio.addEventListener("click", function () {
      seekToFrame(vioIdx, { syncBay: true, scrollToStage: true });
    });
    actions.appendChild(btnJumpVio);

    const btnJumpDiv = el("button", "btn btn-amber-outline");
    btnJumpDiv.type = "button";
    btnJumpDiv.disabled = divIdx < 0;
    btnJumpDiv.appendChild(rfIcon("div", 14));
    btnJumpDiv.appendChild(
      document.createTextNode(v.first_divergence ? "Jump to divergence (e" + asStr(v.first_divergence.event_id) + ")" : "No divergence")
    );
    btnJumpDiv.addEventListener("click", function () {
      seekToFrame(divIdx, { syncBay: true, scrollToStage: true });
    });
    actions.appendChild(btnJumpDiv);

    if (ds && ds.views && hasOwn(ds.views, "original") && hasOwn(ds.views, "reduced")) {
      const otherKey = state.viewKey === "reduced" ? "original" : "reduced";
      const otherMeta = ds.views[otherKey].metadata;
      const otherCount = otherMeta
        ? (otherKey === "reduced" && otherMeta.reduced_event_count !== undefined
            ? otherMeta.reduced_event_count
            : otherMeta.original_event_count)
        : getFrames(ds.views[otherKey]).length;
      const btnSwitch = el(
        "button",
        "btn",
        otherKey === "original" ? "Inspect Original " + otherCount + "-event trace" : "Inspect Reduced " + otherCount + "-event trace"
      );
      btnSwitch.type = "button";
      btnSwitch.addEventListener("click", function () {
        switchView(otherKey);
      });
      actions.appendChild(btnSwitch);
    }

    const btnReg = el("button", "btn", "Regression test commands ↓");
    btnReg.type = "button";
    btnReg.addEventListener("click", function () {
      if (refs.cliSection) {
        refs.cliSection.scrollIntoView({ behavior: "auto", block: "start" });
      }
    });
    actions.appendChild(btnReg);
    section.appendChild(actions);

    // Calm 2-column executive summary (replaces boxy 4-card slab)
    const exec = el("div", "exec-summary");

    // Left: Root cause & first divergence narrative
    const colLeft = el("div", "exec-col");
    colLeft.appendChild(el("h3", "qa-label", "What happened"));
    let q1Text = "";
    if (frames.length === 0 && faultyV === "clean") {
      q1Text = "This trace contains zero events, so neither policy performed any state transition.";
    } else if (faultyV === "target_reproduced" && fk && fk.model === "dispatch") {
      const staleId = v.stale_release_event_id ? " (stale release event " + asStr(v.stale_release_event_id) + ")" : "";
      const inc = v.incumbent ? asStr(v.incumbent.actor) + " (res " + asStr(v.incumbent.reservation_id) + ")" : "the incumbent rover";
      const ch = v.challenger ? asStr(v.challenger.actor) + " (res " + asStr(v.challenger.reservation_id) + ")" : "a second rover";
      q1Text = "The faulty dispatcher compared only (actor, bay) when a delayed REDELIVER arrived" + staleId +
        ", clearing bay " + asStr(fk.bay) + " while " + inc + " still held its local claim. " +
        ch + " was then granted the same bay, causing conflicting_local_bay_claims.";
    } else if (faultyV === "target_reproduced" && fk && fk.model === "retry") {
      q1Text = "On RESTART, the faulty runtime restored checkpoint position but dropped last_cmd_id to null. " +
        "When duplicate command " + asStr(fk.command_id) + " arrived again for rover " + asStr(fk.actor) +
        ", the faulty runtime treated it as new and moved twice (duplicate_command_moved).";
    } else if (faultyV === "clean") {
      q1Text = "Both faulty and fixed policies satisfied every invariant across all " + asStr(m.original_event_count, String(frames.length)) + " events.";
    } else if (faultyV === "invalid_history") {
      let reason = "Event violated model legality rules checked by the independent observer.";
      for (let i = 0; i < frames.length; i += 1) {
        if (frames[i].faulty && frames[i].faulty.observer_reason) {
          reason = asStr(frames[i].faulty.observer_reason);
          break;
        }
      }
      q1Text = reason;
    } else {
      q1Text = "Faulty verdict: " + faultyV + ". Fixed verdict: " + fixedV + ".";
    }
    colLeft.appendChild(el("p", "qa-body", q1Text));

    if (v.first_divergence) {
      let diffText = "First divergence: event " + asStr(v.first_divergence.event_id) +
        " (tick " + asStr(v.first_divergence.tick) + ") — " + asStr(v.first_divergence.summary) + ".";
      if (v.first_violation) {
        diffText += " First violation: event " + asStr(v.first_violation.event_id) +
          " (" + asStr(fk ? fk.invariant : "violation") + ").";
      }
      const redViewDiv = ds && ds.views && ds.views.reduced && ds.views.reduced.verdict && ds.views.reduced.verdict.first_divergence;
      if (state.viewKey === "original" && redViewDiv && asStr(redViewDiv.event_id) !== asStr(v.first_divergence.event_id)) {
        diffText += " Note: noise diverged earlier at event " + asStr(v.first_divergence.event_id) +
          "; the failing sequence diverges at event " + asStr(redViewDiv.event_id) + ".";
      }
      colLeft.appendChild(el("p", "exec-diff-line", diffText));
    }
    exec.appendChild(colLeft);

    // Right: Minimal necessary events
    const colRight = el("div", "exec-col");
    colRight.appendChild(el("h3", "qa-label", "Necessary events"));
    if (red && Array.isArray(red.retained_event_ids) && red.retained_event_ids.length > 0) {
      colRight.appendChild(
        el(
          "p",
          "qa-body",
          red.one_minimal_verified
            ? "All " + red.retained_event_ids.length + " retained event IDs are individually necessary (1-minimal; global shortest not claimed)."
            : red.retained_event_ids.length + " events remain (not verified 1-minimal; outcome: " + asStr(red.outcome) + ")."
        )
      );
      const chipList = el("div", "event-chip-list");
      red.retained_event_ids.forEach(function (eid, i) {
        const idx = findFrameIndexByEventId(frames, eid);
        const chip = el("button", "event-chip", "#" + (i + 1) + " · " + asStr(eid));
        chip.type = "button";
        chip.disabled = idx < 0;
        chip.title = idx >= 0 ? "Jump to source event_id " + asStr(eid) : "Event not in current window";
        chip.addEventListener("click", function () {
          seekToFrame(idx, { syncBay: true, scrollToStage: true });
        });
        chipList.appendChild(chip);
      });
      colRight.appendChild(chipList);
    } else {
      colRight.appendChild(el("p", "qa-body", "No reduction record is attached. Run replayfold reduce to isolate necessary events."));
    }
    exec.appendChild(colRight);
    section.appendChild(exec);

    // Collapsible regression export snippet & provenance
    if (ds && ds.commands && ds.commands.export_test) {
      const regDet = el("details", "details-block");
      regDet.appendChild(el("summary", "", "Export as standalone regression test & full provenance"));
      const regInner = el("div", "details-inner");
      regInner.appendChild(
        el(
          "p",
          "qa-body",
          "Run replayfold export-test to emit a standalone trace.jsonl, manifest.json, and failing-vs-fixed Python check."
        )
      );
      const codePre = el("pre", "cmd-pre", ds.commands.export_test);
      codePre.style.marginTop = "8px";
      regInner.appendChild(codePre);
      regDet.appendChild(regInner);
      section.appendChild(regDet);
    }

    // Sampling / windowing disclosure
    const samp = m.sampling;
    if (samp && samp.windowed) {
      const notice = el("div", "notice");
      notice.setAttribute("role", "note");
      notice.appendChild(
        el(
          "span",
          "",
          "⚠ Windowed static view: showing " + frames.length + " of " + asStr(m.original_event_count) +
            " events (" + asStr(samp.omitted_count) + " omitted via strategy \"" + asStr(samp.strategy) +
            "\"). All decisive retained events, first divergence, first violation, and boundary frames are preserved. " +
            "Run replayfold compare locally for the full unwindowed JSON."
        )
      );
      section.appendChild(notice);
    }

    return section;
  }

  function buildControlsSection(report, reduction) {
    const frames = getFrames(report);
    const v = report.verdict || {};
    const section = el("section", "panel controls-panel");
    section.setAttribute("aria-label", "Timeline scrubber and playback controls");

    // Current event summary bar
    const curBar = el("div", "current-event-bar");
    curBar.setAttribute("role", "status");
    refs.currentEventBar = curBar;
    section.appendChild(curBar);

    // Transport buttons row
    const row = el("div", "transport-row");
    const btns = el("div", "transport-buttons");

    const btnStart = el("button", "btn btn-sm", "|◀ Start");
    btnStart.type = "button";
    btnStart.setAttribute("aria-label", "Jump to first frame");
    btnStart.disabled = frames.length === 0;
    btnStart.addEventListener("click", function () {
      seekToFrame(0);
    });
    btns.appendChild(btnStart);

    const btnPrev = el("button", "btn btn-sm", "◀ Back");
    btnPrev.type = "button";
    btnPrev.setAttribute("aria-label", "Step back one frame");
    btnPrev.addEventListener("click", function () {
      seekToFrame(state.frameIdx - 1);
    });
    refs.btnPrev = btnPrev;
    btns.appendChild(btnPrev);

    const btnPlay = el("button", "btn btn-primary btn-sm", "▶ Play");
    btnPlay.type = "button";
    btnPlay.setAttribute("aria-pressed", "false");
    btnPlay.addEventListener("click", function () {
      if (state.playing) {
        stopPlayback();
        announce("Playback paused.");
      } else {
        startPlayback();
      }
    });
    refs.btnPlay = btnPlay;
    btns.appendChild(btnPlay);

    const btnNext = el("button", "btn btn-sm", "Step ▶");
    btnNext.type = "button";
    btnNext.setAttribute("aria-label", "Step forward one frame");
    btnNext.addEventListener("click", function () {
      seekToFrame(state.frameIdx + 1);
    });
    refs.btnNext = btnNext;
    btns.appendChild(btnNext);

    const btnEnd = el("button", "btn btn-sm", "End ▶|");
    btnEnd.type = "button";
    btnEnd.setAttribute("aria-label", "Jump to last frame");
    btnEnd.disabled = frames.length === 0;
    btnEnd.addEventListener("click", function () {
      seekToFrame(frames.length - 1);
    });
    btns.appendChild(btnEnd);

    const btnReset = el("button", "btn btn-sm", "Reset");
    btnReset.type = "button";
    btnReset.setAttribute("aria-label", "Reset filters and jump back to default failure frame");
    btnReset.addEventListener("click", function () {
      stopPlayback();
      state.focusBay = getDefaultFocusBay(report);
      state.focusActor = "all";
      state.searchQuery = "";
      state.filterMode = "all";
      state.tablePage = 0;
      if (refs.searchInput) {
        refs.searchInput.value = "";
      }
      if (refs.actorFilter) {
        refs.actorFilter.value = "all";
      }
      updateFilterChipStates();
      seekToFrame(getDefaultFrameIndex(report), { announce: false });
      announce("Reset filters and returned to default focus frame.");
    });
    btns.appendChild(btnReset);
    row.appendChild(btns);

    // Speed & entity filter options
    const opts = el("div", "transport-options");
    const speedLabel = el("label", "field-inline");
    speedLabel.appendChild(el("span", "", "Speed"));
    const speedSel = el("select", "select-input");
    speedSel.setAttribute("aria-label", "Playback speed");
    [
      { v: "0.5", l: "0.5×" },
      { v: "1", l: "1×" },
      { v: "2", l: "2×" },
    ].forEach(function (opt) {
      const o = el("option", "", opt.l);
      o.value = opt.v;
      if (Number(opt.v) === state.speed) {
        o.selected = true;
      }
      speedSel.appendChild(o);
    });
    speedSel.addEventListener("change", function () {
      state.speed = Number(speedSel.value) || 1;
      if (state.playing) {
        startPlayback();
      }
    });
    speedLabel.appendChild(speedSel);
    opts.appendChild(speedLabel);

    const actors = report.entities && Array.isArray(report.entities.actors) ? report.entities.actors : [];
    if (actors.length > 1) {
      const actorLabel = el("label", "field-inline");
      actorLabel.appendChild(el("span", "", "Actor"));
      const actorSel = el("select", "select-input");
      actorSel.setAttribute("aria-label", "Filter event table by actor");
      const allOpt = el("option", "", "All (" + actors.length + ")");
      allOpt.value = "all";
      actorSel.appendChild(allOpt);
      actors.slice(0, 200).forEach(function (a) {
        const o = el("option", "", asStr(a));
        o.value = asStr(a);
        if (state.focusActor === asStr(a)) {
          o.selected = true;
        }
        actorSel.appendChild(o);
      });
      actorSel.addEventListener("change", function () {
        state.focusActor = actorSel.value;
        state.tablePage = 0;
        renderEventTable();
        announce(state.focusActor === "all" ? "Showing all actors." : "Filtered event table to actor " + state.focusActor + ".");
      });
      refs.actorFilter = actorSel;
      actorLabel.appendChild(actorSel);
      opts.appendChild(actorLabel);
    } else {
      refs.actorFilter = null;
    }

    row.appendChild(opts);
    section.appendChild(row);

    // Scrubber range + independent pins
    const scrub = el("div", "scrubber-block");
    const labelRow = el("div", "scrubber-label-row");
    const scrubLabel = el("label", "", "Frame timeline scrubber");
    scrubLabel.htmlFor = "timeline-scrubber";
    labelRow.appendChild(scrubLabel);
    const scrubMeta = el("span", "mono", "");
    refs.scrubMeta = scrubMeta;
    labelRow.appendChild(scrubMeta);
    scrub.appendChild(labelRow);

    const railWrap = el("div", "scrubber-rail-wrap");
    const slider = el("input", "scrubber-range");
    slider.id = "timeline-scrubber";
    slider.type = "range";
    slider.min = "0";
    slider.max = String(Math.max(0, frames.length - 1));
    slider.step = "1";
    slider.value = String(state.frameIdx);
    slider.disabled = frames.length <= 1;
    slider.addEventListener("input", function () {
      seekToFrame(Number(slider.value), { syncBay: true });
    });
    refs.scrubber = slider;
    railWrap.appendChild(slider);
    scrub.appendChild(railWrap);

    // Marker pin track
    const pinTrack = el("div", "pin-track");
    pinTrack.setAttribute("aria-label", "Timeline event pins");
    if (frames.length > 1) {
      const denom = frames.length - 1;
      const retainedSet = getRetainedSet(reduction);
      if (state.viewKey === "original") {
        frames.forEach(function (fr, idx) {
          if (retainedSet[asStr(fr.event_id)]) {
            const pct = (idx / denom) * 100;
            const pin = el("button", "pin-marker pin-ret");
            pin.type = "button";
            pin.style.left = pct.toFixed(3) + "%";
            pin.title = "Retained source event_id " + asStr(fr.event_id) + " (tick " + asStr(fr.tick) + ")";
            pin.setAttribute("aria-label", "Jump to retained event ID " + asStr(fr.event_id));
            pin.addEventListener("click", function () {
              seekToFrame(idx, { syncBay: true });
            });
            pinTrack.appendChild(pin);
          }
        });
      }
      if (v.first_divergence) {
        const dIdx = findFrameIndexByEventId(frames, v.first_divergence.event_id);
        if (dIdx >= 0) {
          const pct = (dIdx / denom) * 100;
          const pinD = el("button", "pin-marker pin-div", "≠");
          pinD.type = "button";
          pinD.style.left = pct.toFixed(3) + "%";
          pinD.title = "First divergence: event_id " + asStr(v.first_divergence.event_id) + " (tick " + asStr(v.first_divergence.tick) + ")";
          pinD.setAttribute("aria-label", "Jump to first divergence, event ID " + asStr(v.first_divergence.event_id));
          pinD.addEventListener("click", function () {
            seekToFrame(dIdx, { syncBay: true });
          });
          pinTrack.appendChild(pinD);
        }
      }
      if (v.first_violation) {
        const vIdx = findFrameIndexByEventId(frames, v.first_violation.event_id);
        if (vIdx >= 0) {
          const pct = (vIdx / denom) * 100;
          const pinV = el("button", "pin-marker pin-vio", "✗");
          pinV.type = "button";
          pinV.style.left = pct.toFixed(3) + "%";
          pinV.title = "First violation: event_id " + asStr(v.first_violation.event_id) + " (tick " + asStr(v.first_violation.tick) + ")";
          pinV.setAttribute("aria-label", "Jump to first violation, event ID " + asStr(v.first_violation.event_id));
          pinV.addEventListener("click", function () {
            seekToFrame(vIdx, { syncBay: true });
          });
          pinTrack.appendChild(pinV);
        }
      }
    }
    scrub.appendChild(pinTrack);
    section.appendChild(scrub);

    const hint = el("p", "shortcut-hint");
    const keys = [
      ["←", "back"],
      ["→", "step"],
      ["Home", "start"],
      ["End", "end"],
      ["D", "first divergence"],
      ["V", "first violation"],
      ["Space", "play/pause"],
    ];
    hint.appendChild(el("span", "", "Keyboard: "));
    keys.forEach(function (pair, i) {
      if (i > 0) {
        hint.appendChild(el("span", "", " · "));
      }
      hint.appendChild(el("kbd", "", pair[0]));
      hint.appendChild(el("span", "", " " + pair[1]));
    });
    section.appendChild(hint);

    return section;
  }

  function buildSchematicSection(report) {
    const section = el("section", "panel");
    section.setAttribute("aria-labelledby", "schematic-title");
    refs.schematicSection = section;

    const header = el("div", "panel-header");
    const left = el("div");
    const title = el("h2", "panel-title", "Side-by-Side Policy Comparison");
    title.id = "schematic-title";
    left.appendChild(title);
    left.appendChild(
      el(
        "p",
        "panel-subtitle",
        report.metadata && report.metadata.model === "dispatch"
          ? "Dispatcher ownership (central) and rover local claims (independent memory) shown separately. Schematic — no physical trajectories."
          : "Per-actor runtime memory and checkpoint snapshot compared lockstep. Schematic — no physical trajectories."
      )
    );
    header.appendChild(left);

    const rightControls = el("div", "bay-switcher-bar");
    rightControls.appendChild(makeBadge("Schematic — no physical trajectories", "badge"));
    if (report.metadata && report.metadata.model === "dispatch") {
      const bayWrap = el("label", "field-inline");
      bayWrap.appendChild(el("span", "", "Focus bay"));
      const baySel = el("select", "select-input");
      baySel.setAttribute("aria-label", "Select loading bay to inspect in schematic");
      refs.baySelect = baySel;
      baySel.addEventListener("change", function () {
        state.focusBay = baySel.value;
        renderSchematic();
        announce("Schematic focused on bay " + state.focusBay + ".");
      });
      bayWrap.appendChild(baySel);
      rightControls.appendChild(bayWrap);
    } else {
      refs.baySelect = null;
    }
    header.appendChild(rightControls);
    section.appendChild(header);

    // Symbol key / legend (flat hairline icons + non-color labels)
    const legend = el("div", "legend-bar");
    legend.setAttribute("aria-label", "State symbol key");
    [
      ["ok", "Clean / match", "legend-dot-ok"],
      ["div", "Diverged", "legend-dot-div"],
      ["vio", "Violated / conflict", "legend-dot-vio"],
      ["swap", "Redeliver in flight", "legend-dot-info"],
      ["retry", "Retry", "legend-dot-div"],
      ["inv", "Invalid event", "legend-dot-inv"],
      ["halt", "Halted", "legend-dot-halt"],
    ].forEach(function (tuple) {
      const item = el("span", "legend-item");
      const iconWrap = el("span", tuple[2]);
      iconWrap.appendChild(rfIcon(tuple[0], 13));
      item.appendChild(iconWrap);
      item.appendChild(document.createTextNode(tuple[1]));
      legend.appendChild(item);
    });
    section.appendChild(legend);

    // Full-width alert slot above compare-grid so Faulty & Fixed SVGs always align horizontally.
    const alertSlot = el("div", "");
    alertSlot.id = "schematic-alert-slot";
    refs.schematicAlertSlot = alertSlot;
    section.appendChild(alertSlot);

    // Side-by-side compare grid
    const grid = el("div", "compare-grid");
    refs.compareGrid = grid;
    section.appendChild(grid);

    // Expandable raw snapshot details
    const rawDet = el("details", "details-block");
    rawDet.appendChild(el("summary", "", "Inspect raw simulator snapshot JSON for current frame"));
    const rawInner = el("div", "details-inner");
    const rawGrid = el("div", "compare-grid");
    const fWrap = el("div");
    fWrap.appendChild(el("div", "qa-label", "Faulty policy snapshot"));
    const fPre = el("pre", "state-json-pre");
    refs.rawFaultyPre = fPre;
    fWrap.appendChild(fPre);
    const xWrap = el("div");
    xWrap.appendChild(el("div", "qa-label", "Fixed policy snapshot"));
    const xPre = el("pre", "state-json-pre");
    refs.rawFixedPre = xPre;
    xWrap.appendChild(xPre);
    rawGrid.appendChild(fWrap);
    rawGrid.appendChild(xWrap);
    rawInner.appendChild(rawGrid);
    rawDet.appendChild(rawInner);
    section.appendChild(rawDet);

    return section;
  }

  function renderDispatchSvg(policyName, frame, snap, focusBay) {
    const st = snap.state;
    const dispatcher = st && st.dispatcher && typeof st.dispatcher === "object" ? st.dispatcher : {};
    const localClaims = st && st.local_claims && typeof st.local_claims === "object" ? st.local_claims : {};
    const inFlight = st && st.in_flight_release && typeof st.in_flight_release === "object" ? st.in_flight_release : null;
    const dispOwner = focusBay && hasOwn(dispatcher, focusBay) ? dispatcher[focusBay] || null : null;
    const claimsList = focusBay && hasOwn(localClaims, focusBay) && Array.isArray(localClaims[focusBay]) ? localClaims[focusBay] : [];
    const hasConflict = claimsList.length >= 2;
    const isDivergedKey = Array.isArray(snap.state_diff_keys) && snap.state_diff_keys.indexOf("dispatcher." + focusBay) !== -1;
    const isClaimDiff = Array.isArray(snap.state_diff_keys) && snap.state_diff_keys.indexOf("local_claims." + focusBay) !== -1;

    const svg = svgEl("svg", {
      class: "schematic-svg",
      viewBox: "0 0 560 326",
      role: "img",
    });

    const titleText = policyName + " policy schematic for bay " + asStr(focusBay, "?") + " at event " + asStr(frame.event_id);
    const descParts = [
      "Dispatcher ownership of bay " + asStr(focusBay, "?") + ": " +
        (dispOwner ? asStr(dispOwner.actor) + " reservation " + asStr(dispOwner.reservation_id) : "FREE") + ".",
      "Local claims on bay " + asStr(focusBay, "?") + ": " +
        (claimsList.length > 0
          ? claimsList.map(function (c) { return asStr(c.actor) + " reservation " + asStr(c.reservation_id); }).join(", ")
          : "none") + ".",
    ];
    if (inFlight) {
      const isStaleMismatch =
        inFlight.matched_active_res_id !== null &&
        inFlight.matched_active_res_id !== undefined &&
        asStr(inFlight.matched_active_res_id) !== asStr(inFlight.reservation_id);
      descParts.push(
        "In-flight redeliver of release event " + asStr(inFlight.release_event_id) +
          " carrying " + (isStaleMismatch ? "stale " : "") + "reservation " + asStr(inFlight.reservation_id) +
          " against active reservation " + asStr(inFlight.matched_active_res_id, "none") +
          " (outcome: " + asStr(snap.outcome) + ")."
      );
    }
    svg.appendChild(svgEl("title", null, titleText));
    svg.appendChild(svgEl("desc", null, descParts.join(" ")));

    // Arrowhead marker defs (policy-unique id to avoid cross-SVG id collisions)
    const mkId = "arrow-" + policyName.toLowerCase();
    const defs = svgEl("defs");
    const marker = svgEl("marker", {
      id: mkId,
      viewBox: "0 0 10 10",
      refX: "8",
      refY: "5",
      markerWidth: "7",
      markerHeight: "7",
      orient: "auto-start-reverse",
    });
    marker.appendChild(svgEl("path", { d: "M 0 1 L 10 5 L 0 9 z", fill: policyName === "Faulty" ? "var(--svg-arrow-faulty)" : "var(--svg-arrow-fixed)" }));
    defs.appendChild(marker);
    svg.appendChild(defs);

    // ZONE 1: Dispatcher Ownership (central authority)
    svg.appendChild(svgEl("rect", {
      x: "12",
      y: "10",
      width: "536",
      height: "92",
      rx: "8",
      fill: isDivergedKey ? "var(--svg-div-tint)" : "var(--svg-zone-fill)",
      stroke: isDivergedKey ? "var(--svg-div-stroke)" : "var(--svg-zone-stroke)",
      "stroke-width": isDivergedKey ? "1.4" : "1",
      "stroke-dasharray": isDivergedKey ? "5 3" : "none",
    }));
    svg.appendChild(svgEl("text", {
      x: "26",
      y: "31",
      fill: "var(--svg-text-secondary)",
      "font-size": "10.5",
      "font-weight": "700",
      "letter-spacing": "0.05em",
    }, "DISPATCHER OWNERSHIP (CENTRAL AUTHORITY)"));
    if (isDivergedKey) {
      svg.appendChild(svgEl("text", {
        x: "534",
        y: "31",
        "text-anchor": "end",
        fill: "var(--svg-div-text)",
        "font-size": "10.5",
        "font-weight": "700",
      }, "≠ DIVERGED"));
    }

    // Focus Bay cell inside Dispatcher
    svg.appendChild(svgEl("rect", {
      x: "26",
      y: "42",
      width: "268",
      height: "48",
      rx: "6",
      fill: dispOwner ? (policyName === "Faulty" && hasConflict ? "var(--svg-vio-fill)" : "var(--svg-ok-fill)") : "var(--svg-halt-fill)",
      stroke: dispOwner ? (policyName === "Faulty" && hasConflict ? "var(--svg-vio-stroke)" : "var(--svg-ok-stroke)") : "var(--svg-halt-stroke)",
      "stroke-width": "1.2",
    }));
    svg.appendChild(svgEl("text", {
      x: "40",
      y: "62",
      fill: "var(--svg-muted)",
      "font-size": "11",
      "font-weight": "600",
    }, "Bay " + asStr(focusBay, "?")));
    svg.appendChild(svgEl("text", {
      class: "svg-mono",
      x: "40",
      y: "81",
      fill: dispOwner ? "var(--svg-text)" : "var(--svg-halt-text)",
      "font-size": "13.5",
      "font-weight": "700",
    }, dispOwner ? asStr(dispOwner.actor) + " · res " + asStr(dispOwner.reservation_id) : "FREE (unassigned)"));

    // Secondary bays count pill
    const occupiedBays = Object.keys(dispatcher).filter(function (b) { return dispatcher[b] !== null; });
    svg.appendChild(svgEl("rect", {
      x: "310",
      y: "42",
      width: "224",
      height: "48",
      rx: "6",
      fill: "var(--svg-node-subtle-fill)",
      stroke: "var(--svg-node-subtle-stroke)",
      "stroke-width": "1",
    }));
    svg.appendChild(svgEl("text", {
      x: "324",
      y: "62",
      fill: "var(--svg-muted)",
      "font-size": "11",
      "font-weight": "600",
    }, "Snapshot scope"));
    svg.appendChild(svgEl("text", {
      x: "324",
      y: "80",
      fill: "var(--svg-text)",
      "font-size": "12",
      "font-weight": "600",
    }, occupiedBays.length + " occupied bay" + (occupiedBays.length === 1 ? "" : "s") + " total"));

    // ZONE 2: Message In Flight
    svg.appendChild(svgEl("rect", {
      x: "12",
      y: "114",
      width: "536",
      height: "68",
      rx: "8",
      fill: inFlight ? "var(--svg-accent-fill)" : "var(--svg-node-subtle-fill)",
      stroke: inFlight ? "var(--svg-accent-stroke)" : "var(--svg-node-subtle-stroke)",
      "stroke-width": inFlight ? "1.3" : "1",
      "stroke-dasharray": inFlight ? "none" : "4 4",
    }));
    if (inFlight) {
      svg.appendChild(svgEl("path", {
        d: "M 92 178 C 92 152, 128 134, 152 106",
        fill: "none",
        stroke: policyName === "Faulty" ? "var(--svg-arrow-faulty)" : "var(--svg-arrow-fixed)",
        "stroke-width": "2",
        "stroke-dasharray": "5 3",
        "marker-end": "url(#" + mkId + ")",
      }));
      svg.appendChild(svgEl("text", {
        x: "162",
        y: "135",
        fill: "var(--svg-accent-text)",
        "font-size": "11.5",
        "font-weight": "700",
      }, "⇄ REDELIVER in flight · release event " + asStr(inFlight.release_event_id) +
        " (from " + asStr(inFlight.actor) + ", bay " + asStr(inFlight.bay) + ")"));
      const isStaleMismatch =
        inFlight.matched_active_res_id !== null &&
        inFlight.matched_active_res_id !== undefined &&
        asStr(inFlight.matched_active_res_id) !== asStr(inFlight.reservation_id);
      const outcomeStr = asStr(snap.outcome);
      let outcomeLine = "outcome: " + outcomeStr;
      if (outcomeStr === "redeliver_stale_cleared") {
        outcomeLine = "Faulty compares (actor, bay) only → CLEARED bay!";
      } else if (outcomeStr === "redeliver_stale_ignored") {
        outcomeLine = "Fixed compares (actor, bay, res_id) → IGNORED (mismatch)";
      } else if (outcomeStr === "redeliver_noop") {
        outcomeLine = "Bay free or held by another actor → NO-OP";
      } else if (outcomeStr === "redeliver_matched_cleared") {
        outcomeLine = "Matched active reservation → CLEARED";
      }
      svg.appendChild(svgEl("text", {
        class: "svg-mono",
        x: "162",
        y: "154",
        fill: "var(--svg-text)",
        "font-size": "11.5",
        "font-weight": "700",
      }, (isStaleMismatch ? "Stale res: " : "Release res: ") + asStr(inFlight.reservation_id) + "   vs   Active bay res: " + asStr(inFlight.matched_active_res_id, "none")));
      svg.appendChild(svgEl("text", {
        x: "162",
        y: "172",
        fill: outcomeStr === "redeliver_stale_cleared" ? "var(--svg-div-text)" : (policyName === "Fixed" ? "var(--svg-ok-text)" : "var(--svg-halt-text)"),
        "font-size": "11",
        "font-weight": "700",
      }, outcomeLine));
    } else {
      svg.appendChild(svgEl("text", {
        x: "280",
        y: "152",
        "text-anchor": "middle",
        fill: "var(--svg-muted)",
        "font-size": "12",
      }, "No delayed release message in flight at this event"));
    }

    // ZONE 3: Structural separator + Rover Local Claims (independent memory)
    svg.appendChild(svgEl("line", {
      x1: "12",
      y1: "194",
      x2: "548",
      y2: "194",
      stroke: "var(--svg-separator)",
      "stroke-width": "1",
      "stroke-dasharray": "3 3",
    }));
    svg.appendChild(svgEl("rect", {
      x: "12",
      y: "204",
      width: "536",
      height: "110",
      rx: "8",
      fill: hasConflict ? "var(--svg-vio-tint)" : (isClaimDiff ? "var(--svg-div-tint)" : "var(--svg-zone-fill)"),
      stroke: hasConflict ? "var(--svg-vio-stroke)" : (isClaimDiff ? "var(--svg-div-stroke)" : "var(--svg-zone-stroke)"),
      "stroke-width": hasConflict ? "1.4" : "1",
    }));
    svg.appendChild(svgEl("text", {
      x: "26",
      y: "225",
      fill: "var(--svg-text-secondary)",
      "font-size": "10.5",
      "font-weight": "700",
      "letter-spacing": "0.05em",
    }, "ROVER LOCAL CLAIMS (INDEPENDENT MEMORY)"));
    if (hasConflict) {
      svg.appendChild(svgEl("text", {
        x: "534",
        y: "225",
        "text-anchor": "end",
        fill: "var(--svg-vio-text)",
        "font-size": "10.5",
        "font-weight": "700",
      }, "CONFLICT: " + claimsList.length + " CLAIMS ON " + asStr(focusBay)));
    }

    // Build rover cards: show all claimants on focusBay, plus active actor if denied!
    const cards = [];
    claimsList.forEach(function (c) {
      cards.push({ actor: asStr(c.actor), res: asStr(c.reservation_id), kind: hasConflict ? "conflict" : "holds" });
    });
    if (frame.action === "REQUEST" && frame.payload && asStr(frame.payload.bay) === asStr(focusBay) && snap.outcome === "denied") {
      const exists = cards.some(function (c) { return c.actor === asStr(frame.actor); });
      if (!exists) {
        cards.push({ actor: asStr(frame.actor), res: asStr(frame.payload.reservation_id), kind: "denied" });
      }
    }
    if (cards.length === 0) {
      svg.appendChild(svgEl("text", {
        x: "280",
        y: "272",
        "text-anchor": "middle",
        fill: "var(--svg-muted)",
        "font-size": "12",
      }, "No rover holds a local claim on bay " + asStr(focusBay, "?")));
    } else {
      const maxVisible = Math.min(cards.length, 3);
      const gap = 14;
      const cardW = Math.floor((508 - gap * (maxVisible - 1)) / maxVisible);
      for (let i = 0; i < maxVisible; i += 1) {
        const c = cards[i];
        const cx = 26 + i * (cardW + gap);
        const cy = 238;
        const fill = c.kind === "conflict" ? "var(--svg-vio-card-fill)" : c.kind === "denied" ? "var(--svg-halt-fill)" : "var(--svg-ok-fill)";
        const stroke = c.kind === "conflict" ? "var(--svg-vio-stroke)" : c.kind === "denied" ? "var(--svg-halt-stroke)" : "var(--svg-ok-stroke)";
        const badgeText = c.kind === "conflict" ? "LOCAL CLAIM (CONFLICT)" : c.kind === "denied" ? "DENIED" : "LOCAL CLAIM";
        const badgeColor = c.kind === "conflict" ? "var(--svg-vio-text)" : c.kind === "denied" ? "var(--svg-halt-text)" : "var(--svg-ok-text)";

        svg.appendChild(svgEl("rect", {
          x: String(cx),
          y: String(cy),
          width: String(cardW),
          height: "62",
          rx: "6",
          fill: fill,
          stroke: stroke,
          "stroke-width": c.kind === "conflict" ? "1.6" : "1.2",
        }));
        svg.appendChild(svgEl("text", {
          x: String(cx + 12),
          y: String(cy + 20),
          fill: badgeColor,
          "font-size": "10",
          "font-weight": "700",
          "letter-spacing": "0.03em",
        }, badgeText));
        svg.appendChild(svgEl("text", {
          class: "svg-mono",
          x: String(cx + 12),
          y: String(cy + 40),
          fill: "var(--svg-text)",
          "font-size": "13.5",
          "font-weight": "700",
        }, "Rover " + c.actor));
        svg.appendChild(svgEl("text", {
          class: "svg-mono",
          x: String(cx + 12),
          y: String(cy + 55),
          fill: "var(--svg-text-secondary)",
          "font-size": "11",
        }, c.kind === "denied" ? "req res " + c.res + " (rejected)" : "bay " + asStr(focusBay) + " · res " + c.res));
      }
      if (cards.length > 3) {
        svg.appendChild(svgEl("text", {
          x: "534",
          y: "310",
          "text-anchor": "end",
          fill: "var(--svg-muted)",
          "font-size": "10.5",
        }, "+" + (cards.length - 3) + " more claim(s) listed below"));
      }
    }

    return svg;
  }

  function renderRetrySvg(policyName, frame, snap, report) {
    const st = snap.state;
    const actorsMap = st && st.actors && typeof st.actors === "object" ? st.actors : {};
    const targetActor = (report.verdict && report.verdict.failure_key && asStr(report.verdict.failure_key.actor)) ||
      asStr(frame.actor, "0");
    const frameActor = asStr(frame.actor, targetActor);
    const hasTarget = hasOwn(actorsMap, targetActor);
    const hasFrameActor = hasOwn(actorsMap, frameActor);
    const actorState = hasTarget ? actorsMap[targetActor] : (hasFrameActor ? actorsMap[frameActor] : null);
    const displayActor = hasTarget ? targetActor : frameActor;
    const isActorEvent = frameActor === displayActor;
    const isDroppedEvent = frame.fault === "drop";

    const posStr = actorState && actorState.position !== undefined ? asStr(actorState.position) : "0";
    const posNum = /^\d+$/.test(posStr) ? Math.min(parseInt(posStr, 10), 1000000) : 0;
    const lastCmd = actorState && actorState.last_cmd_id !== undefined && actorState.last_cmd_id !== null
      ? asStr(actorState.last_cmd_id)
      : null;
    const ckpt = actorState && actorState.checkpoint && typeof actorState.checkpoint === "object"
      ? actorState.checkpoint
      : null;

    const diffKeys = Array.isArray(snap.state_diff_keys) ? snap.state_diff_keys : [];
    const posDiff = diffKeys.indexOf("actors." + displayActor + ".position") !== -1;
    const cmdDiff = diffKeys.indexOf("actors." + displayActor + ".last_cmd_id") !== -1;
    const isDoubleMove = snap.observer_violation === "duplicate_command_moved";
    const isInterruptedSave = isActorEvent && frame.action === "SAVE" && frame.fault === "interrupted_write";
    const isActiveRestart = isActorEvent && frame.action === "RESTART" && !isDroppedEvent;

    const svg = svgEl("svg", {
      class: "schematic-svg",
      viewBox: "0 0 560 268",
      role: "img",
    });

    svg.appendChild(svgEl("title", null, policyName + " policy schematic for rover " + displayActor + " at event " + asStr(frame.event_id)));
    svg.appendChild(svgEl(
      "desc",
      null,
      "Rover " + displayActor + " logical position is " + posStr +
        ", last_cmd_id is " + (lastCmd === null ? "null" : lastCmd) +
        ", checkpoint is " + (ckpt ? "position " + asStr(ckpt.position) + " last_cmd_id " + asStr(ckpt.last_cmd_id, "null") : "none") + "."
    ));

    // Track header
    svg.appendChild(svgEl("text", {
      x: "16",
      y: "24",
      fill: "var(--svg-text-secondary)",
      "font-size": "10.5",
      "font-weight": "700",
      "letter-spacing": "0.05em",
    }, "ROVER " + displayActor + " · LOGICAL POSITION TRACK (NOT PHYSICAL DISTANCE)"));
    if (isDoubleMove) {
      svg.appendChild(svgEl("text", {
        x: "544",
        y: "24",
        "text-anchor": "end",
        fill: "var(--svg-vio-text)",
        "font-size": "10.5",
        "font-weight": "700",
      }, "DOUBLE MOVE VIOLATION"));
    }

    // Track cells (window centered cleanly around posNum if posNum > 4)
    const startCell = posNum <= 4 ? 0 : posNum - 2;
    const numCells = 5;
    const cellW = 92;
    const gap = 14;
    for (let i = 0; i < numCells; i += 1) {
      const cellVal = startCell + i;
      const cx = 18 + i * (cellW + gap);
      const isCurrent = cellVal === posNum;
      const fill = isCurrent ? (isDoubleMove ? "var(--svg-vio-card-fill)" : (posDiff ? "var(--svg-div-fill)" : "var(--svg-ok-fill)")) : "var(--svg-zone-fill)";
      const stroke = isCurrent ? (isDoubleMove ? "var(--svg-vio-stroke)" : (posDiff ? "var(--svg-div-stroke)" : "var(--svg-ok-stroke)")) : "var(--svg-zone-stroke)";

      svg.appendChild(svgEl("rect", {
        x: String(cx),
        y: "38",
        width: String(cellW),
        height: "56",
        rx: "6",
        fill: fill,
        stroke: stroke,
        "stroke-width": isCurrent ? "1.6" : "1",
      }));
      svg.appendChild(svgEl("text", {
        x: String(cx + cellW / 2),
        y: "58",
        "text-anchor": "middle",
        fill: "var(--svg-muted)",
        "font-size": "10.5",
        "font-weight": "600",
      }, "pos " + String(cellVal)));
      if (isCurrent) {
        svg.appendChild(svgEl("text", {
          class: "svg-mono",
          x: String(cx + cellW / 2),
          y: "81",
          "text-anchor": "middle",
          fill: isDoubleMove ? "var(--svg-vio-text)" : "var(--svg-text)",
          "font-size": "12.5",
          "font-weight": "700",
        }, isDoubleMove ? "✕ R" + displayActor : "● R" + displayActor));
      }
    }

    // Active runtime state box
    svg.appendChild(svgEl("rect", {
      x: "18",
      y: "120",
      width: "242",
      height: "122",
      rx: "8",
      fill: cmdDiff || posDiff ? (isDoubleMove ? "var(--svg-vio-tint)" : "var(--svg-div-tint)") : "var(--svg-zone-fill)",
      stroke: isDoubleMove ? "var(--svg-vio-stroke)" : (cmdDiff || posDiff ? "var(--svg-div-stroke)" : "var(--svg-zone-stroke)"),
      "stroke-width": cmdDiff || posDiff ? "1.4" : "1",
    }));
    svg.appendChild(svgEl("text", {
      x: "34",
      y: "144",
      fill: "var(--svg-text-secondary)",
      "font-size": "10.5",
      "font-weight": "700",
      "letter-spacing": "0.05em",
    }, "ACTIVE RUNTIME MEMORY"));

    svg.appendChild(svgEl("text", {
      x: "34",
      y: "174",
      fill: "var(--svg-muted)",
      "font-size": "12",
    }, "position:"));
    svg.appendChild(svgEl("text", {
      class: "svg-mono",
      x: "120",
      y: "174",
      fill: isDoubleMove ? "var(--svg-vio-text)" : "var(--svg-text)",
      "font-size": "14",
      "font-weight": "700",
    }, posStr + (isDoubleMove ? " (+1 dup)" : "")));

    svg.appendChild(svgEl("text", {
      x: "34",
      y: "204",
      fill: "var(--svg-muted)",
      "font-size": "12",
    }, "last_cmd_id:"));
    svg.appendChild(svgEl("text", {
      class: "svg-mono",
      x: "120",
      y: "204",
      fill: lastCmd === null && cmdDiff ? "var(--svg-div-text)" : "var(--svg-text)",
      "font-size": "14",
      "font-weight": "700",
    }, lastCmd === null ? "null" : lastCmd));

    svg.appendChild(svgEl("text", {
      x: "34",
      y: "227",
      fill: lastCmd === null && cmdDiff ? "var(--svg-div-text)" : (policyName === "Fixed" && isActiveRestart ? "var(--svg-ok-text)" : "var(--svg-muted)"),
      "font-size": "10.5",
      "font-weight": "700",
    }, lastCmd === null && cmdDiff
      ? (isActiveRestart ? "≠ DROPPED on restart!" : "≠ last_cmd_id is null (differs from fixed)")
      : (policyName === "Fixed" && isActiveRestart
          ? "RESTORED from checkpoint"
          : (isActorEvent ? "outcome: " + asStr(snap.outcome) : "unchanged (event for actor " + frameActor + ")"))));

    // Arrow between Runtime and Checkpoint on SAVE / RESTART
    const defs = svgEl("defs");
    const mkId = "retry-arr-" + policyName.toLowerCase();
    const marker = svgEl("marker", {
      id: mkId,
      viewBox: "0 0 10 10",
      refX: "8",
      refY: "5",
      markerWidth: "6",
      markerHeight: "6",
      orient: "auto-start-reverse",
    });
    marker.appendChild(svgEl("path", { d: "M 0 1 L 10 5 L 0 9 z", fill: isInterruptedSave ? "var(--svg-inv-stroke)" : "var(--svg-accent-stroke)" }));
    defs.appendChild(marker);
    svg.appendChild(defs);

    if (isActorEvent && frame.action === "SAVE" && !isDroppedEvent) {
      svg.appendChild(svgEl("line", {
        x1: "262",
        y1: "180",
        x2: "296",
        y2: "180",
        stroke: isInterruptedSave ? "var(--svg-inv-stroke)" : "var(--svg-accent-stroke)",
        "stroke-width": "1.8",
        "stroke-dasharray": isInterruptedSave ? "4 3" : "none",
        "marker-end": "url(#" + mkId + ")",
      }));
      svg.appendChild(svgEl("text", {
        x: "280",
        y: "170",
        "text-anchor": "middle",
        fill: isInterruptedSave ? "var(--svg-inv-text)" : "var(--svg-accent-text)",
        "font-size": "9.5",
        "font-weight": "700",
      }, isInterruptedSave ? "FAIL" : "SAVE"));
    } else if (isActiveRestart) {
      svg.appendChild(svgEl("line", {
        x1: "296",
        y1: "180",
        x2: "262",
        y2: "180",
        stroke: "var(--svg-accent-stroke)",
        "stroke-width": "1.8",
        "marker-end": "url(#" + mkId + ")",
      }));
      svg.appendChild(svgEl("text", {
        x: "280",
        y: "170",
        "text-anchor": "middle",
        fill: "var(--svg-accent-text)",
        "font-size": "9.5",
        "font-weight": "700",
      }, "LOAD"));
    }

    // Checkpoint box
    svg.appendChild(svgEl("rect", {
      x: "300",
      y: "120",
      width: "242",
      height: "122",
      rx: "8",
      fill: ckpt ? "var(--svg-ok-fill)" : "var(--svg-halt-fill)",
      stroke: ckpt ? "var(--svg-ok-stroke)" : "var(--svg-halt-stroke)",
      "stroke-width": "1.2",
      "stroke-dasharray": ckpt ? "none" : "5 3",
    }));
    svg.appendChild(svgEl("text", {
      x: "316",
      y: "144",
      fill: "var(--svg-text-secondary)",
      "font-size": "10.5",
      "font-weight": "700",
      "letter-spacing": "0.05em",
    }, "CHECKPOINT SNAPSHOT"));

    if (ckpt) {
      svg.appendChild(svgEl("text", { x: "316", y: "174", fill: "var(--svg-muted)", "font-size": "12" }, "position:"));
      svg.appendChild(svgEl("text", {
        class: "svg-mono",
        x: "404",
        y: "174",
        fill: "var(--svg-text)",
        "font-size": "14",
        "font-weight": "700",
      }, asStr(ckpt.position)));
      svg.appendChild(svgEl("text", { x: "316", y: "204", fill: "var(--svg-muted)", "font-size": "12" }, "last_cmd_id:"));
      svg.appendChild(svgEl("text", {
        class: "svg-mono",
        x: "404",
        y: "204",
        fill: "var(--svg-ok-text)",
        "font-size": "14",
        "font-weight": "700",
      }, asStr(ckpt.last_cmd_id, "null")));
      svg.appendChild(svgEl("text", {
        x: "316",
        y: "227",
        fill: isInterruptedSave ? "var(--svg-inv-text)" : "var(--svg-ok-text)",
        "font-size": "10.5",
        "font-weight": "600",
      }, isInterruptedSave ? "interrupted_write kept prior ckpt" : "Reusable checkpoint saved"));
    } else {
      svg.appendChild(svgEl("text", {
        x: "421",
        y: "184",
        "text-anchor": "middle",
        fill: "var(--svg-muted)",
        "font-size": "12",
        "font-weight": "600",
      }, "null (no checkpoint saved)"));
    }

    return svg;
  }

  function buildPolicyCard(policyName, policyClass, frame, snap, report, focusBay) {
    const card = el("article", "policy-card " + policyClass);
    const hdr = el("div", "policy-card-header");
    hdr.appendChild(el("h3", "policy-name", policyName + " Policy"));

    const stLabel = asStr(snap && snap.status, "unknown");
    let stBadgeClass = "badge badge-ok";
    let stGlyph = "✓";
    if (stLabel === "halted_after_violation") {
      stBadgeClass = snap && snap.observer_violation ? "badge badge-vio" : "badge badge-halt";
      stGlyph = snap && snap.observer_violation ? "✗" : "⊘";
    } else if (stLabel === "invalid_event") {
      stBadgeClass = "badge badge-inv";
      stGlyph = "⚠";
    } else if (stLabel === "resource_exhaustion") {
      stBadgeClass = "badge badge-halt";
      stGlyph = "⊘";
    } else if (snap && snap.observer_violation) {
      stBadgeClass = "badge badge-vio";
      stGlyph = "✗";
    } else if (frame.is_divergence && policyName === "Faulty") {
      stBadgeClass = "badge badge-div";
      stGlyph = "≠";
    }
    hdr.appendChild(makeBadge(stGlyph + " " + stLabel, stBadgeClass));
    card.appendChild(hdr);

    const metaBar = el("div", "policy-meta-bar");
    metaBar.appendChild(el("span", "", "Outcome: "));
    metaBar.appendChild(el("strong", "mono", asStr(snap && snap.outcome, "—")));
    if (snap && Array.isArray(snap.state_diff_keys) && snap.state_diff_keys.length > 0) {
      metaBar.appendChild(makeBadge("≠ diff: " + snap.state_diff_keys.join(", "), "badge badge-div"));
    }
    if (snap && snap.observer_violation) {
      metaBar.appendChild(makeBadge("✗ " + asStr(snap.observer_violation), "badge badge-vio"));
    }
    card.appendChild(metaBar);

    if (!snap || snap.state === null || snap.state === undefined) {
      const halted = el("div", "halted-box");
      halted.appendChild(el("strong", "", "⊘ No state emitted for this policy at event " + asStr(frame.event_id)));
      const msg = stLabel === "halted_after_violation"
        ? "Execution stopped after the earlier invariant violation. The viewer does not synthesize later states."
        : stLabel === "invalid_event"
          ? "Execution stopped on an invalid event violating model legality."
          : stLabel === "resource_exhaustion"
            ? "Execution stopped due to simulated resource/queue exhaustion."
            : "No snapshot data was recorded by the simulator for this frame.";
      halted.appendChild(el("p", "", msg));
      card.appendChild(halted);
      return card;
    }

    const stage = el("div", "svg-stage");
    const model = report.metadata && asStr(report.metadata.model);
    if (model === "dispatch") {
      stage.appendChild(renderDispatchSvg(policyName, frame, snap, focusBay));
      const allBays = Object.keys(snap.state.dispatcher || {});
      if (allBays.length > 1) {
        const sub = el("p", "panel-subtitle");
        sub.style.marginTop = "6px";
        sub.textContent = "Showing focus bay " + asStr(focusBay) + " of " + allBays.length + " tracked bays in snapshot.";
        stage.appendChild(sub);
      }
    } else if (model === "retry") {
      stage.appendChild(renderRetrySvg(policyName, frame, snap, report));
      const allActors = Object.keys(snap.state.actors || {});
      if (allActors.length > 1) {
        const sub = el("p", "panel-subtitle");
        sub.style.marginTop = "6px";
        sub.textContent = "Showing 1 focus rover of " + allActors.length + " actors in snapshot (expand raw JSON below to inspect all).";
        stage.appendChild(sub);
      }
    } else {
      stage.appendChild(el("pre", "state-json-pre", JSON.stringify(snap.state, null, 2)));
    }
    card.appendChild(stage);
    return card;
  }

  function renderSchematic() {
    const report = getActiveReport();
    const frames = getFrames(report);
    if (!refs.compareGrid) {
      return;
    }
    clearNode(refs.compareGrid);
    if (frames.length === 0) {
      const empty = el("div", "notice notice-neutral");
      empty.style.gridColumn = "1 / -1";
      const origCount = report.metadata && report.metadata.original_event_count ? report.metadata.original_event_count : 0;
      const fV = report.verdict ? asStr(report.verdict.faulty_verdict) : "clean";
      if (origCount > 0 && fV === "resource_exhaustion") {
        empty.textContent = "Resource exhaustion (" + origCount + " events in trace): replay halted before emitting frames (e.g., simulated queue limit exceeded).";
      } else if (origCount > 0) {
        empty.textContent = "No frames emitted (" + origCount + " events in trace; verdict: " + fV + ").";
      } else {
        empty.textContent = "Empty trace (0 events). No frames to render in schematic view.";
      }
      refs.compareGrid.appendChild(empty);
      if (refs.rawFaultyPre) {
        refs.rawFaultyPre.textContent = JSON.stringify((report.initial_state && report.initial_state.faulty) || {}, null, 2);
      }
      if (refs.rawFixedPre) {
        refs.rawFixedPre.textContent = JSON.stringify((report.initial_state && report.initial_state.fixed) || {}, null, 2);
      }
      return;
    }

    const frame = frames[state.frameIdx];
    const model = report.metadata && asStr(report.metadata.model);

    if (refs.schematicAlertSlot) {
      clearNode(refs.schematicAlertSlot);
      const alerts = [];
      [["Faulty", frame.faulty], ["Fixed", frame.fixed]].forEach(function (pair) {
        const pol = pair[0];
        const s = pair[1];
        if (!s) {
          return;
        }
        if (s.status === "invalid_event") {
          alerts.push({
            cls: "notice notice-neutral",
            text: "⚠ " + pol + " policy — Invalid event: " + asStr(s.observer_reason, asStr(s.outcome)),
          });
        } else if (s.observer_violation) {
          alerts.push({
            cls: "notice notice-error",
            text: "✗ " + pol + " policy — Invariant violated (" + asStr(s.observer_violation) + "): " + asStr(s.observer_reason),
          });
        } else if (s.observer_reason) {
          alerts.push({
            cls: "notice notice-amber",
            text: "≠ " + pol + " policy — Divergence diagnostic (not a two-rover violation): " + asStr(s.observer_reason),
          });
        }
      });
      alerts.forEach(function (a) {
        const box = el("div", a.cls, a.text);
        box.style.marginTop = "0";
        box.style.marginBottom = "12px";
        refs.schematicAlertSlot.appendChild(box);
      });
    }

    // Populate bay switcher dynamically from snapshot bays + entity bays
    if (model === "dispatch" && refs.baySelect) {
      const baySet = {};
      const allEntityBays = report.entities && Array.isArray(report.entities.bays) ? report.entities.bays : [];
      allEntityBays.forEach(function (b) { baySet[asStr(b)] = true; });
      [frame.faulty, frame.fixed].forEach(function (s) {
        if (s && s.state) {
          Object.keys(s.state.dispatcher || {}).forEach(function (b) { baySet[b] = true; });
          Object.keys(s.state.local_claims || {}).forEach(function (b) { baySet[b] = true; });
          if (s.state.in_flight_release && s.state.in_flight_release.bay) {
            baySet[asStr(s.state.in_flight_release.bay)] = true;
          }
        }
      });
      const bayList = Object.keys(baySet).sort();
      if (!state.focusBay || !hasOwn(baySet, state.focusBay)) {
        state.focusBay = getDefaultFocusBay(report) || bayList[0] || "X";
      }
      clearNode(refs.baySelect);
      bayList.forEach(function (b) {
        const o = el("option", "", b);
        o.value = b;
        if (b === state.focusBay) {
          o.selected = true;
        }
        refs.baySelect.appendChild(o);
      });
    }

    refs.compareGrid.appendChild(buildPolicyCard("Faulty", "policy-faulty", frame, frame.faulty, report, state.focusBay));
    refs.compareGrid.appendChild(buildPolicyCard("Fixed", "policy-fixed", frame, frame.fixed, report, state.focusBay));

    if (refs.rawFaultyPre) {
      refs.rawFaultyPre.textContent = JSON.stringify(frame.faulty, null, 2);
    }
    if (refs.rawFixedPre) {
      refs.rawFixedPre.textContent = JSON.stringify(frame.fixed, null, 2);
    }
  }

  function renderCurrentEventBar() {
    const report = getActiveReport();
    const frames = getFrames(report);
    if (!refs.currentEventBar) {
      return;
    }
    clearNode(refs.currentEventBar);
    if (frames.length === 0) {
      refs.currentEventBar.className = "current-event-bar";
      const origCount = report.metadata && report.metadata.original_event_count ? report.metadata.original_event_count : 0;
      const fV = report.verdict ? asStr(report.verdict.faulty_verdict) : "clean";
      if (origCount > 0 && fV === "resource_exhaustion") {
        refs.currentEventBar.appendChild(el("span", "", "Resource exhaustion (" + origCount + " events in trace) — halted before emitting frames."));
      } else if (origCount > 0) {
        refs.currentEventBar.appendChild(el("span", "", "No frames emitted (" + origCount + " events in trace; verdict: " + fV + ")."));
      } else {
        refs.currentEventBar.appendChild(el("span", "", "Empty trace — 0 events recorded."));
      }
      return;
    }
    const fr = frames[state.frameIdx];
    const bar = refs.currentEventBar;
    let mod = "";
    if (fr.is_violation) {
      mod = " is-vio";
    } else if (fr.faulty && fr.faulty.status === "invalid_event") {
      mod = " is-inv";
    } else if (fr.is_divergence) {
      mod = " is-div";
    }
    bar.className = "current-event-bar" + mod;

    const main = el("div", "current-event-main");
    main.appendChild(makeBadge("#" + getDisplayNumber(fr, state.frameIdx) + " · event_id " + asStr(fr.event_id), "badge badge-accent mono"));
    main.appendChild(el("span", "mono", "tick " + asStr(fr.tick) + (fr.emit_tick !== null && fr.emit_tick !== undefined ? " (emit " + asStr(fr.emit_tick) + ")" : "")));
    main.appendChild(el("strong", "mono", asStr(fr.actor) + " " + asStr(fr.action) + " " + formatPayloadSummary(fr)));

    if (fr.action === "REDELIVER") {
      main.appendChild(makeBadge("⇄ Redeliver", "badge badge-accent"));
    }
    if (fr.fault) {
      main.appendChild(makeBadge("⚠ fault=" + asStr(fr.fault), "badge badge-inv"));
    }
    if (isRetryEvent(fr)) {
      main.appendChild(makeBadge("↻ Retry", "badge badge-div"));
    }
    if (fr.is_violation) {
      main.appendChild(makeBadge("✗ Violation", "badge badge-vio"));
    } else if (fr.is_divergence) {
      main.appendChild(makeBadge("≠ Divergence", "badge badge-div"));
    }
    bar.appendChild(main);

    const outs = el("div", "current-event-outcomes");
    outs.appendChild(makeBadge("Faulty: " + asStr(fr.faulty && fr.faulty.outcome, "—"), fr.is_violation ? "badge badge-vio" : fr.is_divergence ? "badge badge-div" : "badge"));
    outs.appendChild(makeBadge("Fixed: " + asStr(fr.fixed && fr.fixed.outcome, "—"), "badge badge-ok"));
    bar.appendChild(outs);
  }

  function renderReductionChart(red, readoutEl) {
    const trials = Array.isArray(red.trials) ? red.trials : [];
    const width = 720;
    const height = 228;
    const padL = 52;
    const padR = 20;
    const padT = 18;
    const padB = 38;
    const plotW = width - padL - padR;
    const plotH = height - padT - padB;

    const svg = svgEl("svg", {
      class: "chart-svg",
      viewBox: "0 0 " + width + " " + height,
      role: "img",
    });
    svg.appendChild(svgEl("title", null, "Reduction progression chart across " + trials.length + " evaluated trials"));
    svg.appendChild(
      svgEl(
        "desc",
        null,
        "Original count " + asStr(red.original_count) + " reduced to " + asStr(red.reduced_count) +
          " using " + asStr(red.strategy) + " in " + asStr(red.evaluations_used) + " evaluations."
      )
    );

    if (trials.length === 0) {
      svg.appendChild(svgEl("text", {
        x: String(width / 2),
        y: String(height / 2),
        "text-anchor": "middle",
        fill: "var(--svg-muted)",
        "font-size": "13",
      }, "No trial entries recorded."));
      return svg;
    }

    let maxSize = Number(red.original_count) || 1;
    trials.forEach(function (t) {
      const s = Number(t.candidate_size) || 0;
      if (s > maxSize) {
        maxSize = s;
      }
    });
    if (maxSize < 1) {
      maxSize = 1;
    }

    function xFor(i) {
      if (trials.length <= 1) {
        return padL + plotW / 2;
      }
      return padL + (i / (trials.length - 1)) * plotW;
    }
    function yFor(size) {
      return padT + plotH - (size / maxSize) * plotH;
    }

    // Horizontal gridlines
    const ticks = [0, Math.round(maxSize * 0.25), Math.round(maxSize * 0.5), Math.round(maxSize * 0.75), maxSize];
    const seenTick = {};
    ticks.forEach(function (tv) {
      if (seenTick[tv]) {
        return;
      }
      seenTick[tv] = true;
      const y = yFor(tv);
      svg.appendChild(svgEl("line", { x1: String(padL), y1: String(y), x2: String(width - padR), y2: String(y), stroke: "var(--svg-grid)", "stroke-width": "1" }));
      svg.appendChild(svgEl("text", { class: "svg-mono", x: String(padL - 8), y: String(y + 4), "text-anchor": "end", fill: "var(--svg-muted)", "font-size": "10.5" }, String(tv)));
    });

    // Axes
    svg.appendChild(svgEl("line", { x1: String(padL), y1: String(padT), x2: String(padL), y2: String(padT + plotH), stroke: "var(--svg-axis)", "stroke-width": "1" }));
    svg.appendChild(svgEl("line", { x1: String(padL), y1: String(padT + plotH), x2: String(width - padR), y2: String(padT + plotH), stroke: "var(--svg-axis)", "stroke-width": "1" }));
    svg.appendChild(svgEl("text", { x: String(padL + plotW / 2), y: String(height - 8), "text-anchor": "middle", fill: "var(--svg-text-secondary)", "font-size": "10.5", "font-weight": "600" }, "Trial index (0 → " + (trials.length - 1) + ")"));
    svg.appendChild(svgEl("text", { x: "14", y: String(padT + plotH / 2), "text-anchor": "middle", fill: "var(--svg-text-secondary)", "font-size": "10.5", "font-weight": "600", transform: "rotate(-90 14 " + (padT + plotH / 2) + ")" }, "Event count"));

    // Separator for final_verify phase
    let finalVerifyStart = -1;
    for (let i = 0; i < trials.length; i += 1) {
      if (trials[i].phase === "final_verify") {
        finalVerifyStart = i;
        break;
      }
    }
    if (finalVerifyStart > 0) {
      const vx = xFor(finalVerifyStart) - 2;
      svg.appendChild(svgEl("line", { x1: String(vx), y1: String(padT), x2: String(vx), y2: String(padT + plotH), stroke: "var(--svg-inv-stroke)", "stroke-width": "1", "stroke-dasharray": "4 3" }));
      svg.appendChild(svgEl("text", { x: String(vx - 6), y: String(padT + 10), "text-anchor": "end", fill: "var(--svg-inv-text)", "font-size": "9.5", "font-weight": "700" }, "1-min verify →"));
    }

    // Accepted step line
    let curBest = Number(trials[0].candidate_size) || maxSize;
    let dPath = "M " + xFor(0).toFixed(1) + " " + yFor(curBest).toFixed(1);
    for (let i = 1; i < trials.length; i += 1) {
      const t = trials[i];
      const cx = xFor(i);
      if (t.accepted) {
        const nextSize = Number(t.candidate_size) || 0;
        dPath += " L " + cx.toFixed(1) + " " + yFor(curBest).toFixed(1);
        dPath += " L " + cx.toFixed(1) + " " + yFor(nextSize).toFixed(1);
        curBest = nextSize;
      }
    }
    dPath += " L " + xFor(trials.length - 1).toFixed(1) + " " + yFor(curBest).toFixed(1);
    svg.appendChild(svgEl("path", { d: dPath, fill: "none", stroke: "var(--svg-chart-curve)", "stroke-width": "2" }));

    // Trial points encoded by shape + color
    function showTrial(t) {
      const remInfo = Array.isArray(t.removed_event_ids) && t.removed_event_ids.length > 0
        ? "removed [" + t.removed_event_ids.join(", ") + "]"
        : (t.removed_count !== undefined ? "removed " + asStr(t.removed_count) + " events" : "removed —");
      readoutEl.textContent =
        "Trial #" + asStr(t.trial_index) + " · phase=" + asStr(t.phase) +
        " · size=" + asStr(t.candidate_size) + " · " + remInfo +
        " · status=" + asStr(t.status) + " · " + (t.accepted ? "ACCEPTED ✓" : "rejected");
    }

    trials.forEach(function (t, i) {
      const cx = xFor(i);
      const cy = yFor(Number(t.candidate_size) || 0);
      let marker;
      if (t.accepted) {
        marker = svgEl("circle", { cx: cx.toFixed(1), cy: cy.toFixed(1), r: "4", fill: "var(--svg-chart-curve)", stroke: "var(--svg-chart-point-stroke)", "stroke-width": "1" });
      } else if (t.status === "invalid_history") {
        const pts = cx.toFixed(1) + "," + (cy - 3.6).toFixed(1) + " " + (cx - 3.4).toFixed(1) + "," + (cy + 3).toFixed(1) + " " + (cx + 3.4).toFixed(1) + "," + (cy + 3).toFixed(1);
        marker = svgEl("polygon", { points: pts, fill: "var(--svg-inv-stroke)", opacity: "0.85" });
      } else if (t.status === "different_failure") {
        const pts = cx.toFixed(1) + "," + (cy - 3.8).toFixed(1) + " " + (cx + 3.8).toFixed(1) + "," + cy.toFixed(1) + " " + cx.toFixed(1) + "," + (cy + 3.8).toFixed(1) + " " + (cx - 3.8).toFixed(1) + "," + cy.toFixed(1);
        marker = svgEl("polygon", { points: pts, fill: "var(--svg-div-accent)", opacity: "0.92" });
      } else {
        marker = svgEl("rect", { x: (cx - 2.6).toFixed(1), y: (cy - 2.6).toFixed(1), width: "5.2", height: "5.2", fill: "var(--svg-chart-reject-fill)", stroke: "var(--svg-chart-reject-stroke)", "stroke-width": "1.1" });
      }
      marker.style.cursor = "pointer";
      marker.setAttribute("tabindex", i === 0 || t.accepted || i === trials.length - 1 ? "0" : "-1");
      marker.setAttribute("aria-label", "Trial " + asStr(t.trial_index) + " size " + asStr(t.candidate_size) + " " + asStr(t.status));
      marker.addEventListener("mouseenter", function () { showTrial(t); });
      marker.addEventListener("focus", function () { showTrial(t); });
      marker.addEventListener("click", function () {
        state.selectedTrialIdx = i;
        showTrial(t);
      });
      svg.appendChild(marker);
    });

    if (trials.length > 0) {
      showTrial(trials[trials.length - 1]);
    }
    return svg;
  }

  function buildReducerSection(report, reductionInfo) {
    const red = reductionInfo.record;
    const section = el("section", "panel");
    section.setAttribute("aria-labelledby", "reducer-title");

    const hdr = el("div", "panel-header");
    const left = el("div");
    const title = el("h2", "panel-title", "Trace Reduction & 1-Minimality Proof");
    title.id = "reducer-title";
    left.appendChild(title);
    left.appendChild(
      el(
        "p",
        "panel-subtitle",
        red
          ? "Measured strictly from verification.v1 trial log (" + asStr(red.strategy) + " strategy, " + asStr(reductionInfo.fromView) + " artifact)."
          : "No verification.v1 reduction record is attached to this single-trace report."
      )
    );
    hdr.appendChild(left);
    if (red) {
      hdr.appendChild(
        makeBadge(
          red.one_minimal_verified ? "✓ 1-minimal verified" : "⚠ " + asStr(red.outcome),
          red.one_minimal_verified ? "badge badge-ok" : "badge badge-div"
        )
      );
    }
    section.appendChild(hdr);

    if (!red) {
      section.appendChild(
        el(
          "div",
          "notice notice-neutral",
          "To attach reduction proof and single-deletion checks, run replayfold reduce <trace.jsonl> --strategy ddmin --out <short.jsonl> --verification-out <verif.json>."
        )
      );
      return section;
    }

    if (red.trials_truncated) {
      const trunc = el("div", "notice");
      trunc.style.marginTop = "0";
      trunc.style.marginBottom = "12px";
      trunc.textContent = "⚠ Trial log was truncated by the CLI or report cap. Summary counts remain authoritative; individual chart points reflect only retained trial records.";
      section.appendChild(trunc);
    }

    const trials = Array.isArray(red.trials) ? red.trials : [];
    let acceptedCount = 0;
    let rejectedCount = 0;
    trials.forEach(function (t) {
      if (t.accepted) {
        acceptedCount += 1;
      } else {
        rejectedCount += 1;
      }
    });

    const metrics = el("div", "metrics-strip");
    [
      ["Strategy", asStr(red.strategy)],
      ["Outcome", asStr(red.outcome)],
      ["Events", asStr(red.original_count) + " → " + asStr(red.reduced_count)],
      ["Evaluations", asStr(red.evaluations_used)],
      ["Accepted", String(acceptedCount)],
      ["Rejected", String(rejectedCount)],
      ["Invalid cand.", asStr(red.invalid_candidates)],
      ["Budget limit", red.budget_limit === null || red.budget_limit === undefined ? "None" : asStr(red.budget_limit)],
      ["Non-monotonic", red.non_monotonic_observed ? "Yes" : "No"],
      ["Cold replay", red.cold_replay_verified ? "✓ Verified" : "✗ No"],
    ].forEach(function (pair) {
      const c = el("div", "metric-card");
      c.appendChild(el("div", "metric-label", pair[0]));
      c.appendChild(el("div", "metric-value", pair[1]));
      metrics.appendChild(c);
    });
    section.appendChild(metrics);

    const grid = el("div", "reducer-grid");

    // Left: SVG chart + accessible table toggle
    const chartCol = el("div");
    const chartWrap = el("div", "chart-wrap");
    const readout = el("div", "chart-readout mono", "Hover or focus a point to inspect trial details.");
    chartWrap.appendChild(renderReductionChart(red, readout));

    const chartKey = el("div", "legend-bar");
    chartKey.style.marginTop = "8px";
    chartKey.style.marginBottom = "0";
    [
      "● Accepted (target_reproduced)",
      "□ Rejected (clean)",
      "▲ invalid_history",
      "◆ different_failure",
    ].forEach(function (lbl) {
      chartKey.appendChild(el("span", "legend-item", lbl));
    });
    chartWrap.appendChild(chartKey);
    chartWrap.appendChild(readout);
    chartCol.appendChild(chartWrap);

    if (trials.length > 0) {
      const det = el("details", "details-block");
      det.appendChild(el("summary", "", "View reduction trials as accessible table (" + trials.length + " trials)"));
      const inner = el("div", "details-inner");
      const tblWrap = el("div", "table-scroll");
      refs.trialTableWrap = tblWrap;
      inner.appendChild(tblWrap);
      const pager = el("div", "pager-bar");
      refs.trialPager = pager;
      inner.appendChild(pager);
      det.appendChild(inner);
      chartCol.appendChild(det);
      renderTrialTable(trials);
    }
    grid.appendChild(chartCol);

    // Right: Inspectable final single-deletion checks
    const delCol = el("div");
    delCol.appendChild(el("h3", "panel-title", "Final Single-Deletion Checks"));
    delCol.appendChild(
      el(
        "p",
        "panel-subtitle",
        "Removing any single retained event alone fails to reproduce the baseline failure key:"
      )
    );
    const list = el("div", "deletion-list");
    list.style.marginTop = "10px";
    refs.deletionList = list;
    delCol.appendChild(list);
    grid.appendChild(delCol);

    section.appendChild(grid);
    renderDeletionChecks(report, red);
    return section;
  }

  function renderTrialTable(trials) {
    if (!refs.trialTableWrap || !refs.trialPager) {
      return;
    }
    clearNode(refs.trialTableWrap);
    clearNode(refs.trialPager);

    const totalPages = Math.max(1, Math.ceil(trials.length / TRIAL_TABLE_PAGE_SIZE));
    state.trialPage = Math.max(0, Math.min(totalPages - 1, state.trialPage));
    const start = state.trialPage * TRIAL_TABLE_PAGE_SIZE;
    const end = Math.min(trials.length, start + TRIAL_TABLE_PAGE_SIZE);

    const tbl = el("table", "data-table");
    tbl.appendChild(el("caption", "", "Reduction trials " + (start + 1) + "–" + end + " of " + trials.length));
    const thead = el("thead");
    const htr = el("tr");
    ["Trial", "Phase", "Size", "Removed", "Status", "Accepted"].forEach(function (h) {
      const th = el("th", "", h);
      th.scope = "col";
      htr.appendChild(th);
    });
    thead.appendChild(htr);
    tbl.appendChild(thead);

    const tbody = el("tbody");
    for (let i = start; i < end; i += 1) {
      const t = trials[i];
      const tr = el("tr");
      if (t.status === "invalid_history") {
        tr.className = "row-inv";
      } else if (t.accepted) {
        tr.className = "row-ok";
      }
      tr.appendChild(el("td", "mono num", asStr(t.trial_index)));
      tr.appendChild(el("td", "mono", asStr(t.phase)));
      tr.appendChild(el("td", "mono num", asStr(t.candidate_size)));
      const remTxt = Array.isArray(t.removed_event_ids) && t.removed_event_ids.length > 0
        ? t.removed_event_ids.join(", ")
        : (t.removed_count !== undefined ? asStr(t.removed_count) + " events" : "—");
      tr.appendChild(el("td", "mono", remTxt));
      tr.appendChild(el("td", "mono", getVerdictGlyph(t.status) + " " + asStr(t.status)));
      tr.appendChild(el("td", "", t.accepted ? "✓ Yes" : "No"));
      tbody.appendChild(tr);
    }
    tbl.appendChild(tbody);
    refs.trialTableWrap.appendChild(tbl);

    refs.trialPager.appendChild(el("span", "num", "Showing " + (start + 1) + "–" + end + " of " + trials.length + " trials"));
    if (totalPages > 1) {
      const pBtns = el("div", "pager-buttons");
      const prev = el("button", "btn btn-sm", "← Prev");
      prev.type = "button";
      prev.dataset.pager = "trial-prev";
      prev.disabled = state.trialPage === 0;
      prev.addEventListener("click", function () {
        state.trialPage -= 1;
        renderTrialTable(trials);
        const target = refs.trialPager.querySelector('[data-pager="trial-prev"]:not([disabled])') ||
          refs.trialPager.querySelector('[data-pager="trial-next"]:not([disabled])');
        if (target) { target.focus(); }
      });
      const next = el("button", "btn btn-sm", "Next →");
      next.type = "button";
      next.dataset.pager = "trial-next";
      next.disabled = state.trialPage >= totalPages - 1;
      next.addEventListener("click", function () {
        state.trialPage += 1;
        renderTrialTable(trials);
        const target = refs.trialPager.querySelector('[data-pager="trial-next"]:not([disabled])') ||
          refs.trialPager.querySelector('[data-pager="trial-prev"]:not([disabled])');
        if (target) { target.focus(); }
      });
      pBtns.appendChild(prev);
      pBtns.appendChild(next);
      refs.trialPager.appendChild(pBtns);
    }
  }

  function renderDeletionChecks(report, red) {
    if (!refs.deletionList) {
      return;
    }
    clearNode(refs.deletionList);
    const checks = Array.isArray(red.single_deletion_checks) ? red.single_deletion_checks : [];
    const frames = getFrames(report);
    const redIndexMap = getReducedDisplayIndexMap(red);

    if (checks.length === 0) {
      refs.deletionList.appendChild(el("p", "panel-subtitle", "No single-deletion checks recorded."));
      return;
    }

    checks.forEach(function (chk) {
      const eid = asStr(chk.retained_event_id);
      const isSel = state.selectedDeletionId === eid;
      const card = el("div", "deletion-card" + (isSel ? " is-selected" : ""));
      const top = el("div", "deletion-card-top");

      const frameIdx = findFrameIndexByEventId(frames, eid);
      const fr = frameIdx >= 0 ? frames[frameIdx] : null;
      const redNum = redIndexMap[eid] ? "#" + redIndexMap[eid] + " · " : "";
      const summary = fr ? " — " + asStr(fr.actor) + " " + asStr(fr.action) + " " + formatPayloadSummary(fr) : "";
      top.appendChild(el("span", "deletion-event-title", redNum + "event_id " + eid + summary));

      const st = asStr(chk.removal_status);
      top.appendChild(makeBadge("Delete → " + getVerdictGlyph(st) + " " + st, getVerdictBadgeClass(st)));
      card.appendChild(top);

      let reason = asStr(chk.removal_reason);
      if (!reason) {
        if (st === "clean") {
          reason = "Valid history, but deleting this event alone stops the target failure from reproducing (clean outcome).";
        } else if (st === "different_failure") {
          reason = "Deleting this event produces a different failure key, so it is rejected by the reduction gate.";
        } else if (st === "invalid_history") {
          reason = "Deleting this event breaks model legality rules checked by the independent observer.";
        } else {
          reason = "Deleting this event did not reproduce the baseline target failure key.";
        }
      }
      card.appendChild(el("p", "deletion-reason", reason));

      const actions = el("div", "deletion-actions");
      const btnInspect = el("button", "btn btn-sm", isSel ? "Selected" : "Explain");
      btnInspect.type = "button";
      btnInspect.dataset.explainEid = eid;
      btnInspect.setAttribute("aria-pressed", isSel ? "true" : "false");
      btnInspect.addEventListener("click", function () {
        state.selectedDeletionId = eid;
        renderDeletionChecks(report, red);
        const buttons = refs.deletionList.querySelectorAll("button[data-explain-eid]");
        for (let i = 0; i < buttons.length; i += 1) {
          if (buttons[i].dataset.explainEid === eid) {
            buttons[i].focus();
            break;
          }
        }
        announce("Single-deletion check for event ID " + eid + ": " + st + ". " + reason);
      });
      actions.appendChild(btnInspect);

      const btnJump = el("button", "btn btn-sm", frameIdx >= 0 ? "Jump to event " + eid : "Not in window");
      btnJump.type = "button";
      btnJump.disabled = frameIdx < 0;
      btnJump.addEventListener("click", function () {
        state.selectedDeletionId = eid;
        seekToFrame(frameIdx, { syncBay: true, scrollToStage: true });
      });
      actions.appendChild(btnJump);

      card.appendChild(actions);
      refs.deletionList.appendChild(card);
    });
  }

  function buildEventTableSection(report) {
    const section = el("section", "panel");
    section.setAttribute("aria-labelledby", "events-title");

    const hdr = el("div", "panel-header");
    const left = el("div");
    const title = el("h2", "panel-title", "Event Timeline Table");
    title.id = "events-title";
    left.appendChild(title);
    left.appendChild(el("p", "panel-subtitle", "Source event_id is immutable and distinct from display index (#). Select any row to inspect that snapshot."));
    hdr.appendChild(left);
    section.appendChild(hdr);

    const toolbar = el("div", "table-toolbar");
    const searchLabel = el("label", "sr-only", "Search events");
    searchLabel.htmlFor = "event-search";
    toolbar.appendChild(searchLabel);

    const search = el("input", "text-input");
    search.id = "event-search";
    search.type = "search";
    search.placeholder = "Search ID, actor, bay, action, outcome…";
    search.value = state.searchQuery;
    search.addEventListener("input", function () {
      state.searchQuery = search.value;
      state.tablePage = 0;
      renderEventTable();
    });
    refs.searchInput = search;
    toolbar.appendChild(search);

    const chips = el("div", "filter-chips");
    chips.setAttribute("role", "group");
    chips.setAttribute("aria-label", "Filter event rows");
    refs.filterChipButtons = [];
    [
      { id: "all", label: "All" },
      { id: "key", label: "Key events" },
      { id: "div", label: "≠ Divergences" },
      { id: "vio", label: "✗ Violations" },
      { id: "fault", label: "⚠ Faults" },
    ].forEach(function (f) {
      const btn = el("button", "chip-btn", f.label);
      btn.type = "button";
      btn.dataset.filterId = f.id;
      btn.setAttribute("aria-pressed", state.filterMode === f.id ? "true" : "false");
      btn.addEventListener("click", function () {
        state.filterMode = f.id;
        state.tablePage = 0;
        updateFilterChipStates();
        renderEventTable();
      });
      refs.filterChipButtons.push(btn);
      chips.appendChild(btn);
    });
    toolbar.appendChild(chips);
    section.appendChild(toolbar);

    const scroll = el("div", "table-scroll");
    const tbl = el("table", "data-table");
    const caption = el("caption", "", "");
    refs.tableCaption = caption;
    tbl.appendChild(caption);

    const thead = el("thead");
    const htr = el("tr");
    ["#", "event_id", "tick", "actor", "action", "payload / causal_ref", "fault", "Faulty", "Fixed"].forEach(function (h) {
      const th = el("th", "", h);
      th.scope = "col";
      htr.appendChild(th);
    });
    thead.appendChild(htr);
    tbl.appendChild(thead);

    const tbody = el("tbody");
    refs.tableBody = tbody;
    tbl.appendChild(tbody);
    scroll.appendChild(tbl);
    section.appendChild(scroll);

    const pager = el("div", "pager-bar");
    refs.tablePager = pager;
    section.appendChild(pager);

    return section;
  }

  function updateFilterChipStates() {
    if (!refs.filterChipButtons) {
      return;
    }
    refs.filterChipButtons.forEach(function (btn) {
      btn.setAttribute("aria-pressed", btn.dataset.filterId === state.filterMode ? "true" : "false");
    });
  }

  function getFilteredFrames(report, reduction) {
    const frames = getFrames(report);
    const retainedSet = getRetainedSet(reduction);
    const q = state.searchQuery.trim().toLowerCase();
    const out = [];
    for (let i = 0; i < frames.length; i += 1) {
      const fr = frames[i];
      if (state.focusActor !== "all" && asStr(fr.actor) !== state.focusActor) {
        continue;
      }
      if (state.filterMode === "div" && !fr.is_divergence) {
        continue;
      }
      if (state.filterMode === "vio" && !fr.is_violation) {
        continue;
      }
      if (state.filterMode === "fault" && !fr.fault) {
        continue;
      }
      if (state.filterMode === "key") {
        const isRet = Boolean(retainedSet[asStr(fr.event_id)]);
        const isInv = fr.faulty && fr.faulty.status === "invalid_event";
        if (!fr.is_divergence && !fr.is_violation && !fr.fault && !isRet && !isInv) {
          continue;
        }
      }
      if (q) {
        const hay = [
          asStr(fr.event_id),
          asStr(fr.tick),
          asStr(fr.actor),
          asStr(fr.action),
          formatPayloadSummary(fr),
          asStr(fr.fault),
          asStr(fr.faulty && fr.faulty.outcome),
          asStr(fr.faulty && fr.faulty.status),
          asStr(fr.fixed && fr.fixed.outcome),
        ].join(" ").toLowerCase();
        if (hay.indexOf(q) === -1) {
          continue;
        }
      }
      out.push({ fr: fr, idx: i });
    }
    return out;
  }

  function renderEventTable() {
    const report = getActiveReport();
    const reduction = getActiveReduction().record;
    if (!refs.tableBody || !refs.tableCaption || !refs.tablePager) {
      return;
    }
    clearNode(refs.tableBody);
    clearNode(refs.tablePager);

    const filtered = getFilteredFrames(report, reduction);
    const totalFrames = getFrames(report).length;
    const redIndexMap = getReducedDisplayIndexMap(reduction);

    if (filtered.length === 0) {
      const origCount = report.metadata && report.metadata.original_event_count ? report.metadata.original_event_count : 0;
      const fV = report.verdict ? asStr(report.verdict.faulty_verdict) : "clean";
      if (totalFrames === 0 && origCount > 0 && fV === "resource_exhaustion") {
        refs.tableCaption.textContent = "Resource exhaustion (" + origCount + " events in trace; no frames emitted).";
      } else if (totalFrames === 0 && origCount > 0) {
        refs.tableCaption.textContent = "No frames emitted (" + origCount + " events in trace; verdict: " + fV + ").";
      } else {
        refs.tableCaption.textContent = totalFrames === 0 ? "Empty trace (0 events)." : "0 matching events (of " + totalFrames + " loaded frames).";
      }
      const tr = el("tr");
      const msg = totalFrames === 0
        ? (origCount > 0 && fV === "resource_exhaustion"
          ? "Replay halted on resource limit before emitting frames."
          : (origCount > 0 ? "No frames emitted for this trace (verdict: " + fV + ")." : "No events in this trace."))
        : "No events match the active search or filter.";
      const td = el("td", "", msg);
      td.colSpan = 9;
      tr.appendChild(td);
      refs.tableBody.appendChild(tr);
      return;
    }

    const totalPages = Math.max(1, Math.ceil(filtered.length / TABLE_PAGE_SIZE));
    state.tablePage = Math.max(0, Math.min(totalPages - 1, state.tablePage));
    const start = state.tablePage * TABLE_PAGE_SIZE;
    const end = Math.min(filtered.length, start + TABLE_PAGE_SIZE);

    const windowedLabel = filtered.length > TABLE_PAGE_SIZE ? " (windowed)" : "";
    refs.tableCaption.textContent =
      "Showing rows " + (start + 1) + "–" + end + " of " + filtered.length + " matching events" + windowedLabel +
      (totalFrames !== filtered.length ? " (from " + totalFrames + " loaded frames)" : "");

    for (let p = start; p < end; p += 1) {
      const entry = filtered[p];
      const fr = entry.fr;
      const idx = entry.idx;
      const tr = el("tr");
      if (fr.is_violation) {
        tr.className = "row-vio";
      } else if (fr.faulty && fr.faulty.status === "invalid_event") {
        tr.className = "row-inv";
      } else if (fr.is_divergence) {
        tr.className = "row-div";
      }
      if (idx === state.frameIdx) {
        tr.classList.add("row-selected");
        tr.setAttribute("aria-current", "true");
      }

      tr.addEventListener("click", function () {
        seekToFrame(idx, { syncBay: true });
      });

      const tdIdx = el("td", "mono num");
      const jumpBtn = el("button", "row-jump-btn", "#" + getDisplayNumber(fr, idx));
      jumpBtn.type = "button";
      jumpBtn.setAttribute("aria-label", "Inspect frame " + getDisplayNumber(fr, idx) + ", event ID " + asStr(fr.event_id));
      jumpBtn.addEventListener("click", function (ev) {
        ev.stopPropagation();
        seekToFrame(idx, { syncBay: true });
      });
      tdIdx.appendChild(jumpBtn);
      if (state.viewKey === "original" && redIndexMap[asStr(fr.event_id)]) {
        tdIdx.appendChild(el("span", "sub-line mono", "red #" + redIndexMap[asStr(fr.event_id)]));
      }
      tr.appendChild(tdIdx);

      tr.appendChild(el("td", "mono num", asStr(fr.event_id)));

      const tdTick = el("td", "mono num", asStr(fr.tick));
      if (fr.emit_tick !== null && fr.emit_tick !== undefined && asStr(fr.emit_tick) !== asStr(fr.tick)) {
        tdTick.appendChild(el("span", "sub-line", "emit " + asStr(fr.emit_tick)));
      }
      tr.appendChild(tdTick);

      tr.appendChild(el("td", "mono", asStr(fr.actor)));
      tr.appendChild(el("td", "mono", (fr.action === "REDELIVER" ? "⇄ " : "") + asStr(fr.action)));
      tr.appendChild(el("td", "mono", formatPayloadSummary(fr)));
      tr.appendChild(el("td", "mono", fr.fault ? "⚠ " + asStr(fr.fault) : "—"));

      const fCell = el("td");
      const fStatus = asStr(fr.faulty && fr.faulty.status);
      const fGlyph = fr.is_violation ? "✗ " : fStatus === "invalid_event" ? "⚠ " : fr.is_divergence ? "≠ " : fStatus === "halted_after_violation" ? "⊘ " : "";
      fCell.appendChild(el("span", "mono", fGlyph + asStr(fr.faulty && fr.faulty.outcome, "—")));
      if (fStatus && fStatus !== "running") {
        fCell.appendChild(el("span", "sub-line", fStatus));
      }
      tr.appendChild(fCell);

      const xCell = el("td");
      const xStatus = asStr(fr.fixed && fr.fixed.status);
      const xGlyph = xStatus === "clean_end" ? "✓ " : xStatus === "invalid_event" ? "⚠ " : xStatus === "halted_after_violation" ? "⊘ " : "";
      xCell.appendChild(el("span", "mono", xGlyph + asStr(fr.fixed && fr.fixed.outcome, "—")));
      if (xStatus && xStatus !== "running") {
        xCell.appendChild(el("span", "sub-line", xStatus));
      }
      tr.appendChild(xCell);

      refs.tableBody.appendChild(tr);
    }

    refs.tablePager.appendChild(
      el("span", "num", "Rows " + (start + 1) + "–" + end + " of " + filtered.length + (totalPages > 1 ? " · Page " + (state.tablePage + 1) + " of " + totalPages : ""))
    );
    const pBtns = el("div", "pager-buttons");
    const jumpCur = el("button", "btn btn-sm", "Locate current frame");
    jumpCur.type = "button";
    jumpCur.addEventListener("click", function () {
      let pos = -1;
      for (let i = 0; i < filtered.length; i += 1) {
        if (filtered[i].idx === state.frameIdx) {
          pos = i;
          break;
        }
      }
      if (pos >= 0) {
        state.tablePage = Math.floor(pos / TABLE_PAGE_SIZE);
        renderEventTable();
        announce("Jumped table to page " + (state.tablePage + 1) + ".");
      } else {
        announce("Current frame is hidden by active search or filter.");
      }
    });
    pBtns.appendChild(jumpCur);

    if (totalPages > 1) {
      const prev = el("button", "btn btn-sm", "← Prev");
      prev.type = "button";
      prev.dataset.pager = "table-prev";
      prev.disabled = state.tablePage === 0;
      prev.addEventListener("click", function () {
        state.tablePage -= 1;
        renderEventTable();
        const target = refs.tablePager.querySelector('[data-pager="table-prev"]:not([disabled])') ||
          refs.tablePager.querySelector('[data-pager="table-next"]:not([disabled])');
        if (target) { target.focus(); }
      });
      const next = el("button", "btn btn-sm", "Next →");
      next.type = "button";
      next.dataset.pager = "table-next";
      next.disabled = state.tablePage >= totalPages - 1;
      next.addEventListener("click", function () {
        state.tablePage += 1;
        renderEventTable();
        const target = refs.tablePager.querySelector('[data-pager="table-next"]:not([disabled])') ||
          refs.tablePager.querySelector('[data-pager="table-prev"]:not([disabled])');
        if (target) { target.focus(); }
      });
      pBtns.appendChild(prev);
      pBtns.appendChild(next);
    }
    refs.tablePager.appendChild(pBtns);
  }

  function copyText(text, btn) {
    function done(ok) {
      const orig = btn.dataset.origLabel || "Copy";
      btn.textContent = ok ? "✓ Copied" : "Copy failed";
      announce(ok ? "Command copied to clipboard." : "Could not copy command automatically; select text manually.");
      window.setTimeout(function () {
        btn.textContent = orig;
      }, 1400);
    }
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(function () {
        done(true);
      }, function () {
        fallbackCopy(text, done);
      });
    } else {
      fallbackCopy(text, done);
    }
  }

  function fallbackCopy(text, cb) {
    try {
      const ta = el("textarea");
      ta.value = text;
      ta.setAttribute("readonly", "");
      ta.style.position = "fixed";
      ta.style.left = "-9999px";
      document.body.appendChild(ta);
      ta.select();
      const ok = document.execCommand("copy");
      document.body.removeChild(ta);
      cb(ok);
    } catch (_err) {
      cb(false);
    }
  }

  function buildCliSection(report, ds) {
    const section = el("section", "panel");
    section.setAttribute("aria-labelledby", "cli-title");
    refs.cliSection = section;

    const hdr = el("div", "panel-header");
    const left = el("div");
    const title = el("h2", "panel-title", "Reproducible CLI Commands");
    title.id = "cli-title";
    left.appendChild(title);
    left.appendChild(el("p", "panel-subtitle", "Exact commands to regenerate, replay, reduce, compare, export regression tests, and rebuild this offline viewer. (Use replayfold.exe on Windows.)"));
    hdr.appendChild(left);
    section.appendChild(hdr);

    const model = report.metadata && asStr(report.metadata.model, "dispatch");
    const seed = report.metadata && asStr(report.metadata.seed, "17");
    const count = report.metadata && asStr(report.metadata.original_event_count, "512");
    const cmds = (ds && ds.commands) || {
      generate: "replayfold generate --case " + model + " --seed " + seed + " --events " + count + " --out trace.jsonl",
      replay_faulty: "replayfold replay trace.jsonl --policy faulty",
      replay_fixed: "replayfold replay short.jsonl --policy fixed",
      reduce: "replayfold reduce trace.jsonl --strategy ddmin --out short.jsonl --verification-out verification.json",
      compare: "replayfold compare short.jsonl --out comparison.json",
      export_test: "replayfold export-test short.jsonl --out regression_bundle",
      rebuild_report: "python3 tools/report.py --cli build/linux-gcc-debug/replayfold --out docs/index.html",
    };

    const grid = el("div", "cmd-list");
    [
      ["1. Generate synthetic trace", cmds.generate],
      ["2. Replay faulty policy (expect exit 10)", cmds.replay_faulty],
      ["3. Reduce with ddmin & verification proof", cmds.reduce],
      ["4. Replay reduced trace with fixed policy (expect exit 0)", cmds.replay_fixed],
      ["5. Generate comparison JSON (report.v1)", cmds.compare],
      ["6. Export standalone regression test bundle", cmds.export_test],
      ["7. Rebuild offline HTML report", cmds.rebuild_report],
    ].forEach(function (pair) {
      if (!pair[1]) {
        return;
      }
      const card = el("div", "cmd-card");
      const chdr = el("div", "cmd-header");
      chdr.appendChild(el("span", "cmd-label", pair[0]));
      const btn = el("button", "btn btn-sm", "Copy");
      btn.type = "button";
      btn.dataset.origLabel = "Copy";
      btn.setAttribute("aria-label", "Copy command: " + pair[0]);
      btn.addEventListener("click", function () {
        copyText(pair[1], btn);
      });
      chdr.appendChild(btn);
      card.appendChild(chdr);
      card.appendChild(el("pre", "cmd-pre", pair[1]));
      grid.appendChild(card);
    });
    section.appendChild(grid);
    return section;
  }

  function renderDynamicFrame(opts) {
    const report = getActiveReport();
    const frames = getFrames(report);
    const options = opts || {};

    const origCountZero = report.metadata && report.metadata.original_event_count ? report.metadata.original_event_count : 0;
    const fVerdictZero = report.verdict ? asStr(report.verdict.faulty_verdict) : "clean";
    if (refs.heroTick) {
      if (frames.length === 0) {
        if (origCountZero > 0 && fVerdictZero === "resource_exhaustion") {
          refs.heroTick.textContent = "halted (" + origCountZero + " events · resource_exhaustion)";
        } else if (origCountZero > 0) {
          refs.heroTick.textContent = "no frames (" + origCountZero + " events · " + fVerdictZero + ")";
        } else {
          refs.heroTick.textContent = "empty (0 events)";
        }
      } else {
        const fr = frames[state.frameIdx];
        refs.heroTick.textContent = "#" + getDisplayNumber(fr, state.frameIdx) + " · event_id " + asStr(fr.event_id) + " · tick " + asStr(fr.tick);
      }
    }
    if (refs.btnPrev) {
      refs.btnPrev.disabled = frames.length === 0 || state.frameIdx <= 0;
    }
    if (refs.btnNext) {
      refs.btnNext.disabled = frames.length === 0 || state.frameIdx >= frames.length - 1;
    }
    updatePlayButton();

    if (refs.scrubber) {
      refs.scrubber.value = String(state.frameIdx);
      const pct = frames.length > 1 ? ((state.frameIdx / (frames.length - 1)) * 100).toFixed(2) + "%" : "0%";
      refs.scrubber.style.setProperty("--scrub-pct", pct);
      if (frames.length > 0) {
        const fr = frames[state.frameIdx];
        const isWin = report.metadata && report.metadata.sampling && report.metadata.sampling.windowed;
        const origTotal = report.metadata ? report.metadata.original_event_count : frames.length;
        const txt = isWin
          ? "Frame " + (state.frameIdx + 1) + " of " + frames.length + " sampled (source #" + getDisplayNumber(fr, state.frameIdx) + " of " + origTotal + ")"
          : "Frame " + (state.frameIdx + 1) + " of " + frames.length;
        refs.scrubber.setAttribute(
          "aria-valuetext",
          txt + ", event ID " + asStr(fr.event_id) + ", tick " + asStr(fr.tick) +
            ", " + asStr(fr.actor) + " " + asStr(fr.action)
        );
      } else {
        if (origCountZero > 0 && fVerdictZero === "resource_exhaustion") {
          refs.scrubber.setAttribute("aria-valuetext", "Resource exhaustion, " + origCountZero + " events, no frames emitted");
        } else if (origCountZero > 0) {
          refs.scrubber.setAttribute("aria-valuetext", "No frames emitted, " + origCountZero + " events, verdict " + fVerdictZero);
        } else {
          refs.scrubber.setAttribute("aria-valuetext", "Empty trace, 0 events");
        }
      }
    }
    if (refs.scrubMeta) {
      if (frames.length === 0) {
        refs.scrubMeta.textContent = "0 frames";
      } else {
        const fr = frames[state.frameIdx];
        refs.scrubMeta.textContent = "Frame " + (state.frameIdx + 1) + "/" + frames.length + " · event_id " + asStr(fr.event_id) + " · tick " + asStr(fr.tick);
      }
    }

    renderCurrentEventBar();
    renderSchematic();
    if (!options.fromPlayback || frames.length <= 60) {
      renderEventTable();
    }
  }

  function renderWorkbench() {
    const root = document.getElementById("app-root");
    clearNode(root);
    refs = {};

    if (state.errorMessage) {
      renderErrorState(root);
      return;
    }

    const ds = getActiveDataset();
    const report = getActiveReport();
    if (!report) {
      state.errorMessage = "No report found inside dataset.";
      renderErrorState(root);
      return;
    }
    const reductionInfo = getActiveReduction();

    const footerMeta = document.getElementById("footer-meta");
    if (footerMeta) {
      const ver = (report.metadata && asStr(report.metadata.tool_version)) || "1.0.0";
      footerMeta.textContent = "ReplayFold v" + ver + " · replayfold.report v1 · replayfold.verification v1 · offline CSP";
    }

    root.appendChild(buildHeroSummary(report, reductionInfo, ds));
    root.appendChild(buildControlsSection(report, reductionInfo.record));
    root.appendChild(buildSchematicSection(report));
    root.appendChild(buildReducerSection(report, reductionInfo));
    root.appendChild(buildEventTableSection(report));
    root.appendChild(buildCliSection(report, ds));

    renderDynamicFrame({ announce: false });
  }

  function handleGlobalKeydown(ev) {
    if (state.errorMessage || !state.bundle) {
      return;
    }
    if (ev.ctrlKey || ev.metaKey || ev.altKey) {
      return;
    }
    const target = ev.target;
    const tag = target && target.tagName ? target.tagName.toLowerCase() : "";
    if (tag === "input" || tag === "textarea" || tag === "select") {
      return;
    }
    const report = getActiveReport();
    const frames = getFrames(report);
    if (frames.length === 0) {
      return;
    }
    const v = report.verdict || {};

    if (ev.key === "ArrowLeft" || ev.key === "j" || ev.key === "J") {
      if (target && target.getAttribute && target.getAttribute("role") === "tab") {
        return;
      }
      ev.preventDefault();
      seekToFrame(state.frameIdx - 1);
    } else if (ev.key === "ArrowRight" || ev.key === "k" || ev.key === "K") {
      if (target && target.getAttribute && target.getAttribute("role") === "tab") {
        return;
      }
      ev.preventDefault();
      seekToFrame(state.frameIdx + 1);
    } else if (ev.key === "Home") {
      if (target && target.getAttribute && target.getAttribute("role") === "tab") {
        return;
      }
      ev.preventDefault();
      seekToFrame(0);
    } else if (ev.key === "End") {
      if (target && target.getAttribute && target.getAttribute("role") === "tab") {
        return;
      }
      ev.preventDefault();
      seekToFrame(frames.length - 1);
    } else if (ev.key === "d" || ev.key === "D") {
      if (v.first_divergence) {
        const idx = findFrameIndexByEventId(frames, v.first_divergence.event_id);
        if (idx >= 0) {
          ev.preventDefault();
          seekToFrame(idx, { syncBay: true });
        }
      }
    } else if (ev.key === "v" || ev.key === "V") {
      if (v.first_violation) {
        const idx = findFrameIndexByEventId(frames, v.first_violation.event_id);
        if (idx >= 0) {
          ev.preventDefault();
          seekToFrame(idx, { syncBay: true });
        }
      }
    } else if (ev.key === " ") {
      // Never hijack Space on interactive native controls!
      if (tag === "button" || tag === "a" || tag === "summary") {
        return;
      }
      ev.preventDefault();
      if (state.playing) {
        stopPlayback();
        announce("Playback paused.");
      } else {
        startPlayback();
      }
    }
  }

  function init() {
    initTheme();
    loadEmbeddedData();
    renderNav();
    renderWorkbench();
    document.addEventListener("keydown", handleGlobalKeydown);
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", init);
  } else {
    init();
  }
})();
