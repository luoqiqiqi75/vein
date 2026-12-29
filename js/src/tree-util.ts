/**
 * Shared read-only tree navigation, native projection, iterative DFS search,
 * and debug formatting helpers shared by VE Data and Asset trees.
 * Aligned with C++ `Node<DerivedT>` and `cmd::search`.
 */

export interface SearchOptions {
  mode?: "contains" | "glob" | "exact";
  target?: "key" | "value";
  caseSensitive?: boolean;
  top?: number;
}

export interface TreeNode<N extends TreeNode<N>> {
  name(): string;
  get(): unknown;
  capacity?(): [number, number];
  parent(level?: number): N | null;
  indexOf(child: N): number;
  keyOf(child: N, keySep?: string): string;
  count(): number;
  ls(offset?: number, limit?: number): string[];
  path(ancestor?: N | null, pathSep?: string): string;
  find(path: string, pathSep?: string, keySep?: string): N | null;
  [Symbol.iterator](): Iterator<N>;
}

// ============================================================================
// Shared read-only navigation & formatting helpers (Data & Asset)
// ============================================================================

export function nodeRoot<N extends { parent(level?: number): N | null }>(node: N): N {
  let cur: N = node;
  let p = cur.parent(1);
  while (p !== null) {
    cur = p;
    p = cur.parent(1);
  }
  return cur;
}

export function nodeParent<N>(
  start: N,
  level: number,
  directParent: (n: N) => N | null
): N | null {
  if (level < 0) return null;
  let cur: N | null = start;
  for (let i = 0; i < level; i++) {
    if (!cur) return null;
    cur = directParent(cur);
  }
  return cur;
}

export function nodeIsAncestorOf<N>(
  ancestor: N,
  other: N | null,
  directParent: (n: N) => N | null
): boolean {
  let cur = other ? directParent(other) : null;
  while (cur) {
    if (cur === ancestor) return true;
    cur = directParent(cur);
  }
  return false;
}

export function nodePath<N extends TreeNode<any>>(
  node: N,
  ancestor: N | null,
  pathSep: string
): string {
  const parts: string[] = [];
  let cur: N | null = node;
  while (cur && cur !== ancestor) {
    const p = cur.parent(1);
    if (!p) break;
    parts.push(p.keyOf(cur));
    cur = p;
  }
  parts.reverse();
  return parts.join(pathSep);
}

export function nodeCd<N extends { parent(level?: number): N | null }>(
  node: N,
  path: string,
  pathSep: string,
  keySep: string,
  findKey: (cur: N, seg: string, sep: string) => N | null
): N | null {
  if (!path || path === ".") return node;
  let cur: N | null = path.startsWith(pathSep) ? nodeRoot(node) : node;
  let start = path.startsWith(pathSep) ? pathSep.length : 0;
  const len = path.length;
  while (start < len && cur) {
    let end = path.indexOf(pathSep, start);
    if (end === -1) end = len;
    if (end > start) {
      const seg = path.slice(start, end);
      if (seg === ".") {
        // stay
      } else if (seg === "..") {
        cur = cur.parent(1) ?? cur;
      } else {
        cur = findKey(cur, seg, keySep);
      }
    }
    start = end + 1;
  }
  return cur;
}

export function nodeToString<N extends TreeNode<any>>(kind: string, node: N): string {
  const p = node.path();
  const label = p ? `/${p}` : node.name() || "/";
  const val = formatValuePreview(node.get());
  const cnt = node.count();
  if (cnt === 0) return `${kind}(${label}${val ? ` = ${val}` : ""})`;
  const previewKeys = node.ls(0, 5);
  const more = cnt > 5 ? `, +${cnt - 5} more` : "";
  return `${kind}(${label}${val ? ` = ${val}` : ""}) [${cnt}: ${previewKeys.join(", ")}${more}]`;
}

export function nativeValue(value: unknown): unknown {
  return typeof value === "function" ? "<callable>" : value;
}

