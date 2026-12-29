/*
 * Strict XSS-safe DOM construction helpers for ReplayFold Workbench.
 * Zero innerHTML, zero outerHTML, zero insertAdjacentHTML, zero eval.
 */

const BOOL_PROPS = new Set(["disabled", "hidden", "checked", "selected", "readOnly", "open"]);
const SAFE_GEOM = /^-?\d+(?:\.\d+)?(?:px|%|fr|rem|em|vw|vh)$/;
const SAFE_URL = /^(?:\/(?!\/)|\.\/|\.\.\/|#)/;
const SVG_NS = "http://www.w3.org/2000/svg";

export const text = (value) => document.createTextNode(String(value ?? ""));

export function clear(node) {
  if (node) {
    node.replaceChildren();
  }
  return node;
}

export function setGeom(node, prop, value) {
  if (!prop.startsWith("--") || !SAFE_GEOM.test(String(value))) {
    throw new TypeError(`Rejected geometry token: ${prop}=${value}`);
  }
  node.style.setProperty(prop, String(value));
}

export function setVar(node, prop, value) {
  if (!prop.startsWith("--")) {
    throw new TypeError(`Rejected CSS var: ${prop}`);
  }
  node.style.setProperty(prop, String(value));
}

export function el(tag, attrs = null, ...children) {
  const node = document.createElement(tag);
  if (attrs) {
    for (const [k, v] of Object.entries(attrs)) {
      if (v === null || v === undefined || v === false) {
        continue;
      }
      if (k.startsWith("on") || k === "style" || k === "innerHTML" || k === "outerHTML") {
        throw new TypeError(`Forbidden attribute: ${k}`);
      }
      if (k === "href" || k === "src") {
        const s = String(v);
        if (!SAFE_URL.test(s)) {
          throw new TypeError(`Unsafe URL in ${k}: ${s}`);
        }
        node.setAttribute(k, s);
      } else if (k === "dataset" && typeof v === "object") {
        for (const [dk, dv] of Object.entries(v)) {
          if (dv !== null && dv !== undefined) {
            node.dataset[dk] = String(dv);
          }
        }
      } else if (k === "class" || k === "className") {
        node.className = String(v);
      } else if (BOOL_PROPS.has(k)) {
        node[k] = Boolean(v);
      } else {
        node.setAttribute(k, String(v));
      }
    }
  }
  for (const child of children.flat(Infinity)) {
    if (child === null || child === undefined || child === false) {
      continue;
    }
    node.append(child instanceof Node ? child : text(child));
  }
  return node;
}

export function svgEl(tag, attrs = null, ...children) {
  const node = document.createElementNS(SVG_NS, tag);
  if (attrs) {
    for (const [k, v] of Object.entries(attrs)) {
      if (v === null || v === undefined || v === false) {
        continue;
      }
      if (k.startsWith("on") || k === "style" || k === "href" || k === "xlink:href") {
        throw new TypeError(`Forbidden SVG attribute: ${k}`);
      }
      node.setAttribute(k, String(v));
    }
  }
  for (const child of children.flat(Infinity)) {
    if (child === null || child === undefined || child === false) {
      continue;
    }
    if (child instanceof Node) {
      node.append(child);
    }
  }
  return node;
}
