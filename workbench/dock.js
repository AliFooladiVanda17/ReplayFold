/*
 * Recursive binary-tree dockable split/tab layout engine (pure state helpers).
 * Zero dependencies, Node --test friendly, keyboard-resize & drag-drop re-docking.
 */

export function cloneLayout(node) {
  if (!node) {
    return null;
  }
  if (node.kind === "tabs") {
    return {
      kind: "tabs",
      id: node.id,
      tabs: [...node.tabs],
      active: node.active,
    };
  }
  return {
    kind: "split",
    id: node.id,
    dir: node.dir,
    ratio: node.ratio,
    a: cloneLayout(node.a),
    b: cloneLayout(node.b),
  };
}

let _seq = 1;
function nextId(prefix) {
  return `${prefix}-${_seq++}`;
}

export const LAYOUT_PRESETS = Object.freeze({
  fault: {
    label: "Fault Debugging",
    tree: {
      kind: "split",
      id: "root",
      dir: "row",
      ratio: 0.19,
      a: { kind: "tabs", id: "left", tabs: ["explorer", "git"], active: "explorer" },
      b: {
        kind: "split",
        id: "main-col",
        dir: "col",
        ratio: 0.65,
        a: {
          kind: "split",
          id: "upper-row",
          dir: "row",
          ratio: 0.62,
          a: { kind: "tabs", id: "center", tabs: ["timeline", "diff", "counterfactual", "chaos"], active: "timeline" },
          b: { kind: "tabs", id: "right", tabs: ["inspector", "bundle", "rfspec", "protocol"], active: "inspector" },
        },
        b: { kind: "tabs", id: "bottom", tabs: ["cause", "gate", "problems", "terminal"], active: "cause" },
      },
    },
  },
  distributed: {
    label: "Distributed Services",
    tree: {
      kind: "split",
      id: "root",
      dir: "row",
      ratio: 0.18,
      a: { kind: "tabs", id: "left", tabs: ["explorer", "git"], active: "explorer" },
      b: {
        kind: "split",
        id: "main-col",
        dir: "col",
        ratio: 0.62,
        a: {
          kind: "split",
          id: "upper-row",
          dir: "row",
          ratio: 0.62,
          a: { kind: "tabs", id: "center", tabs: ["services", "timeline", "diff", "counterfactual", "chaos"], active: "services" },
          b: { kind: "tabs", id: "right", tabs: ["protocol", "inspector", "bundle", "rfspec"], active: "protocol" },
        },
        b: { kind: "tabs", id: "bottom", tabs: ["cause", "gate", "problems", "terminal"], active: "cause" },
      },
    },
  },
  formal: {
    label: "Formal Verification",
    tree: {
      kind: "split",
      id: "root",
      dir: "row",
      ratio: 0.19,
      a: { kind: "tabs", id: "left", tabs: ["explorer", "git"], active: "explorer" },
      b: {
        kind: "split",
        id: "main-col",
        dir: "col",
        ratio: 0.68,
        a: {
          kind: "split",
          id: "upper-row",
          dir: "row",
          ratio: 0.54,
          a: { kind: "tabs", id: "center", tabs: ["rfspec", "chaos", "cause", "timeline"], active: "rfspec" },
          b: { kind: "tabs", id: "right", tabs: ["bundle", "gate", "diff", "counterfactual", "inspector", "protocol"], active: "bundle" },
        },
        b: { kind: "tabs", id: "bottom", tabs: ["problems", "terminal"], active: "problems" },
      },
    },
  },
  compact: {
    label: "Compact",
    tree: {
      kind: "split",
      id: "root",
      dir: "col",
      ratio: 0.72,
      a: {
        kind: "tabs",
        id: "center",
        tabs: ["timeline", "services", "chaos", "rfspec", "gate", "cause", "diff", "counterfactual", "bundle", "protocol", "explorer", "git"],
        active: "timeline",
      },
      b: { kind: "tabs", id: "bottom", tabs: ["inspector", "problems", "terminal"], active: "inspector" },
    },
  },
});

export function getPresetTree(presetKey) {
  const entry = LAYOUT_PRESETS[presetKey] || LAYOUT_PRESETS.fault;
  const copy = cloneLayout(entry.tree);
  // Deduplicate tab IDs if a preset accidentally mentions one twice (e.g. distributed services).
  const seen = new Set();
  function dedupe(n) {
    if (!n) return null;
    if (n.kind === "tabs") {
      n.tabs = n.tabs.filter((t) => {
        if (seen.has(t)) return false;
        seen.add(t);
        return true;
      });
      if (n.tabs.length === 0) return null;
      if (!n.tabs.includes(n.active)) n.active = n.tabs[0];
      return n;
    }
    const a = dedupe(n.a);
    const b = dedupe(n.b);
    if (!a) return b;
    if (!b) return a;
    n.a = a;
    n.b = b;
    return n;
  }
  return dedupe(copy);
}