/**
 * Direct native projection for both Data and Asset (zero temporary Data allocation).
 * Data empty containers come from `capacity()`; immutable Asset empty containers carry `{}` / `[]`.
 */
export function nodeToNative<N extends TreeNode<any>>(
  node: N,
  depth: number = -1,
  autoIgnore: boolean = true
): unknown {
  const leafValue = (truncated: boolean): unknown => {
    const v = nativeValue(node.get());
    if (v !== null && v !== undefined) {
      if (Array.isArray(v) && v.length === 0) return [];
      if (typeof v === "object" && !(v instanceof Uint8Array) && Object.keys(v).length === 0) {
        return {};
      }
      return v;
    }
    if (truncated && node.count() > 0) {
      for (const c of node) {
        const nm = c.name();
        if (autoIgnore && nm.startsWith("_")) continue;
        return nm === "" ? [] : {};
      }
    }
    if (typeof node.capacity === "function") {
      const [cc, nc] = node.capacity();
      if (nc >= 0) return {};
      if (cc >= 0) return [];
    }
    return null;
  };

  if (depth === 0 || node.count() === 0) return leafValue(depth === 0);

  const visible: N[] = [];
  for (const c of node) {
    if (autoIgnore && c.name().startsWith("_")) continue;
    visible.push(c);
  }
  if (visible.length === 0) return leafValue(false);

  const nextDepth = depth < 0 ? -1 : depth - 1;
  // First visible child anonymous => JSON array (matches C++ JsonS / VarS)
  if (visible[0].name() === "") {
    return visible.map((c) => nodeToNative(c, nextDepth, autoIgnore));
  }

  const out: Record<string, unknown> = {};
  const selfVal = nativeValue(node.get());
  if (selfVal !== null && selfVal !== undefined) {
    out._value = selfVal;
  }
  const seen = new Set<string>();
  const anonTail: unknown[] = [];
  for (let i = 0; i < visible.length; i++) {
    const c = visible[i];
    const nm = c.name();
    if (!nm) {
      anonTail.push(nodeToNative(c, nextDepth, autoIgnore));
    } else if (!seen.has(nm)) {
      seen.add(nm);
      Object.defineProperty(out, nm, {
        value: nodeToNative(c, nextDepth, autoIgnore),
        enumerable: true,
        configurable: true,
        writable: true,
      });
    }
  }
  if (anonTail.length > 0) {
    out[""] = anonTail;
  }
  return out;
}

// ============================================================================
// Iterative DFS search & debug dump
// ============================================================================

function globMatch(pat: string, text: string): boolean {
  let p = 0;
  let t = 0;
  let star = -1;
  let ts = 0;
  const pn = pat.length;
  const tn = text.length;
  while (t < tn) {
    if (p < pn && (pat[p] === "?" || pat[p] === text[t])) {
      p++;
      t++;
    } else if (p < pn && pat[p] === "*") {
      star = p++;
      ts = t;
    } else if (star !== -1) {
      p = star + 1;
      t = ++ts;
    } else {
      return false;
    }
  }
  while (p < pn && pat[p] === "*") p++;
  return p === pn;
}

function stringifySearchValue(val: unknown): string | null {
  val = nativeValue(val);
  if (val === null || val === undefined) return null;
  if (typeof val === "string") return val;
  if (typeof val === "number" || typeof val === "boolean" || typeof val === "bigint") {
    return String(val);
  }
  if (val instanceof Uint8Array) return `<Uint8Array(${val.byteLength})>`;
  try {
    return JSON.stringify(val);
  } catch {
    return String(val);
  }
}

