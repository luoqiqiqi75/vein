/**
 * Independent VE Schema layer for cross-language serialization (C++ / Python / JS).
 *
 * Aligned with C++ cpp/include/ve/core/schema.h:
 *   - schema.fromData(fmt, node, opts?)
 *   - schema.fromAsset(fmt, node, opts?)
 *   - schema.fromNode(fmt, node, opts?)
 *   - schema.toData(fmt, node, raw, copyFlags?)
 *   - schema.toAsset(fmt, raw, opts?)
 *   - schema.register(name, formatHandler)
 *
 * Built-in formats (zero third-party dependencies):
 *   - "json" : aligns with C++ schema::JsonS
 *   - "bin"  : byte-for-byte unified with C++ schema::BinS and ve::Asset
 *              (VEBN v1 flat indexed binary tree, optional transparent RFC 1952 GZIP)
 *   - "xml"  : aligns with C++ schema::XmlS (`@attr` children <-> XML attributes, value <-> text)
 *   - "md"   : aligns with C++ schema::MdS (ATX headings <-> child hierarchy, `_title` / `_level`)
 */

import { Asset } from "./asset.js";
import { decodeBinRecords, encodeBinTree } from "./bin-format.js";
import { COPY_DEFAULT, Data } from "./data.js";
import {
  type MdSchemaOptions,
  type XmlSchemaOptions,
  exportMdTree,
  exportXmlTree,
  importMdTree,
  importXmlTree,
} from "./text-formats.js";

export type { MdSchemaOptions, XmlSchemaOptions } from "./text-formats.js";

const textDecoder = new TextDecoder();

export interface SchemaFormat<T = unknown, O = Record<string, unknown>> {
  fromData(node: Data, opts?: O): T;
  toData(node: Data, raw: T, copyFlags?: number): boolean;
  fromAsset?(node: Asset, opts?: O): T;
  toAsset?(raw: T, opts?: O): Asset | null;
}

export interface JsonSchemaOptions {
  indent?: number;
  depth?: number;
  autoIgnore?: boolean;
}

class JsonFormat implements SchemaFormat<string, JsonSchemaOptions> {
  #export(node: Data | Asset, opts: JsonSchemaOptions = {}): string {
    const val = node.toNative(opts.depth ?? -1, opts.autoIgnore ?? true);
    const indent = opts.indent ?? 2;
    return indent > 0 ? JSON.stringify(val, null, indent) : JSON.stringify(val);
  }

  fromData(node: Data, opts: JsonSchemaOptions = {}): string {
    return this.#export(node, opts);
  }

  fromAsset(node: Asset, opts: JsonSchemaOptions = {}): string {
    return this.#export(node, opts);
  }

  toData(node: Data, raw: string | Uint8Array, copyFlags: number = COPY_DEFAULT): boolean {
    try {
      const text = typeof raw === "string" ? raw : textDecoder.decode(raw);
      node.fromNative(JSON.parse(text), copyFlags);
      return true;
    } catch {
      return false;
    }
  }

  toAsset(raw: string | Uint8Array): Asset | null {
    try {
      const text = typeof raw === "string" ? raw : textDecoder.decode(raw);
      return Asset.fromNative(JSON.parse(text));
    } catch {
      return null;
    }
  }
}

export interface BinSchemaOptions {
  autoIgnore?: boolean;
  compress?: boolean;
  checksum?: boolean;
}

function binEncodeValue(node: Data | Asset, autoIgnore: boolean): unknown {
  const val = node.get();
  if (val !== null || !(node instanceof Data)) return val;
  for (const c of node) {
    if (autoIgnore && c.name().startsWith("_")) continue;
    return null;
  }
  const [cc, nc] = node.capacity();
  if (nc >= 0) return {};
  if (cc >= 0) return [];
  return null;
}

class BinFormat implements SchemaFormat<Uint8Array, BinSchemaOptions> {
  #export(node: Data | Asset, opts: BinSchemaOptions = {}): Uint8Array {
    const autoIgnore = opts.autoIgnore ?? true;
    return encodeBinTree<Data | Asset>(
      node,
      (n) => n.name(),
      (n) => binEncodeValue(n, autoIgnore),
      (n) => n.children(),
      {
        autoIgnore,
        compress: opts.compress ?? false,
        checksum: opts.checksum ?? false,
      }
    );
  }

  fromData(node: Data, opts: BinSchemaOptions = {}): Uint8Array {
    return this.#export(node, opts);
  }

  fromAsset(node: Asset, opts: BinSchemaOptions = {}): Uint8Array {
    return this.#export(node, opts);
  }

  toData(
    node: Data,
    raw: Uint8Array | ArrayBuffer,
    copyFlags: number = COPY_DEFAULT
  ): boolean {
    let records;
    try {
      records = decodeBinRecords(raw);
    } catch {
      return false;
    }
    if (records.length === 0) return false;

    const built = new Array<Data>(records.length);
    for (let idx = records.length - 1; idx >= 0; idx--) {
      const rec = records[idx];
      let val = rec.value;
      const cur = new Data(rec.name);
      if (
        rec.childCount === 0 &&
        val !== null &&
        typeof val === "object" &&
        !(val instanceof Uint8Array)
      ) {
        if (Array.isArray(val) && val.length === 0) {
          cur.reserve(0);
          val = null;
        } else if (!Array.isArray(val) && Object.keys(val).length === 0) {
          cur.reserve(0, 0);
          val = null;
        }
      }
      if (val !== null && val !== undefined) cur.set(val);
      if (rec.childCount > 0) {
        const ch = new Array<Data>(rec.childCount);
        for (let i = 0; i < rec.childCount; i++) {
          ch[i] = built[rec.childStart + i];
        }
        cur.insert(ch);
      }
      built[idx] = cur;
    }

    node.copy(built[0], copyFlags);
    return true;
  }

  toAsset(raw: Uint8Array | ArrayBuffer): Asset | null {
    try {
      return Asset.fromBytes(raw);
    } catch {
      return null;
    }
  }
}