export function findPanelLocation(tree, panelId) {
  if (!tree) return null;
  if (tree.kind === "tabs") {
    const idx = tree.tabs.indexOf(panelId);
    return idx >= 0 ? { groupId: tree.id, index: idx } : null;
  }
  return findPanelLocation(tree.a, panelId) || findPanelLocation(tree.b, panelId);
}

export function listAllPanels(tree) {
  if (!tree) return [];
  if (tree.kind === "tabs") return [...tree.tabs];
  return [...listAllPanels(tree.a), ...listAllPanels(tree.b)];
}

export function activatePanel(tree, panelId) {
  const next = cloneLayout(tree);
  let found = false;
  function walk(n) {
    if (!n) return;
    if (n.kind === "tabs") {
      if (n.tabs.includes(panelId)) {
        n.active = panelId;
        found = true;
      }
      return;
    }
    walk(n.a);
    walk(n.b);
  }
  walk(next);
  return { tree: next, found };
}

export function removePanel(tree, panelId) {
  function prune(n) {
    if (!n) return null;
    if (n.kind === "tabs") {
      const idx = n.tabs.indexOf(panelId);
      if (idx < 0) return n;
      const remaining = n.tabs.filter((t) => t !== panelId);
      if (remaining.length === 0) return null;
      return {
        kind: "tabs",
        id: n.id,
        tabs: remaining,
        active: n.active === panelId ? remaining[Math.max(0, idx - 1)] : n.active,
      };
    }
    const a = prune(n.a);
    const b = prune(n.b);
    if (!a) return b;
    if (!b) return a;
    return { ...n, a, b };
  }
  return prune(cloneLayout(tree));
}

export function insertPanel(tree, panelId, targetGroupId, zone = "center", insertIndex = -1) {
  if (!tree) {
    return { kind: "tabs", id: nextId("grp"), tabs: [panelId], active: panelId };
  }
  const base = removePanel(tree, panelId);
  if (!base) {
    return { kind: "tabs", id: nextId("grp"), tabs: [panelId], active: panelId };
  }
  // If targetGroupId vanished after pruning, fall back to the first tabs group.
  let hasTarget = false;
  (function check(n) {
    if (!n) return;
    if (n.kind === "tabs" && n.id === targetGroupId) hasTarget = true;
    else if (n.kind === "split") {
      check(n.a);
      check(n.b);
    }
  })(base);

  let applied = false;
  function place(n) {
    if (!n) return n;
    if (n.kind === "tabs" && (n.id === targetGroupId || (!hasTarget && !applied))) {
      applied = true;
      if (zone === "center") {
        const tabs = [...n.tabs];
        if (insertIndex >= 0 && insertIndex <= tabs.length) {
          tabs.splice(insertIndex, 0, panelId);
        } else {
          tabs.push(panelId);
        }
        return { ...n, tabs, active: panelId };
      }
      const fresh = { kind: "tabs", id: nextId("grp"), tabs: [panelId], active: panelId };
      const dir = zone === "left" || zone === "right" ? "row" : "col";
      const first = zone === "left" || zone === "top" ? fresh : n;
      const second = zone === "left" || zone === "top" ? n : fresh;
      return { kind: "split", id: nextId("sp"), dir, ratio: zone === "left" || zone === "top" ? 0.35 : 0.65, a: first, b: second };
    }
    if (n.kind === "split") {
      return { ...n, a: place(n.a), b: place(n.b) };
    }
    return n;
  }
  return place(base);
}

export function reorderTab(tree, groupId, panelId, delta) {
  const next = cloneLayout(tree);
  function walk(n) {
    if (!n) return;
    if (n.kind === "tabs" && n.id === groupId) {
      const idx = n.tabs.indexOf(panelId);
      if (idx < 0) return;
      const to = Math.max(0, Math.min(n.tabs.length - 1, idx + delta));
      if (to === idx) return;
      n.tabs.splice(idx, 1);
      n.tabs.splice(to, 0, panelId);
      return;
    }
    if (n.kind === "split") {
      walk(n.a);
      walk(n.b);
    }
  }
  walk(next);
  return next;
}

export function updateSplitRatio(tree, splitId, ratio) {
  const clamped = Math.max(0.14, Math.min(0.86, Number.isFinite(ratio) ? ratio : 0.5));
  const next = cloneLayout(tree);
  function walk(n) {
    if (!n) return;
    if (n.kind === "split") {
      if (n.id === splitId) {
        n.ratio = clamped;
        return;
      }
      walk(n.a);
      walk(n.b);
    }
  }
  walk(next);
  return next;
}

export function firstGroupId(tree) {
  if (!tree) return null;
  if (tree.kind === "tabs") return tree.id;
  return firstGroupId(tree.a) || firstGroupId(tree.b);
}
