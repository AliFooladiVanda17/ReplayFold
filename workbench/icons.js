/*
 * Pixel-sharp 16x16 inline SVG icon set constructed via createElementNS.
 * Zero external icon fonts, zero innerHTML.
 */

import { svgEl } from "./dom.js";

export const ICON_PATHS = Object.freeze({
  timeline: "M2 3.5h3.5L8 8h6M2 12.5h6L10.5 8",
  "causal-cone": "M13.5 8L3 2.5a12 12 0 0 0 0 11ZM8.2 5.2a6 6 0 0 0 0 5.6",
  topology:
    "M2 2.5h4v4H2ZM10 2.5h4v4h-4ZM6 9.5h4v4H6ZM6 4.5h4M4 6.5l2.5 3M12 6.5l-2.5 3",
  split: "M2.5 3h11v10h-11ZM8 3v10",
  diff: "M4.5 6h7M8 2.5v7M4.5 13h7",
  bundle:
    "M8 1.5l5.5 2.2v4.1c0 3.4-2.3 5.8-5.5 6.7c-3.2-.9-5.5-3.3-5.5-6.7V3.7ZM5.8 8.1l1.6 1.6l3.1-3.2",
  plugin: "M2 2.5h4.5V7H2ZM2 9.5h4.5V14H2ZM9 9.5h4.5V14H9ZM11.5 2L14 4.5L11.5 7L9 4.5Z",
  terminal: "M2.5 4L6.5 8l-4 4M8.5 12h5",
  "git-branch":
    "M3 3.5a1.5 1.5 0 1 0 3 0a1.5 1.5 0 1 0 -3 0M3 12.5a1.5 1.5 0 1 0 3 0a1.5 1.5 0 1 0 -3 0M10 3.5a1.5 1.5 0 1 0 3 0a1.5 1.5 0 1 0 -3 0M4.5 5v6M11.5 5c0 3-2.5 4.5-7 4.5",
  search: "M2.5 7a4.5 4.5 0 1 0 9 0a4.5 4.5 0 1 0 -9 0M10.2 10.2l3.3 3.3",
  play: "M4.5 2.5L13 8l-8.5 5.5Z",
  "step-back": "M3.5 3v10M12.5 3.5L6.5 8l6 4.5Z",
  "step-next": "M3.5 3.5L9.5 8l-6 4.5ZM12.5 3v10",
  "chevron-right": "M6 4l4 4-4 4",
  close: "M3.5 3.5l9 9M12.5 3.5l-9 9",
  maximize: "M3 3h10v10H3Z",
  restore: "M2.5 5.5h8v8h-8ZM5.5 5.5v-3h8v8h-3",
  "fold-pill": "M5 4.5h6a3.5 3.5 0 0 1 0 7H5a3.5 3.5 0 0 1 0 -7ZM5.2 8h.01M8 8h.01M10.8 8h.01",
  "gap-warning": "M8 2.5L14 13H2ZM8 6.8v2.4M8 11.2h.01",
  violation: "M5.5 2h5L14 5.5v5L10.5 14h-5L2 10.5v-5ZM6 6l4 4M10 6l-4 4",
  satisfied: "M2 8a6 6 0 1 0 12 0a6 6 0 1 0 -12 0M5.5 8.2l1.7 1.7l3.5-3.6",
  "theme-sun":
    "M5.5 8a2.5 2.5 0 1 0 5 0a2.5 2.5 0 1 0 -5 0M8 1.5v1.3M8 13.2v1.3M1.5 8h1.3M13.2 8h1.3M3.4 3.4l.9.9M11.7 11.7l.9.9M12.6 3.4l-.9.9M4.3 11.7l-.9.9",
  "theme-moon": "M13.2 9.8A5.5 5.5 0 0 1 6.2 2.8a5.5 5.5 0 1 0 7 7Z",
  motion: "M9 8a2.5 2.5 0 1 0 5 0a2.5 2.5 0 1 0 -5 0M3.5 5h3.2M2 8h4.7M3.5 11h3.2",
  info: "M2 8a6 6 0 1 0 12 0a6 6 0 1 0 -12 0M8 5.2h.01M8 7.8v3.2",
  copy: "M7.2 6h5.1a1.2 1.2 0 0 1 1.2 1.2v5.1a1.2 1.2 0 0 1 -1.2 1.2H7.2a1.2 1.2 0 0 1 -1.2 -1.2V7.2a1.2 1.2 0 0 1 1.2 -1.2ZM3.5 10h-1V2.5H10v1",
  check: "M3 8.5l3.2 3.2L13 4.8",
  explorer: "M2 3.5h4l1.5 1.5H14v8H2Z",
  lock: "M4.5 7V5.2a3.5 3.5 0 0 1 7 0V7M3.5 7h9v6.5h-9ZM8 9.8v1.4",
  protocol: "M2 4.5h12M2 8h12M2 11.5h7M11.5 10.5l2.5 1-2.5 1",
  pause: "M3.5 3h2.5v10H3.5ZM10 3h2.5v10H10Z",
  pin: "M5 2.5h6M6 2.5v4L3.8 9h8.4L10 6.5v-4M8 9v4.5",
  clock: "M2 8a6 6 0 1 0 12 0a6 6 0 1 0 -12 0M8 4.8V8l2.2 1.4",
  bolt: "M9.2 2L2.8 9h4.6l-.6 5L13.2 7H8.6Z",
  flag: "M3.5 2v12M3.5 2.5h9l-2 3.2l2 3.3h-9",
  "counterfactual-fork":
    "M2 8a1.5 1.5 0 1 0 3 0a1.5 1.5 0 1 0 -3 0M5 8c2.2 0 2.8-3.8 5.6-3.8M5 8c2.2 0 2.8 3.8 5.4 3.8M10.6 4.2a1.4 1.4 0 1 0 2.8 0a1.4 1.4 0 1 0 -2.8 0M12 10.2l1.6 1.6l-1.6 1.6l-1.6-1.6Z",
  "window-wrap-warning":
    "M8 2.2L14.2 13.2H1.8Z M8 6.4v3.4 M8 11.4v.1",
  rewind: "M3 10.5a5.5 5.5 0 1 0 0-5M3 2.6V5.5H5.9M8 5.2V8l-1.8 1.4",
  "chaos-explore":
    "M2 8h2.5L6.5 4.2l3 7.6L11.5 8H14M6.5 2.4l.8.8-.8.8-.8-.8ZM9.5 12l.8.8-.8.8-.8-.8Z",
  rfspec:
    "M3.5 2h6.5l3 3v9h-9.5ZM10 2v3h3M5.8 7.5h4.4M5.8 10h4.4M5.8 12.2h2.8",
  "solver-prove":
    "M8 1.8l5 2v4c0 3.2-2.1 5.3-5 6.4c-2.9-1.1-5-3.2-5-6.4v-4ZM5.8 8.2l1.6 1.6l3-3.2",
  "otel-export":
    "M2.5 5.5h5M2.5 10.5h8.5M7.5 5.5l2.5 5M11.5 3.5l2 2l-2 2M13.5 5.5H9.5",
  "ci-gate":
    "M2.5 13V4.5M13.5 13V4.5M2.5 5.5h11M5.2 9.2l1.8 1.8l3.8-4",
  "copy-md":
    "M2.5 3.5h11v9h-11ZM4.5 10V6l1.8 2l1.8-2v4M10.5 6.2v3.8M9.2 8.7l1.3 1.3l1.3-1.3",
});

export function icon(name, size = 16, cls = "") {
  const d = ICON_PATHS[name] || ICON_PATHS.info;
  return svgEl(
    "svg",
    {
      viewBox: "0 0 16 16",
      width: size,
      height: size,
      fill: "none",
      stroke: "currentColor",
      "stroke-width": "1.5",
      "stroke-linecap": "round",
      "stroke-linejoin": "round",
      class: cls ? `rf-icon ${cls}` : "rf-icon",
      "aria-hidden": "true",
    },
    svgEl("path", { d })
  );
}