class XmlFormat implements SchemaFormat<string, XmlSchemaOptions> {
  fromData(node: Data, opts: XmlSchemaOptions = {}): string {
    return exportXmlTree(node, opts);
  }

  fromAsset(node: Asset, opts: XmlSchemaOptions = {}): string {
    return exportXmlTree(node, opts);
  }

  toData(node: Data, raw: string | Uint8Array, copyFlags: number = COPY_DEFAULT): boolean {
    const text = typeof raw === "string" ? raw : textDecoder.decode(raw);
    return importXmlTree(node, text, copyFlags);
  }

  toAsset(raw: string | Uint8Array, opts: XmlSchemaOptions = {}): Asset | null {
    const tmp = new Data("");
    if (!this.toData(tmp, raw)) return null;
    return Asset.fromData(tmp, opts.autoIgnore ?? false);
  }
}

class MdFormat implements SchemaFormat<string, MdSchemaOptions> {
  fromData(node: Data, opts: MdSchemaOptions = {}): string {
    return exportMdTree(node, opts);
  }

  fromAsset(node: Asset, opts: MdSchemaOptions = {}): string {
    return exportMdTree(node, opts);
  }

  toData(node: Data, raw: string | Uint8Array, copyFlags: number = COPY_DEFAULT): boolean {
    const text = typeof raw === "string" ? raw : textDecoder.decode(raw);
    return importMdTree(node, text, copyFlags);
  }

  toAsset(raw: string | Uint8Array, opts: MdSchemaOptions = {}): Asset | null {
    const tmp = new Data("");
    if (!this.toData(tmp, raw)) return null;
    return Asset.fromData(tmp, opts.autoIgnore ?? false);
  }
}

export class SchemaRegistry {
  #formats = new Map<string, SchemaFormat<any, any>>();

  constructor() {
    this.register("json", new JsonFormat());
    this.register("bin", new BinFormat());
    this.register("xml", new XmlFormat());
    this.register("md", new MdFormat());
  }

  register(name: string, fmt: SchemaFormat<any, any>): void {
    this.#formats.set(name.toLowerCase(), fmt);
  }

  has(name: string): boolean {
    return this.#formats.has(name.toLowerCase());
  }

  formats(): string[] {
    return [...this.#formats.keys()].sort();
  }

  fromData<T = unknown>(name: string, node: Data, opts?: Record<string, unknown>): T {
    const fmt = this.#formats.get(name.toLowerCase());
    if (!fmt) throw new Error(`Unknown schema format: ${name}`);
    return fmt.fromData(node, opts) as T;
  }

  fromAsset<T = unknown>(name: string, node: Asset, opts?: Record<string, unknown>): T {
    const fmt = this.#formats.get(name.toLowerCase());
    if (!fmt) throw new Error(`Unknown schema format: ${name}`);
    if (fmt.fromAsset) return fmt.fromAsset(node, opts) as T;
    return fmt.fromData(node.toData(), opts) as T;
  }

  fromNode<T = unknown>(name: string, node: Data | Asset, opts?: Record<string, unknown>): T {
    return node instanceof Asset ? this.fromAsset<T>(name, node, opts) : this.fromData<T>(name, node, opts);
  }

  toData(name: string, node: Data, raw: unknown, copyFlags: number = COPY_DEFAULT): boolean {
    const fmt = this.#formats.get(name.toLowerCase());
    if (!fmt) throw new Error(`Unknown schema format: ${name}`);
    return fmt.toData(node, raw, copyFlags);
  }

  toAsset(name: string, raw: unknown, opts?: Record<string, unknown>): Asset | null {
    const fmt = this.#formats.get(name.toLowerCase());
    if (!fmt) throw new Error(`Unknown schema format: ${name}`);
    if (fmt.toAsset) return fmt.toAsset(raw, opts);
    const tmp = new Data("");
    return fmt.toData(tmp, raw) ? Asset.fromData(tmp) : null;
  }
}

export const schema = new SchemaRegistry();
