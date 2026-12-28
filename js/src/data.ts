/**
 * Pure TypeScript VE Data layer — reactive ordered tree with C++-aligned signal bubbling.
 *
 * Optimized for V8/SpiderMonkey hot paths and low leaf memory:
 *  - All internal fields/methods use native ES2022 `#private` slots (zero runtime prototype leakage).
 *  - Leaf nodes allocate zero child arrays, name-index maps, or listener maps.
 *  - Unique child names store raw numeric indices (upgrading to number[] only on overlap).
 *  - Signal bubbling strictly matches C++ (`watch` / `watchAll(on, depth)`): unwatched mutations
 *    check a single boolean (`this.#watching`) with zero ancestor-chain traversal.
 *  - `find` / `at` resolve pure subpaths; `cd` supports filesystem `/`, `.`, and `..` navigation.
 */

import type { Asset } from "./asset.js";
import {
  type SearchOptions,
  formatTreeDump,
  nodeCd,
  nodeIsAncestorOf,
  nodeParent,
  nodePath,
  nodeRoot,
  nodeToNative,
  nodeToString,
  searchNodeTree,
} from "./tree-util.js";

export type { SearchOptions } from "./tree-util.js";

export const PATH_SEP = "/";
export const KEY_SEP = "#";

export const DATA_CHANGED = 0xffff0010;
export const DATA_ADDED = 0xffff0011;
export const DATA_REMOVED = 0xffff0012;
export const DATA_REORDERED = 0xffff0013;
export const DATA_ACTIVATED = 0xffff001f;

export const COPY_INSERT = 0x01;
export const COPY_REMOVE = 0x02;
export const COPY_UPDATE = 0x04;
export const COPY_REPLACE = 0x08;
export const COPY_DEFAULT = COPY_INSERT | COPY_REPLACE;
export const COPY_STRICT = COPY_DEFAULT | COPY_REMOVE;

export interface DataEvent {
  readonly signal: number;
  readonly source: Data;
  readonly target: Data;
  readonly path: string;
  readonly op: string;
  readonly value?: unknown;
  readonly oldValue?: unknown;
  readonly key: string;
  readonly index: number;
  readonly overlap: number;
  readonly origin?: string;
}

export type Listener = (ev: DataEvent) => void;
export type Unsub = () => void;

type NameSlot = number | number[];
const EMPTY_ITER: readonly Data[] = Object.freeze([]);
const NODE_INSPECT = Symbol.for("nodejs.util.inspect.custom");

/**
 * Parse a single key segment into `[name, index]` (aligned with C++ `node::parseKey`):
 *   "name#N" -> ["name", N], "#N" -> ["", N], "name" -> ["name", 0],
 *   "name#"  -> ["name", 0], "#"  -> ["", 0], "" / "#abc" / "name#-1" -> null
 */
export function parseKey(key: string, keySep: string = KEY_SEP): [string, number] | null {
  if (!key) return null;
  const pos = key.lastIndexOf(keySep);
  if (pos === -1) return [key, 0];
  const suffix = key.slice(pos + 1);
  if (suffix.length === 0) return [key.slice(0, pos), 0];
  if (!/^\d+$/.test(suffix)) return null;
  return [key.slice(0, pos), Number.parseInt(suffix, 10)];
}

export function toKey(name: string, index: number = -1, keySep: string = KEY_SEP): string {
  if (!name) return `${keySep}${index < 0 ? 0 : index}`;
  return index < 0 ? name : `${name}${keySep}${index}`;
}

export function splitPath(path: string, pathSep: string = PATH_SEP): string[] {
  if (!path) return [];
  return path.split(pathSep).filter(Boolean);
}

function valuesEqual(a: unknown, b: unknown): boolean {
  if (Object.is(a, b)) return true;
  if (a === null || b === null || typeof a !== "object" || typeof b !== "object") {
    return false;
  }
  if (a instanceof Uint8Array && b instanceof Uint8Array) {
    if (a.byteLength !== b.byteLength) return false;
    for (let i = 0; i < a.byteLength; i++) {
      if (a[i] !== b[i]) return false;
    }
    return true;
  }
  if (Array.isArray(a) && Array.isArray(b)) {
    if (a.length !== b.length) return false;
    for (let i = 0; i < a.length; i++) {
      if (!valuesEqual(a[i], b[i])) return false;
    }
    return true;
  }
  if (Array.isArray(a) !== Array.isArray(b)) return false;
  const ka = Object.keys(a as Record<string, unknown>);
  const kb = Object.keys(b as Record<string, unknown>);
  if (ka.length !== kb.length) return false;
  for (const k of ka) {
    if (!Object.prototype.hasOwnProperty.call(b, k)) return false;
    if (!valuesEqual((a as Record<string, unknown>)[k], (b as Record<string, unknown>)[k])) {
      return false;
    }
  }
  return true;
}

// --- Origin scoping for DataEvent.origin ---

let currentOriginValue: string | undefined = undefined;

export function batch<T>(fn: () => T, origin?: string): T {
  const prevOrigin = currentOriginValue;
  if (origin !== undefined) currentOriginValue = origin;
  try {
    return fn();
  } finally {
    currentOriginValue = prevOrigin;
  }
}

// --- Data class ---

export class Data {
  readonly #name: string;
  #value: unknown;
  #parent: Data | null = null;
  #children: Data[] | null = null;
  #nameIndex: Map<string, NameSlot> | null = null;
  #indexDirty = false;
  #hasOverlap = false;
  #watching = false;
  #silent = false;
  #listeners: Map<number, Listener[]> | null = null;