export function searchNodeTree<N>(
  start: N,
  getName: (n: N) => string,
  getValue: (n: N) => unknown,
  getEntries: (n: N) => ReadonlyArray<{ key: string; child: N }>,
  pattern: string,
  opts: SearchOptions = {}
): string[] {
  const mode = opts.mode ?? "contains";
  const target = opts.target ?? "key";
  const cs = opts.caseSensitive ?? false;
  const top = opts.top ?? 100;

  if (!pattern) throw new Error("pattern required");
  if (top <= 0) throw new Error("top must be > 0");
  if (mode !== "contains" && mode !== "glob" && mode !== "exact") {
    throw new Error(`unknown mode: ${String(mode)}`);
  }
  if (target !== "key" && target !== "value") {
    throw new Error(`unknown target: ${String(target)}`);
  }

  const pat = cs ? pattern : pattern.toLowerCase();
  const match = (raw: string): boolean => {
    const hay = cs ? raw : raw.toLowerCase();
    if (mode === "contains") return hay.includes(pat);
    if (mode === "exact") return hay === pat;
    return globMatch(pat, hay);
  };

  interface Frame {
    entries: ReadonlyArray<{ key: string; child: N }>;
    idx: number;
    prefix: string;
  }

  const out: string[] = [];
  const stack: Frame[] = [{ entries: getEntries(start), idx: 0, prefix: "" }];

  while (stack.length > 0 && out.length < top) {
    const frame = stack[stack.length - 1];
    if (frame.idx >= frame.entries.length) {
      stack.pop();
      continue;
    }
    const { key, child } = frame.entries[frame.idx++];
    const curPath = frame.prefix ? `${frame.prefix}/${key}` : key;

    let hit = false;
    if (target === "key") {
      hit = match(getName(child));
    } else {
      const s = stringifySearchValue(getValue(child));
      if (s !== null) hit = match(s);
    }
    if (hit) {
      out.push(curPath);
      if (out.length >= top) break;
    }

    const subEntries = getEntries(child);
    if (subEntries.length > 0) {
      stack.push({ entries: subEntries, idx: 0, prefix: curPath });
    }
  }

  return out;
}

export function formatValuePreview(val: unknown): string {
  val = nativeValue(val);
  if (val === null || val === undefined) return "";
  if (val instanceof Uint8Array) return `<Uint8Array(${val.byteLength})>`;
  if (typeof val === "string") {
    return val.length > 80 ? JSON.stringify(val.slice(0, 77) + "...") : JSON.stringify(val);
  }
  try {
    const s = JSON.stringify(val);
    return s.length > 80 ? s.slice(0, 77) + "..." : s;
  } catch {
    return String(val);
  }
}

export function formatTreeDump<N>(
  root: N,
  rootLabel: string,
  getValue: (n: N) => unknown,
  getCount: (n: N) => number,
  getEntries: (n: N) => ReadonlyArray<{ key: string; child: N }>,
  depth: number = -1,
  indent: number = 2
): string {
  const lines: string[] = [];
  const rootVal = formatValuePreview(getValue(root));
  const rootCnt = getCount(root);
  const rootTrunc = depth === 0 && rootCnt > 0 ? `  … (${rootCnt} children)` : "";
  lines.push(`${rootLabel}${rootVal ? ` = ${rootVal}` : ""}${rootTrunc}`);
  if (depth === 0 || rootCnt === 0) return lines.join("\n");

  const padUnit = " ".repeat(Math.max(0, indent - 1));
  const walk = (node: N, prefix: string, level: number): void => {
    const entries = getEntries(node);
    for (let i = 0; i < entries.length; i++) {
      const { key, child } = entries[i];
      const isLast = i === entries.length - 1;
      const branch = isLast ? `${padUnit}└─ ` : `${padUnit}├─ `;
      const valStr = formatValuePreview(getValue(child));
      const chCnt = getCount(child);
      const stopHere = depth >= 0 && level >= depth;
      const trunc = stopHere && chCnt > 0 ? `  … (${chCnt} children)` : "";
      lines.push(`${prefix}${branch}${key}${valStr ? ` = ${valStr}` : ""}${trunc}`);
      if (!stopHere && chCnt > 0) {
        const nextPrefix = prefix + (isLast ? `${padUnit}   ` : `${padUnit}│  `);
        walk(child, nextPrefix, level + 1);
      }
    }
  };

  walk(root, "", 1);
  return lines.join("\n");
}