  constructor(name: string = "", value: unknown = null) {
    this.#name = name;
    this.#value = value === undefined ? null : value;
  }

  // --- identity & navigation ---

  name(): string {
    return this.#name;
  }

  root(): Data {
    return nodeRoot<Data>(this);
  }

  parent(level: number = 1): Data | null {
    return nodeParent<Data>(this, level, (n) => n.#parent);
  }

  isAncestorOf(other: Data | null): boolean {
    return nodeIsAncestorOf(this, other, (n) => n.#parent);
  }

  path(ancestor: Data | null = null, pathSep: string = PATH_SEP): string {
    return nodePath(this, ancestor, pathSep);
  }

  /**
   * Returns `[childCap, nameCap]` matching `reserve(childCount, uniqueNameCount)`.
   * `-1` means the corresponding storage has not been lazily allocated yet.
   */
  capacity(): [number, number] {
    return [
      this.#children !== null ? this.#children.length : -1,
      this.#nameIndex !== null ? this.#nameIndex.size : -1,
    ];
  }

  /**
   * Lazily initialize child storage (aligned with C++ `Data::reserve`):
   *   childCount >= 0                           -> allocates children ("list")
   *   uniqueNameCount >= 0                      -> allocates children + nameIndex ("dict")
   *   childCount < 0 && uniqueNameCount < 0     -> no-op
   */
  reserve(childCount: number = 0, uniqueNameCount: number = -1): this {
    if (childCount < 0 && uniqueNameCount < 0) return this;
    if (this.#children === null) this.#children = [];
    if (uniqueNameCount >= 0 && this.#nameIndex === null) {
      this.#nameIndex = new Map<string, NameSlot>();
    }
    return this;
  }

  #ensureIndex(): Map<string, NameSlot> | null {
    const children = this.#children;
    if (!children || children.length === 0) {
      this.#nameIndex?.clear();
      this.#indexDirty = false;
      this.#hasOverlap = false;
      return this.#nameIndex;
    }
    if (!this.#indexDirty) return this.#nameIndex;
    const map = this.#nameIndex;
    if (map === null) {
      // No named child was ever inserted (anonymous list only); do not allocate #nameIndex.
      this.#indexDirty = false;
      this.#hasOverlap = false;
      return null;
    }
    map.clear();
    let hasOverlap = false;
    for (let i = 0; i < children.length; i++) {
      const n = children[i].#name;
      if (n) {
        const existing = map.get(n);
        if (existing === undefined) {
          map.set(n, i);
        } else {
          hasOverlap = true;
          if (typeof existing === "number") {
            map.set(n, [existing, i]);
          } else {
            existing.push(i);
          }
        }
      }
    }
    this.#indexDirty = false;
    this.#hasOverlap = hasOverlap;
    return map;
  }

  indexOf(child: Data): number {
    const children = this.#children;
    if (!children || child.#parent !== this) return -1;
    const nm = child.#name;
    if (nm && !this.#indexDirty && this.#nameIndex) {
      const slot = this.#nameIndex.get(nm);
      if (slot === undefined) return -1;
      if (typeof slot === "number") return children[slot] === child ? slot : -1;
      for (let i = 0; i < slot.length; i++) {
        if (children[slot[i]] === child) return slot[i];
      }
      return -1;
    }
    return children.indexOf(child);
  }

  keyOf(child: Data, keySep: string = KEY_SEP): string {
    const children = this.#children;
    if (!children || child.#parent !== this) return "";
    const nm = child.#name;
    if (!nm) {
      const pos = children.indexOf(child);
      return pos < 0 ? "" : toKey("", pos, keySep);
    }
    if (!this.#hasOverlap) return nm;
    const map = this.#ensureIndex();
    const slot = map?.get(nm);
    if (slot === undefined) return "";
    if (typeof slot === "number") return children[slot] === child ? nm : "";
    for (let ov = 0; ov < slot.length; ov++) {
      if (children[slot[ov]] === child) return toKey(nm, ov, keySep);
    }
    return "";
  }

  // --- children read ---

  count(name?: string): number {
    const children = this.#children;
    if (!children || children.length === 0) return 0;
    if (name === undefined) return children.length;
    if (name === "") {
      let c = 0;
      for (const ch of children) if (ch.#name === "") c++;
      return c;
    }
    const map = this.#ensureIndex();
    const slot = map?.get(name);
    if (slot === undefined) return 0;
    return typeof slot === "number" ? 1 : slot.length;
  }

  size(): number {
    return this.#children ? this.#children.length : 0;
  }

  empty(): boolean {
    return !this.#children || this.#children.length === 0;
  }

  child(key: number | string, overlap: number = 0): Data | null {
    const children = this.#children;
    if (!children || children.length === 0) return null;
    if (typeof key === "number") {
      const idx = key < 0 ? key + children.length : key;
      return idx >= 0 && idx < children.length ? children[idx] : null;
    }
    if (key === "") return this.child(overlap);
    if (overlap < 0) return null;
    const map = this.#ensureIndex();
    const slot = map?.get(key);
    if (slot === undefined) return null;
    if (typeof slot === "number") {
      return overlap === 0 ? children[slot] : null;
    }
    return overlap < slot.length ? children[slot[overlap]] : null;
  }

  children(name: string): Data[];
  children(offset?: number, limit?: number): Data[];
  children(...args: [string] | [number?, number?]): Data[] {
    const children = this.#children;
    if (!children || children.length === 0) return [];
    if (typeof args[0] === "string") {
      const name = args[0];
      if (name === "") return children.filter((c) => c.#name === "");
      const map = this.#ensureIndex();
      const slot = map?.get(name);
      if (slot === undefined) return [];
      return typeof slot === "number" ? [children[slot]] : slot.map((i) => children[i]);
    }
    const rawOffset = args[0] ?? 0;
    const limit = args[1] ?? -1;
    if (limit === 0) return [];
    const n = children.length;
    const offset = rawOffset < 0 ? n + rawOffset : rawOffset;
    if (offset < 0 || offset >= n) return [];
    return limit < 0 ? children.slice(offset) : children.slice(offset, offset + limit);
  }

  childEntries(offset: number = 0, limit: number = -1): Array<{ key: string; data: Data }> {
    const children = this.#children;
    if (!children || children.length === 0 || limit === 0) return [];
    const n = children.length;
    const start = offset < 0 ? n + offset : offset;
    if (start < 0 || start >= n) return [];
    const end = limit < 0 ? n : Math.min(n, start + limit);
    const out: Array<{ key: string; data: Data }> = [];
    if (!this.#hasOverlap) {
      for (let i = start; i < end; i++) {
        const ch = children[i];
        out.push({ key: ch.#name || `#${i}`, data: ch });
      }
      return out;
    }
    const seen = new Map<string, number>();
    for (let i = 0; i < end; i++) {
      const ch = children[i];
      let key: string;
      if (ch.#name) {
        const ov = seen.get(ch.#name) ?? 0;
        seen.set(ch.#name, ov + 1);
        key = this.count(ch.#name) > 1 ? `${ch.#name}#${ov}` : ch.#name;
      } else {
        key = `#${i}`;
      }
      if (i >= start) out.push({ key, data: ch });
    }
    return out;
  }

  childNames(): string[] {
    const children = this.#children;
    if (!children || children.length === 0) return [];
    const seen = new Set<string>();
    const out: string[] = [];
    for (const ch of children) {
      if (ch.#name && !seen.has(ch.#name)) {
        seen.add(ch.#name);
        out.push(ch.#name);
      }
    }
    return out;
  }

  childrenNames(): string[] {
    return this.childNames();
  }

  ls(offset: number = 0, limit: number = -1): string[] {
    return this.childEntries(offset, limit).map((e) => e.key);
  }

  keys(offset: number = 0, limit: number = -1): string[] {
    return this.ls(offset, limit);
  }

  has(target: string | number | Data, overlap: number = 0): boolean {
    if (target instanceof Data) return this.indexOf(target) >= 0;
    if (typeof target === "number") return this.child(target) !== null;
    if (overlap !== 0) return this.child(target, overlap) !== null;
    return this.#findKey(target) !== null;
  }

  first(): Data | null {
    return this.#children && this.#children.length > 0 ? this.#children[0] : null;
  }

  last(): Data | null {
    return this.#children && this.#children.length > 0
      ? this.#children[this.#children.length - 1]
      : null;
  }

  sibling(offset: number): Data | null {
    const p = this.#parent;
    if (!p || !p.#children) return null;
    const idx = p.indexOf(this);
    if (idx < 0) return null;
    const target = idx + offset;
    return target >= 0 && target < p.#children.length ? p.#children[target] : null;
  }

  prev(): Data | null {
    return this.sibling(-1);
  }

  next(): Data | null {
    return this.sibling(1);
  }

  [Symbol.iterator](): Iterator<Data> {
    return (this.#children ?? EMPTY_ITER)[Symbol.iterator]();
  }

  // --- subpath lookup (`find` = read-only, `at` = auto-create; `..` is a literal name) ---

  #findKey(key: string, keySep: string = KEY_SEP): Data | null {
    const children = this.#children;
    if (!children || children.length === 0) return null;
    if (key.indexOf(keySep) === -1) {
      const map = this.#indexDirty ? this.#ensureIndex() : this.#nameIndex;
      if (!map) return null;
      const slot = map.get(key);
      if (slot === undefined) return null;
      return typeof slot === "number" ? children[slot] : children[slot[0]];
    }
    const parsed = parseKey(key, keySep);
    if (!parsed) return null;
    const [name, idx] = parsed;
    return !name ? this.child(idx) : this.child(name, idx);
  }

  #atKey(key: number | string, overlap: number = 0, keySep: string = KEY_SEP): Data {
    if (typeof key === "number") {
      if (!Number.isInteger(key)) throw new RangeError(`Invalid child index: ${key}`);
      const existing = this.child(key);
      if (existing) return existing;
      if (key < 0) throw new RangeError(`Negative index ${key} out of range`);
      const curCnt = this.#children ? this.#children.length : 0;
      this.append("", key - curCnt);
      return this.#children![key];
    }
    if (overlap === 0 && key.indexOf(keySep) === -1) {
      const children = this.#children;
      if (children && children.length > 0) {
        const map = this.#indexDirty ? this.#ensureIndex() : this.#nameIndex;
        const slot = map?.get(key);
        if (slot !== undefined) {
          return typeof slot === "number" ? children[slot] : children[slot[0]];
        }
      }
      return this.append(key);
    }
    let name: string;
    let idx: number;
    if (overlap !== 0) {
      if (!Number.isInteger(overlap) || overlap < 0) {
        throw new RangeError(`Invalid overlap index: ${overlap}`);
      }
      name = key;
      idx = overlap;
    } else {
      const parsed = parseKey(key, keySep);
      if (!parsed) throw new RangeError(`Invalid key: ${key}`);
      [name, idx] = parsed;
    }
    if (!name) {
      return this.#atKey(idx, 0, keySep);
    }
    const existing = this.child(name, idx);
    if (existing) return existing;
    if (idx < 0) throw new RangeError(`Negative index ${idx} out of range for key '${name}'`);
    const curCnt = this.count(name);
    this.append(name, idx - curCnt);
    return this.child(name, idx)!;
  }

  find(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data | null {
    const len = path.length;
    if (len === 0) return this;
    let cur: Data = this;
    let start = 0;
    while (start < len) {
      let end = path.indexOf(pathSep, start);
      if (end === -1) end = len;
      if (end > start) {
        const seg = start === 0 && end === len ? path : path.slice(start, end);
        const children = cur.#children;
        if (!children || children.length === 0) return null;
        if (seg.indexOf(keySep) === -1) {
          const map = cur.#indexDirty ? cur.#ensureIndex() : cur.#nameIndex;
          if (!map) return null;
          const slot = map.get(seg);
          if (slot === undefined) return null;
          cur = typeof slot === "number" ? children[slot] : children[slot[0]];
        } else {
          const nxt = cur.#findKey(seg, keySep);
          if (!nxt) return null;
          cur = nxt;
        }
      }
      start = end + 1;
    }
    return cur;
  }

  at(
    path: string | number,
    overlap: number = 0,
    pathSep: string = PATH_SEP,
    keySep: string = KEY_SEP
  ): Data {
    if (typeof path === "number") return this.#atKey(path);
    if (overlap !== 0) return this.#atKey(path, overlap, keySep);
    const len = path.length;
    if (len === 0) return this;
    if (path.indexOf(keySep) !== -1) {
      let probe: Data | null = this;
      let pStart = 0;
      while (pStart < len) {
        let pEnd = path.indexOf(pathSep, pStart);
        if (pEnd === -1) pEnd = len;
        if (pEnd > pStart) {
          const seg = pStart === 0 && pEnd === len ? path : path.slice(pStart, pEnd);
          if (seg.indexOf(keySep) !== -1) {
            const parsed = parseKey(seg, keySep);
            if (!parsed) throw new RangeError(`Invalid key: ${seg}`);
            const [nm, idx] = parsed;
            const existing: Data | null = probe ? (!nm ? probe.child(idx) : probe.child(nm, idx)) : null;
            if (!existing && idx < 0) {
              throw new RangeError(`Negative index ${idx} out of range`);
            }
            probe = existing;
          } else {
            probe = probe ? probe.#findKey(seg, keySep) : null;
          }
        }
        pStart = pEnd + 1;
      }
    }
    let cur: Data = this;
    let start = 0;
    while (start < len) {
      let end = path.indexOf(pathSep, start);
      if (end === -1) end = len;
      if (end > start) {
        const seg = start === 0 && end === len ? path : path.slice(start, end);
        cur = cur.#atKey(seg, 0, keySep);
      }
      start = end + 1;
    }
    return cur;
  }

  // --- value get / set / update ---

  get<T = unknown>(): T;
  get<T = unknown>(path: string | number, defaultValue?: T): T;
  get<T = unknown>(path?: string | number, defaultValue?: T): T {
    const fallback = (defaultValue === undefined ? null : defaultValue) as T;
    if (path === undefined) {
      return (this.#value === null || this.#value === undefined ? fallback : this.#value) as T;
    }
    const ch = typeof path === "number" ? this.child(path) : this.find(path);
    return (ch && ch.#value !== null && ch.#value !== undefined ? ch.#value : fallback) as T;
  }

  set(value: unknown): this;
  set(path: string | number, value: unknown): this;
  set(a: unknown, b?: unknown): this {
    if (arguments.length === 1) {
      const oldValue = this.#value;
      this.#value = a === undefined ? null : a;
      if (this.#shouldEmit(DATA_CHANGED)) {
        this.#emitChange(DATA_CHANGED, "set", { value: this.#value, oldValue });
      }
      return this;
    }
    this.at(a as string | number).set(b);
    return this;
  }

  update(value: unknown): boolean;
  update(path: string | number, value: unknown): boolean;
  update(a: unknown, b?: unknown): boolean {
    if (arguments.length === 1) {
      const next = a === undefined ? null : a;
      if (valuesEqual(this.#value, next)) return false;
      const oldValue = this.#value;
      this.#value = next;
      if (this.#shouldEmit(DATA_CHANGED)) {
        this.#emitChange(DATA_CHANGED, "set", { value: this.#value, oldValue });
      }
      return true;
    }
    return this.at(a as string | number).update(b);
  }

  // --- child mutations (single + batch insert, C++-aligned overlap) ---

  insert(child: Data, index?: number): boolean;
  insert(children: readonly Data[], index?: number): boolean;
  insert(target: Data | readonly Data[], index: number = -1): boolean {
    if (Array.isArray(target)) {
      return this.#insertBatch(target, index);
    }
    const child = target as Data;
    if (!child || child === this || (child.#children && child.isAncestorOf(this))) return false;
    if (child.#parent) child.#parent.take(child);

    let children = this.#children;
    const n = children ? children.length : 0;
    const pos = index < 0 ? index + n + 1 : index;
    if (pos < 0 || pos > n) return false;

    if (!children) {
      children = [];
      this.#children = children;
    }
    child.#parent = this;
    const nm = child.#name;

    if (pos === n) {
      children.push(child);
      if (nm) {
        if (!this.#nameIndex) {
          this.#nameIndex = new Map<string, NameSlot>();
        }
        if (!this.#indexDirty) {
          const map = this.#nameIndex;
          const slot = map.get(nm);
          if (slot === undefined) {
            map.set(nm, pos);
          } else {
            this.#hasOverlap = true;
            if (typeof slot === "number") map.set(nm, [slot, pos]);
            else slot.push(pos);
          }
        } else {
          this.#hasOverlap = true;
        }
      }
    } else {
      children.splice(pos, 0, child);
      this.#indexDirty = true;
      if (nm) {
        if (!this.#nameIndex) this.#nameIndex = new Map<string, NameSlot>();
        this.#hasOverlap = true;
      }
    }

    if (this.#shouldEmit(DATA_ADDED)) {
      let key: string;
      if (!nm) {
        key = `#${pos}`;
      } else if (pos === n && !this.#indexDirty && this.#nameIndex) {
        const slot = this.#nameIndex.get(nm);
        key = slot === undefined || typeof slot === "number" ? nm : `${nm}#${slot.length - 1}`;
      } else {
        key = this.keyOf(child);
      }
      this.#emitChange(DATA_ADDED, "add", { key, index: pos, overlap: 0, value: child });
    }
    return true;
  }

  #insertBatch(batchList: readonly Data[], index: number): boolean {
    if (batchList.length === 0) return true;
    if (batchList.length === 1) return this.insert(batchList[0], index);
    for (const c of batchList) {
      if (!c || c === this || (c.#children && c.isAncestorOf(this))) return false;
    }
    for (const c of batchList) {
      if (c.#parent) c.#parent.take(c);
    }
    let children = this.#children;
    const n = children ? children.length : 0;
    const pos = index < 0 ? index + n + 1 : index;
    if (pos < 0 || pos > n) return false;

    if (!children) {
      children = [];
      this.#children = children;
    }
    if (pos === n) {
      for (let i = 0; i < batchList.length; i++) {
        const c = batchList[i];
        const gi = n + i;
        c.#parent = this;
        children.push(c);
        const nm = c.#name;
        if (nm) {
          if (!this.#nameIndex) {
            this.#nameIndex = new Map<string, NameSlot>();
          }
          if (!this.#indexDirty) {
            const map = this.#nameIndex;
            const slot = map.get(nm);
            if (slot === undefined) {
              map.set(nm, gi);
            } else {
              this.#hasOverlap = true;
              if (typeof slot === "number") map.set(nm, [slot, gi]);
              else slot.push(gi);
            }
          } else {
            this.#hasOverlap = true;
          }
        }
      }
    } else {
      for (const c of batchList) {
        c.#parent = this;
        if (c.#name) {
          if (!this.#nameIndex) this.#nameIndex = new Map<string, NameSlot>();
          this.#hasOverlap = true;
        }
      }
      children.splice(pos, 0, ...batchList);
      this.#indexDirty = true;
    }

    if (this.#shouldEmit(DATA_ADDED)) {
      const firstChild = batchList[0];
      const firstKey = firstChild.#name ? this.keyOf(firstChild) : `#${pos}`;
      this.#emitChange(DATA_ADDED, "add", {
        key: firstKey,
        index: pos,
        overlap: batchList.length - 1,
        value: firstChild,
      });
    }
    return true;
  }

  append(name?: string, overlap?: number): Data;
  append(overlap: number): Data;
  append(...args: [string?, number?] | [number]): Data {
    const name = typeof args[0] === "number" ? "" : (args[0] ?? "");
    const ov = typeof args[0] === "number" ? args[0] : (args[1] ?? 0);
    if (ov < 0) return null as unknown as Data;
    if (ov === 0) {
      const node = new Data(name);
      this.insert(node, -1);
      return node;
    }
    const batchNodes = new Array<Data>(1 + ov);
    for (let i = 0; i <= ov; i++) batchNodes[i] = new Data(name);
    this.insert(batchNodes, -1);
    return batchNodes[0];
  }

  take(target: Data | number | string, overlap: number = 0): Data | null {
    const children = this.#children;
    if (!children || children.length === 0) return null;
    const node = target instanceof Data ? target : this.child(target, overlap);
    if (!node || node.#parent !== this) return null;
    const lastIdx = children.length - 1;
    const pos = children[lastIdx] === node ? lastIdx : this.indexOf(node);
    if (pos < 0) return null;
    const need = this.#shouldEmit(DATA_REMOVED);
    const nm = node.#name;
    let key = "";
    if (need) {
      if (!nm) {
        key = `#${pos}`;
      } else if (!this.#hasOverlap) {
        key = nm;
      } else if (!this.#indexDirty && this.#nameIndex) {
        const slot = this.#nameIndex.get(nm);
        if (slot === undefined || typeof slot === "number") {
          key = nm;
        } else {
          const ov = slot.indexOf(pos);
          key = `${nm}#${ov < 0 ? 0 : ov}`;
        }
      } else {
        let total = 0;
        let rank = 0;
        for (let i = 0; i < children.length; i++) {
          if (children[i].#name === nm) {
            if (i === pos) rank = total;
            total++;
          }
        }
        key = total <= 1 ? nm : `${nm}#${rank}`;
      }
    }
    if (pos === lastIdx) {
      children.pop();
      if (!this.#indexDirty && this.#nameIndex && nm) {
        const slot = this.#nameIndex.get(nm);
        if (typeof slot === "number") {
          this.#nameIndex.delete(nm);
        } else if (Array.isArray(slot)) {
          slot.pop();
          if (slot.length === 1) this.#nameIndex.set(nm, slot[0]);
          else if (slot.length === 0) this.#nameIndex.delete(nm);
        }
      }
    } else {
      children.splice(pos, 1);
      this.#indexDirty = true;
    }
    node.#parent = null;
    if (children.length === 0) {
      this.#nameIndex?.clear();
      this.#indexDirty = false;
      this.#hasOverlap = false;
    }
    if (need) {
      this.#emitChange(DATA_REMOVED, "remove", { key, index: pos, overlap: 0, oldValue: node });
    }
    return node;
  }

  remove(target: Data | number | string, overlap?: number): boolean {
    if (typeof target === "string" && overlap === undefined) {
      if (target === "") return this.take(-1) !== null;
      const matches = this.children(target);
      if (matches.length === 0) return false;
      for (let i = matches.length - 1; i >= 0; i--) this.take(matches[i]);
      return true;
    }
    return this.take(target, overlap ?? 0) !== null;
  }

  erase(path: string): boolean {
    if (!path) return false;
    const node = this.find(path);
    if (!node || node === this || !node.#parent) return false;
    return node.#parent.take(node) !== null;
  }

  rm(target: Data | number | string): boolean {
    if (typeof target === "string" && (target.includes(PATH_SEP) || target.includes(KEY_SEP))) {
      return this.erase(target);
    }
    return this.remove(target);
  }

  /**
   * Reorder direct children in-place (emits a single DATA_REORDERED signal).
   * - `reorder(from, to)`: move child at `from` to final index `to` (negative indices supported).
   * - `reorder(order)`: array of indices, keys (`name`, `name#N`, `#N`), or child `Data` nodes
   *   (full or partial prefix; remaining children keep their relative order).
   */
  reorder(from: number, to: number): boolean;
  reorder(order: readonly (number | string | Data)[], keySep?: string): boolean;
  reorder(...args: [number, number] | [readonly (number | string | Data)[], string?]): boolean {
    const children = this.#children;
    if (!children || children.length <= 1) return false;
    const sz = children.length;

    if (typeof args[0] === "number") {
      const [rawFrom, rawTo] = args as [number, number];
      if (typeof rawTo !== "number" || !Number.isInteger(rawFrom) || !Number.isInteger(rawTo)) {
        return false;
      }
      const from = rawFrom < 0 ? rawFrom + sz : rawFrom;
      const to = rawTo < 0 ? rawTo + sz : rawTo;
      if (from < 0 || from >= sz || to < 0 || to >= sz || from === to) return false;
      const [item] = children.splice(from, 1);
      children.splice(to, 0, item);
      this.#indexDirty = true;
      if (this.#shouldEmit(DATA_REORDERED)) {
        this.#emitChange(DATA_REORDERED, "reorder", {});
      }
      return true;
    }

    const [order, keySep = KEY_SEP] = args as [readonly (number | string | Data)[], string?];
    if (!Array.isArray(order) || order.length === 0) return false;
    const used = new Uint8Array(sz);
    const next: Data[] = [];
    for (const entry of order) {
      let idx = -1;
      if (typeof entry === "number") {
        if (!Number.isInteger(entry)) continue;
        idx = entry < 0 ? entry + sz : entry;
      } else if (typeof entry === "string") {
        if (!entry) continue;
        const ch = this.#findKey(entry, keySep);
        if (ch) idx = this.indexOf(ch);
      } else if (entry instanceof Data) {
        idx = this.indexOf(entry);
      }
      if (idx >= 0 && idx < sz && !used[idx]) {
        used[idx] = 1;
        next.push(children[idx]);
      }
    }
    if (next.length === 0) return false;
    for (let i = 0; i < sz; i++) {
      if (!used[i]) next.push(children[i]);
    }
    let changed = false;
    for (let i = 0; i < sz; i++) {
      if (next[i] !== children[i]) {
        changed = true;
        break;
      }
    }
    if (!changed) return false;
    this.#children = next;
    this.#indexDirty = true;
    if (this.#shouldEmit(DATA_REORDERED)) {
      this.#emitChange(DATA_REORDERED, "reorder", {});
    }
    return true;
  }

  clear(): void {
    const children = this.#children;
    if (!children || children.length === 0) return;
    const cnt = children.length;
    for (const ch of children) ch.#parent = null;
    children.length = 0;
    this.#nameIndex?.clear();
    this.#indexDirty = false;
    this.#hasOverlap = false;
    if (this.#shouldEmit(DATA_REMOVED)) {
      this.#emitChange(DATA_REMOVED, "clear", { key: "#0", index: 0, overlap: cnt - 1 });
    }
  }

  // --- copy / native conversion / asset import ---

  #syncFrom(other: Data | Asset, copyFlags: number, depth: number): this {
    if (!other || (other as unknown) === this) return this;
    const doInsert = (copyFlags & COPY_INSERT) !== 0;
    const doRemove = (copyFlags & COPY_REMOVE) !== 0;
    const doUpdate = (copyFlags & COPY_UPDATE) !== 0;
    const doReplace = (copyFlags & COPY_REPLACE) !== 0;

    const [cc, nc] = other.capacity();
    // Asset.get() projects structural leaves as containers. Data stores only their capacity.
    const otherVal = !(other instanceof Data) && cc === 0 ? null : other.get();

    if (depth !== 0) {
      if (doRemove && this.#children && this.#children.length > 0) {
        const toRemove = pairNodes(this, other)
          .filter(([child, match]) => child.name() !== match?.name())
          .map(([child]) => child);
        if (toRemove.length === this.#children.length) {
          this.clear();
        } else {
          for (let i = toRemove.length - 1; i >= 0; i--) this.take(toRemove[i]);
        }
      }

      if (doInsert) {
        if (doRemove && doReplace && !this.#children?.length) {
          this.#children = this.#nameIndex = null;
        }
        this.reserve(cc, nc);
      }

      const nextDepth = depth < 0 ? -1 : depth - 1;
      for (const [srcChild, existing] of pairNodes(other, this as Data)) {
        const dstChild = existing ?? (doInsert ? this.append(srcChild.name()) : null);
        if (!dstChild) continue;
        dstChild.#syncFrom(srcChild, copyFlags, nextDepth);
      }
    }

    if (doReplace || this.#value === null) {
      if (doUpdate) this.update(otherVal);
      else this.set(otherVal);
    }
    return this;
  }

  copy(other: Data, copyFlags: number = COPY_DEFAULT, depth: number = -1): this {
    return this.#syncFrom(other, copyFlags, depth);
  }

  fromAsset(src: Asset, copyFlags: number = COPY_DEFAULT, depth: number = -1): this {
    return this.#syncFrom(src, copyFlags, depth);
  }

  toNative(depth: number = -1, autoIgnore: boolean = true): unknown {
    return nodeToNative(this, depth, autoIgnore);
  }

  fromNative(val: unknown, copyFlags: number = COPY_DEFAULT): this {
    return this.copy(nativeToData(this.#name, val), copyFlags);
  }

  // --- search & debug / REPL navigation ---

  search(pattern: string, options: SearchOptions = {}): string[] {
    return searchNodeTree<Data>(
      this,
      (n) => n.#name,
      (n) => n.#value,
      (n) => n.childEntries().map((e) => ({ key: e.key, child: e.data })),
      pattern,
      options
    );
  }

  dump(depth: number = -1, indent: number = 2): string {
    const rootLabel = this.#parent ? this.#parent.keyOf(this) : this.#name || "/";
    return formatTreeDump<Data>(
      this,
      rootLabel,
      (n) => n.#value,
      (n) => n.count(),
      (n) => n.childEntries().map((e) => ({ key: e.key, child: e.data })),
      depth,
      indent
    );
  }

  tree(depth: number = -1, indent: number = 2): string {
    return this.dump(depth, indent);
  }

  pwd(): string {
    return this.path();
  }

  /**
   * Filesystem-style navigation (unlike `find`/`at` which are pure subpath lookups):
   * - Leading `/` starts from `this.root()`
   * - `.` stays at current node
   * - `..` moves to `parent()` (staying at root when already at root)
   */
  cd(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data | null {
    return nodeCd<Data>(this, path, pathSep, keySep, (cur, seg, sep) => cur.#findKey(seg, sep));
  }

  up(levels: number = 1): Data | null {
    return levels <= 0 ? this : this.parent(levels);
  }

  mk(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data {
    return this.at(path, 0, pathSep, keySep);
  }

  mkPath(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data {
    return this.at(path, 0, pathSep, keySep);
  }

  cp(other: Data, copyFlags: number = COPY_DEFAULT, depth: number = -1): this {
    return this.copy(other, copyFlags, depth);
  }

  toString(): string {
    return nodeToString("Data", this);
  }

  [NODE_INSPECT](): string {
    return this.toString();
  }

  // --- signals & C++-aligned bubbling (`watch` / `watchAll(on, depth)`) ---

  isWatching(): boolean {
    return this.#watching;
  }

  watch(on: boolean = true): this {
    this.#watching = on;
    return this;
  }

  watchAll(on: boolean = true, depth: number = -1): this {
    this.#watching = on;
    if (depth !== 0 && this.#children) {
      const next = depth < 0 ? -1 : depth - 1;
      for (const ch of this.#children) ch.watchAll(on, next);
    }
    return this;
  }

  isSilent(): boolean {
    return this.#silent;
  }

  silent(on: boolean = true): this {
    this.#silent = on;
    return this;
  }

  silentAll(on: boolean = true, depth: number = -1): this {
    this.#silent = on;
    if (depth !== 0 && this.#children) {
      const next = depth < 0 ? -1 : depth - 1;
      for (const ch of this.#children) ch.silentAll(on, next);
    }
    return this;
  }

  on(signal: number, fn: Listener): Unsub {
    let map = this.#listeners;
    if (!map) {
      map = new Map<number, Listener[]>();
      this.#listeners = map;
    }
    let list = map.get(signal);
    if (!list) {
      list = [];
      map.set(signal, list);
    }
    list.push(fn);
    return () => {
      const curMap = this.#listeners;
      if (!curMap) return;
      const cur = curMap.get(signal);
      if (!cur) return;
      const idx = cur.indexOf(fn);
      if (idx >= 0) {
        cur.splice(idx, 1);
        if (cur.length === 0) {
          curMap.delete(signal);
          if (curMap.size === 0) this.#listeners = null;
        }
      }
    };
  }

  connect(signal: number, fn: Listener): Unsub {
    return this.on(signal, fn);
  }

  /**
   * Wait for or subscribe to a single occurrence of a signal (defaults to `DATA_CHANGED`).
   * - `await node.once()` / `await node.once(DATA_ADDED)` -> returns `Promise<DataEvent>`
   * - `node.once(fn)` / `node.once(DATA_ADDED, fn)` -> registers one-shot listener & returns `Unsub`
   */
  once(signal?: number): Promise<DataEvent>;
  once(fn: Listener): Unsub;
  once(signal: number, fn: Listener): Unsub;
  once(...args: [number?] | [Listener] | [number, Listener]): Promise<DataEvent> | Unsub {
    if (typeof args[0] === "function") {
      const cb = args[0];
      const unsub = this.on(DATA_CHANGED, (ev) => {
        unsub();
        cb(ev);
      });
      return unsub;
    }
    const signal = args[0] ?? DATA_CHANGED;
    const fn = args[1];
    if (typeof fn === "function") {
      const unsub = this.on(signal, (ev) => {
        unsub();
        fn(ev);
      });
      return unsub;
    }
    return new Promise<DataEvent>((resolve) => {
      const unsub = this.on(signal, (ev) => {
        unsub();
        resolve(ev);
      });
    });
  }

  onChanged(fn: Listener): Unsub {
    return this.on(DATA_CHANGED, fn);
  }

  onAdded(fn: Listener): Unsub {
    return this.on(DATA_ADDED, fn);
  }

  onRemoved(fn: Listener): Unsub {
    return this.on(DATA_REMOVED, fn);
  }

  onReordered(fn: Listener): Unsub {
    return this.on(DATA_REORDERED, fn);
  }

  onActivated(fn: Listener): Unsub {
    return this.on(DATA_ACTIVATED, fn);
  }

  trigger(signal: number = DATA_CHANGED): void {
    if (this.#shouldEmit(signal)) {
      this.#emitChange(signal, "trigger", { value: this.#value, oldValue: this.#value });
    }
  }

  #shouldEmit(signal: number): boolean {
    if (this.#silent) return false;
    if (this.#listeners !== null && this.#listeners.has(signal)) return true;
    // Aligned with C++: mutations only bubble via activate() when THIS node is watching!
    if (!this.#watching) return false;
    let cur: Data | null = this;
    while (cur !== null) {
      if (cur.#silent) return false;
      if (cur.#listeners !== null && cur.#listeners.has(DATA_ACTIVATED)) return true;
      const p: Data | null = cur.#parent;
      if (!p || !p.#watching) break;
      cur = p;
    }
    return false;
  }

  activate(signal: number, source?: Data, event?: DataEvent): void {
    if (this.#silent) return;
    const src = source ?? this;
    let ev = event;
    if (this.#listeners !== null && this.#listeners.has(DATA_ACTIVATED)) {
      if (!ev) {
        ev = {
          signal,
          source: src,
          target: this,
          path: src.path(),
          op: "activate",
          value: src.#value,
          key: "",
          index: -1,
          overlap: 0,
          origin: currentOriginValue,
        };
      }
      this.#dispatch(DATA_ACTIVATED, ev);
    }
    const p = this.#parent;
    if (p !== null && p.#watching) {
      p.activate(signal, src, ev);
    }
  }

  #dispatch(signal: number, ev: DataEvent): void {
    if (this.#listeners === null) return;
    const list = this.#listeners.get(signal);
    if (!list || list.length === 0) return;
    for (const fn of [...list]) fn(ev);
  }

  #emitChange(
    signal: number,
    op: string,
    extra: Partial<Pick<DataEvent, "value" | "oldValue" | "key" | "index" | "overlap">>
  ): void {
    if (this.#silent) return;
    const ev: DataEvent = {
      signal,
      source: this,
      target: this,
      path: this.path(),
      op,
      value: extra.value,
      oldValue: extra.oldValue,
      key: extra.key ?? "",
      index: extra.index ?? -1,
      overlap: extra.overlap ?? 0,
      origin: currentOriginValue,
    };
    this.#dispatch(signal, ev);
    if (this.#watching) {
      this.activate(signal, this, ev);
    }
  }
}

function pairNodes<S extends Data | Asset, T extends Data | Asset>(
  source: S,
  target: T
): Array<[S, T | null]> {
  const seen = new Map<string, number>();
  const out: Array<[S, T | null]> = [];
  let index = 0;
  for (const child of source as Iterable<S>) {
    const name = child.name();
    if (!name) {
      out.push([child, target.child(index) as T | null]);
    } else {
      const overlap = seen.get(name) ?? 0;
      seen.set(name, overlap + 1);
      out.push([child, target.child(name, overlap) as T | null]);
    }
    index++;
  }
  return out;
}

// A unique name and the first occurrence of a repeated name have the same identity.
export function pairChildren(source: Data, target: Data): Array<[Data, Data | null]> {
  return pairNodes(source, target);
}

function nativeToData(name: string, obj: unknown): Data {
  const node = new Data(name);
  if (Array.isArray(obj)) {
    node.reserve(obj.length);
    for (const item of obj) node.insert(nativeToData("", item));
  } else if (obj !== null && typeof obj === "object" && !(obj instanceof Uint8Array)) {
    const entries = Object.entries(obj as Record<string, unknown>);
    node.reserve(entries.length, entries.length);
    for (const [k, v] of entries) {
      if (k === "_value") {
        node.set(v === undefined ? null : v);
      } else if (k === "") {
        if (Array.isArray(v)) {
          for (const elem of v) node.insert(nativeToData("", elem));
        }
      } else {
        node.insert(nativeToData(k, v));
      }
    }
  } else {
    node.set(obj === undefined ? null : obj);
  }
  return node;
}

// --- Global Data root & ve.d(path) shortcut ---

let globalRoot = new Data("");

export const data = {
  root(): Data {
    return globalRoot;
  },
  reset(): Data {
    globalRoot = new Data("");
    return globalRoot;
  },
};

export function d(path?: string): Data;
export function d(path: string, autoCreate: true): Data;
export function d(path: string, autoCreate: false): Data | null;
export function d(path: string = "", autoCreate: boolean = true): Data | null {
  if (!path) return globalRoot;
  return autoCreate ? globalRoot.at(path) : globalRoot.find(path);
}
