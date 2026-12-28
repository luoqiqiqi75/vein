/**
 * Pure TypeScript VE Command & Version Factory layer — aligned with C++ `ve/factory/*`:
 *   - Static command instructions live in immutable Asset shards under `asset:/ve/factory/cmd/...`
 *     (mounted via `cmd.mount(pack)` / `cmd.mount(key, pack)`).
 *   - Ad-hoc metadata passed to `reg`/`update` or edited live lives on `Data`
 *     (`d("ve/factory/cmd/<path>/instruction/...")`) and overlays on top of Asset.
 *   - `unreg` cleans Data only and never mutates Asset.
 *   - Registered versions live on `d("ve/factory/version/<path>")`.
 */

import { Asset, AssetMountTable, asset as globalAsset } from "./asset.js";
import { COPY_STRICT, Data, batch, data as globalData, type Unsub } from "./data.js";

export const CMD_SEP = ".";

export class Result<T = unknown> {
  static readonly SUCCESS = 0;
  static readonly FAILED = -1;
  static readonly ACCEPTED = 1;

  constructor(
    public code: number = Result.SUCCESS,
    public message: string = "",
    public data: T = null as T
  ) {}

  isSuccess(): boolean {
    return this.code === Result.SUCCESS;
  }

  isError(): boolean {
    return this.code < 0;
  }

  isAccepted(): boolean {
    return this.code > 0;
  }

  static ok<T = unknown>(data: T = null as T, message: string = ""): Result<T> {
    return new Result(Result.SUCCESS, message, data);
  }

  static fail<T = unknown>(
    message: string = "",
    code: number = Result.FAILED,
    data: T = null as T
  ): Result<T> {
    return new Result(code < 0 ? code : Result.FAILED, message, data);
  }

  static accept<T = unknown>(
    message: string = "",
    code: number = Result.ACCEPTED,
    data: T = null as T
  ): Result<T> {
    return new Result(code > 0 ? code : Result.ACCEPTED, message, data);
  }

  toJSON(): Record<string, unknown> {
    const out: Record<string, unknown> = { code: this.code };
    if (this.message) out.message = this.message;
    if (this.data !== null && this.data !== undefined) out.data = this.data;
    return out;
  }
}

export interface CommandMeta {
  name: string;
  description: string;
  usage?: string;
  input_schema: Record<string, unknown>;
  output_schema: Record<string, unknown>;
  origin: string;
  definitions?: Record<string, unknown>;
}

export interface CommandRegOptions {
  desc?: string;
  description?: string;
  usage?: string;
  input_schema?: Record<string, unknown>;
  output_schema?: Record<string, unknown>;
  raw?: boolean;
}

export type CommandParams = Record<string, unknown> | unknown[];
export type CommandHandler<P = Record<string, any>> = (params: P) => unknown | Promise<unknown>;
export type RawCommandHandler = (ctx: Data, input: Data, output: Data) => unknown | Promise<unknown>;
export type BatchCommandItem =
  | { cmd: string; params?: CommandParams }
  | [cmd: string, params?: CommandParams];

/** @internal */
export type _RemoteRunner = (key: string, params: CommandParams) => Promise<Result>;

interface LocalEntry {
  fn: CommandHandler<any> | RawCommandHandler;
  raw: boolean;
}

/** @internal */
export let _regRemoteCommand!: (
  reg: CommandRegistry,
  meta: CommandMeta,
  origin: string,
  runner: _RemoteRunner
) => void;
/** @internal */
export let _unregRemoteCommand!: (reg: CommandRegistry, name: string, origin?: string) => void;
/** @internal */
export let _clearRemoteOrigin!: (reg: CommandRegistry, origin: string) => void;
/** @internal */
export let _setRemoteFallback!: (reg: CommandRegistry, origin: string, runner: _RemoteRunner) => void;
/** @internal */
export let _listCommandMeta!: (reg: CommandRegistry, localOnly?: boolean) => CommandMeta[];

function keyToPath(key: string): string {
  return key
    .replaceAll(CMD_SEP, "/")
    .split("/")
    .filter(Boolean)
    .join("/");
}

function isPlainObject(v: unknown): v is Record<string, unknown> {
  return v !== null && typeof v === "object" && !Array.isArray(v) && !(v instanceof Uint8Array);
}

function resolveAssetSchema(
  schema: Asset | null,
  root: Asset | null,
  depth: number = 8
): Asset | null {
  if (!schema || depth <= 0) return schema;
  if (schema.find("properties")) return schema;
  const ref = schema.get("$ref");
  if (typeof ref !== "string" || !ref.startsWith("#/") || !root) return schema;
  const target = root.find(ref.slice(2));
  if (!target) return schema;
  return resolveAssetSchema(target, root, depth - 1);
}

function collectLocalRefs(node: unknown, queue: string[], seen: Set<string>): void {
  if (Array.isArray(node)) {
    for (const item of node) collectLocalRefs(item, queue, seen);
    return;
  }
  if (!isPlainObject(node)) return;
  const ref = node.$ref;
  if (typeof ref === "string" && ref.startsWith("#/") && ref.length > 2) {
    const p = ref.slice(2);
    if (!seen.has(p)) {
      seen.add(p);
      queue.push(p);
    }
  }
  for (const [k, v] of Object.entries(node)) {
    if (k !== "$ref") collectLocalRefs(v, queue, seen);
  }
}

function setNestedPath(target: Record<string, unknown>, path: string, value: unknown): void {
  const parts = path.split("/").filter(Boolean);
  if (parts.length === 0) return;
  let cur = target;
  for (let i = 0; i < parts.length - 1; i++) {
    const seg = parts[i];
    if (!isPlainObject(cur[seg])) cur[seg] = {};
    cur = cur[seg] as Record<string, unknown>;
  }
  cur[parts[parts.length - 1]] = value;
}

export class CommandRegistry {
  #rootGetter: () => Data;
  #assets: AssetMountTable;
  #local = new Map<string, LocalEntry>();
  #remote = new Map<string, Map<string, { meta: Partial<CommandMeta>; origin: string; runner: _RemoteRunner }>>();
  #fallbacks = new Map<string, _RemoteRunner>();
  #listeners: Array<(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta) => void> = [];

  static {
    _regRemoteCommand = (reg, meta, origin, runner) => reg.#regRemote(meta, origin, runner);
    _unregRemoteCommand = (reg, name, origin) => reg.#unregRemote(name, origin);
    _clearRemoteOrigin = (reg, origin) => reg.#clearRemoteOrigin(origin);
    _setRemoteFallback = (reg, origin, runner) => reg.#fallbacks.set(origin, runner);
    _listCommandMeta = (reg, localOnly = false) => reg.#listMeta(localOnly);
  }

  constructor(
    rootGetter: () => Data = globalData.root,
    assets: AssetMountTable = globalAsset
  ) {
    this.#rootGetter = rootGetter;
    this.#assets = assets;
    this.#registerBuiltins();
  }

  #registerBuiltins(): void {
    this.reg("search", (params: CommandParams) => this.#search(params), "Search the data tree");
  }

  // --- Immutable Asset instruction namespace (`asset:/ve/factory/cmd/...`) ---

  assetPath(key?: string): string {
    if (!key) return "ve/factory/cmd";
    const sub = keyToPath(key);
    return sub ? `ve/factory/cmd/${sub}` : "ve/factory/cmd";
  }

  mount(pack: Asset): boolean;
  mount(key: string, pack: Asset): boolean;
  mount(a: Asset | string, b?: Asset): boolean {
    if (a instanceof Asset) {
      return this.#assets.mount(this.assetPath(), a);
    }
    return b ? this.#assets.mount(this.assetPath(a), b) : false;
  }

  unmount(key?: string): boolean {
    return this.#assets.unmount(this.assetPath(key));
  }

  #factoryRoot(create: boolean = true): Data | null {
    const root = this.#rootGetter();
    return create ? root.at("ve/factory/cmd") : root.find("ve/factory/cmd");
  }

  #readAssetInstruction(key: string): Record<string, unknown> | null {
    const instr = this.#assets.find(`${this.assetPath(key)}/instruction`);
    if (!instr) return null;
    const shardRoot = instr.root();
    const raw = instr.toNative(-1, false);
    const out: Record<string, unknown> = isPlainObject(raw) ? { ...raw } : {};

    for (const slot of ["input_schema", "output_schema"] as const) {
      const slotNode = instr.find(slot);
      if (slotNode) {
        const resolved = resolveAssetSchema(slotNode, shardRoot);
        if (resolved) out[slot] = resolved.toNative(-1, false);
      }
    }

    const queue: string[] = [];
    const seen = new Set<string>();
    collectLocalRefs(out.input_schema, queue, seen);
    collectLocalRefs(out.output_schema, queue, seen);
    for (let i = 0; i < queue.length; i++) {
      const p = queue[i];
      const target = shardRoot.find(p);
      if (!target) continue;
      const val = target.toNative(-1, false);
      setNestedPath(out, p, val);
      collectLocalRefs(val, queue, seen);
    }
    return out;
  }

  #syncDataNode(
    key: string,
    origin: string,
    opts?: CommandRegOptions | Partial<CommandMeta>,
    resetInstruction: boolean = false
  ): void {
    const fRoot = this.#factoryRoot(true)!;
    const relPath = keyToPath(key);
    const desc =
      opts && "description" in opts && opts.description !== undefined
        ? opts.description
        : opts && "desc" in opts && opts.desc !== undefined
          ? opts.desc
          : undefined;
    const usage = opts?.usage;
    const inSchema = opts?.input_schema;
    const outSchema = opts?.output_schema;
    const hasFields =
      desc !== undefined ||
      usage !== undefined ||
      inSchema !== undefined ||
      outSchema !== undefined;

    batch(() => {
      const node = fRoot.at(relPath);
      node.update(origin);
      if (resetInstruction && !hasFields) {
        node.erase("instruction");
        return;
      }
      if (!hasFields) return;
      if (resetInstruction) node.erase("instruction");
      const inst = node.at("instruction");
      if (desc !== undefined) inst.update("description", desc);
      if (usage !== undefined) inst.update("usage", usage);
      if (inSchema !== undefined) inst.at("input_schema").fromNative(inSchema, COPY_STRICT);
      if (outSchema !== undefined) inst.at("output_schema").fromNative(outSchema, COPY_STRICT);
    });
  }

  #removeFromData(name: string): void {
    const fRoot = this.#factoryRoot(false);
    if (!fRoot) return;
    const relPath = keyToPath(name);
    const target = fRoot.find(relPath);
    if (!target) return;
    batch(() => {
      target.update(null);
      target.erase("instruction");
      let parent: Data | null = target;
      while (parent && parent !== fRoot && parent.empty() && parent.get() === null) {
        const up = parent.parent();
        up?.take(parent);
        parent = up;
      }
    });
  }

  #notify(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta): void {
    for (const fn of [...this.#listeners]) fn(op, name, meta);
  }

  onChange(fn: (op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta) => void): Unsub {
    this.#listeners.push(fn);
    return () => {
      const idx = this.#listeners.indexOf(fn);
      if (idx >= 0) this.#listeners.splice(idx, 1);
    };
  }

  // --- CRUD ---

  reg<P = Record<string, any>>(
    key: string,
    fn: CommandHandler<P>,
    opts?: (Omit<CommandRegOptions, "raw"> & { raw?: false }) | string
  ): this;
  reg(key: string, fn: RawCommandHandler, opts: CommandRegOptions & { raw: true }): this;
  reg<P = Record<string, any>>(
    key: string,
    fn: CommandHandler<P> | RawCommandHandler,
    opts?: CommandRegOptions | string
  ): this {
    const options: CommandRegOptions =
      typeof opts === "string" ? { description: opts } : (opts ?? {});
    const existed = this.#local.has(key);
    this.#local.set(key, {
      fn: fn as CommandHandler<any> | RawCommandHandler,
      raw: Boolean(options.raw),
    });
    this.#syncDataNode(key, "local", options, existed);
    this.#notify(existed ? "update" : "reg", key, this.describe(key) ?? undefined);
    return this;
  }

  update<P = Record<string, any>>(
    key: string,
    fn?: CommandHandler<P> | RawCommandHandler,
    opts: CommandRegOptions | string = {}
  ): boolean {
    const options: CommandRegOptions = typeof opts === "string" ? { description: opts } : opts;
    const existing = this.#local.get(key);
    if (!existing) {
      if (!fn) return false;
      this.reg(key, fn as CommandHandler<P>, options as Omit<CommandRegOptions, "raw">);
      return true;
    }
    this.#local.set(key, {
      fn: (fn as CommandHandler<any> | RawCommandHandler) ?? existing.fn,
      raw: options.raw ?? existing.raw,
    });
    this.#syncDataNode(key, "local", options, false);
    this.#notify("update", key, this.describe(key) ?? undefined);
    return true;
  }

  unreg(key: string): boolean {
    if (!this.#local.delete(key)) return false;
    const rem = this.#pickRemote(key);
    if (rem) this.#syncDataNode(key, rem.origin, rem.meta, true);
    else this.#removeFromData(key);
    this.#notify("unreg", key);
    return true;
  }

  // --- internal remote peer mirroring ---

  #pickRemote(
    key: string
  ): { meta: Partial<CommandMeta>; origin: string; runner: _RemoteRunner } | undefined {
    const byOrigin = this.#remote.get(key);
    if (!byOrigin || byOrigin.size === 0) return undefined;
    for (const v of byOrigin.values()) return v;
    return undefined;
  }

  #regRemote(meta: CommandMeta, origin: string, runner: _RemoteRunner): void {
    const stored: Partial<CommandMeta> = {
      name: meta.name,
      ...(meta.description !== undefined ? { description: meta.description } : {}),
      ...(meta.usage !== undefined ? { usage: meta.usage } : {}),
      ...(meta.input_schema !== undefined ? { input_schema: meta.input_schema } : {}),
      ...(meta.output_schema !== undefined ? { output_schema: meta.output_schema } : {}),
      origin,
    };
    let byOrigin = this.#remote.get(meta.name);
    const existed = Boolean(byOrigin && byOrigin.size > 0);
    if (!byOrigin) {
      byOrigin = new Map();
      this.#remote.set(meta.name, byOrigin);
    }
    byOrigin.set(origin, { meta: stored, origin, runner });
    if (!this.#local.has(meta.name)) this.#syncDataNode(meta.name, origin, stored, true);
    this.#notify(existed ? "update" : "reg", meta.name, this.describe(meta.name) ?? undefined);
  }

  #unregRemote(name: string, origin?: string): void {
    const byOrigin = this.#remote.get(name);
    if (!byOrigin) return;
    if (origin !== undefined) {
      if (!byOrigin.delete(origin)) return;
      if (byOrigin.size > 0) {
        if (!this.#local.has(name)) {
          const next = this.#pickRemote(name);
          if (next) this.#syncDataNode(name, next.origin, next.meta, true);
        }
        return;
      }
    }
    this.#remote.delete(name);
    if (!this.#local.has(name)) this.#removeFromData(name);
    this.#notify("unreg", name);
  }

  #clearRemoteOrigin(origin: string): void {
    this.#fallbacks.delete(origin);
    for (const [k, byOrigin] of [...this.#remote.entries()]) {
      if (byOrigin.has(origin)) this.#unregRemote(k, origin);
    }
  }

  #listMeta(localOnly: boolean = false): CommandMeta[] {
    return this.keys("", localOnly)
      .map((k) => this.describe(k))
      .filter((m): m is CommandMeta => m !== null);
  }

  // --- introspection ---

  has(key: string, localOnly = false): boolean {
    return this.#local.has(key) || (!localOnly && this.#pickRemote(key) !== undefined);
  }

  keys(prefix: string = "", localOnly: boolean = false): string[] {
    const set = new Set<string>(this.#local.keys());
    if (!localOnly) {
      for (const [k, byOrigin] of this.#remote.entries()) {
        if (byOrigin.size > 0) set.add(k);
      }
    }
    const sorted = [...set].sort();
    return prefix ? sorted.filter((k) => k.startsWith(prefix)) : sorted;
  }

  /**
   * Read effective command metadata:
   *   1. Static immutable Asset instruction at `asset:/ve/factory/cmd/<path>/instruction`
   *      (with local `#/definitions/...` `$ref` expanded) as base.
   *   2. Ad-hoc Data fields at `d("ve/factory/cmd/<path>/instruction")` overlaid on top.
   */
  describe(key: string): CommandMeta | null {
    const isLocal = this.#local.has(key);
    const rem = isLocal ? undefined : this.#pickRemote(key);
    if (!isLocal && !rem) return null;

    const assetInst = this.#readAssetInstruction(key);
    const fRoot = this.#factoryRoot(false);
    const node = fRoot?.find(keyToPath(key));
    const dataInst = node?.find("instruction");

    const dataDesc = dataInst?.find("description")?.get();
    const assetDesc = assetInst?.description;
    const description =
      typeof dataDesc === "string"
        ? dataDesc
        : typeof assetDesc === "string"
          ? assetDesc
          : (rem?.meta.description ?? "");

    const dataUsage = dataInst?.find("usage")?.get();
    const assetUsage = assetInst?.usage;
    const usage =
      typeof dataUsage === "string" && dataUsage
        ? dataUsage
        : typeof assetUsage === "string" && assetUsage
          ? assetUsage
          : rem?.meta.usage;

    const dataIn = dataInst?.find("input_schema")?.toNative();
    const assetIn = assetInst?.input_schema;
    const input_schema = isPlainObject(dataIn)
      ? dataIn
      : isPlainObject(assetIn)
        ? assetIn
        : isPlainObject(rem?.meta.input_schema)
          ? rem.meta.input_schema
          : { type: "object", properties: {} };

    const dataOut = dataInst?.find("output_schema")?.toNative();
    const assetOut = assetInst?.output_schema;
    const output_schema = isPlainObject(dataOut)
      ? dataOut
      : isPlainObject(assetOut)
        ? assetOut
        : isPlainObject(rem?.meta.output_schema)
          ? rem.meta.output_schema
          : { type: "object" };

    const dataDefs = dataInst?.find("definitions")?.toNative();
    const assetDefs = assetInst?.definitions;
    const definitions = isPlainObject(dataDefs)
      ? dataDefs
      : isPlainObject(assetDefs)
        ? assetDefs
        : undefined;

    const liveOrigin = node?.get();
    const origin =
      typeof liveOrigin === "string"
        ? liveOrigin
        : isLocal
          ? "local"
          : (rem?.origin ?? "remote");

    return {
      name: key,
      description,
      ...(usage ? { usage } : {}),
      input_schema,
      output_schema,
      ...(definitions ? { definitions } : {}),
      origin,
    };
  }

  clear(): void {
    this.#local.clear();
    this.#remote.clear();
    this.#fallbacks.clear();
    const root = this.#rootGetter();
    root.erase("ve/factory/cmd");
    this.#registerBuiltins();
  }

  // --- execution ---

  // A server must never forward incoming commands to another connected peer.
  async runLocal<T = unknown>(key: string, params: CommandParams = {}): Promise<Result<T>> {
    const local = this.#local.get(key);
    if (local) return this.#runLocal<T>(local, params);
    return Result.fail<T>("command not found: " + key, -3);
  }

  async run<T = unknown>(key: string, params: CommandParams = {}): Promise<Result<T>> {
    if (this.#local.has(key)) return this.runLocal<T>(key, params);
    const runners = new Map<string, _RemoteRunner>();
    this.#remote.get(key)?.forEach(({ runner }, origin) => runners.set(origin, runner));
    for (const [origin, runner] of this.#fallbacks) {
      if (!runners.has(origin)) runners.set(origin, runner);
    }
    let result: Result<T> | undefined;
    for (const runner of runners.values()) {
      result = (await runner(key, params)) as Result<T>;
      if (result.code !== -3) return result;
    }
    return result ?? this.runLocal<T>(key, params);
  }

  async batch(items: readonly BatchCommandItem[]): Promise<Result[]> {
    const results: Result[] = [];
    for (const item of items) {
      const key = Array.isArray(item) ? item[0] : item.cmd;
      const params = (Array.isArray(item) ? item[1] : item.params) ?? {};
      results.push(await this.run(key, params));
    }
    return results;
  }

  #search(params: CommandParams): Result<{ matches: string[]; count: number }> {
    if (Array.isArray(params)) return Result.fail("search requires named params", -2);
    const pattern = typeof params.pattern === "string" ? params.pattern : "";
    const rootPath = typeof params.root === "string" ? params.root : "";
    const mode = (params.mode ?? "contains") as "contains" | "glob" | "exact";
    const target = (params.target ?? "key") as "key" | "value";
    const caseSensitive = Boolean(params.case_sensitive ?? params.caseSensitive ?? false);
    const top = typeof params.top === "number" ? params.top : 100;

    const baseRoot = this.#rootGetter();
    const startNode = rootPath ? baseRoot.find(rootPath) : baseRoot;
    if (!startNode) return Result.fail(`not found: ${rootPath}`, -3);
    try {
      const matches = startNode.search(pattern, { mode, target, caseSensitive, top });
      return Result.ok({ matches, count: matches.length });
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      return Result.fail(msg, -2);
    }
  }

  async #runLocal<T>(entry: LocalEntry, params: CommandParams): Promise<Result<T>> {
    try {
      if (entry.raw) {
        const ctx = new Data("_ctx");
        const inD = new Data("_in");
        inD.fromNative(params);
        const outD = new Data("_out");
        const ret = await (entry.fn as RawCommandHandler)(ctx, inD, outD);
        if (ret instanceof Result) {
          if (ret.data === null && (outD.get() !== null || outD.count() > 0)) {
            ret.data = outD.toNative();
          }
          return ret as Result<T>;
        }
        return Result.ok<T>((ret === undefined ? outD.toNative() : ret) as T);
      }
      const ret = await (entry.fn as CommandHandler<CommandParams>)(params);
      if (ret instanceof Result) return ret as Result<T>;
      return Result.ok<T>((ret === undefined ? null : ret) as T);
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      return Result.fail<T>(msg);
    }
  }
}

/** Named version registry stored under `ve/factory/version/<key>` (aligned with C++ `ve::version`). */
export const version = {
  reg(key: string, ver: number, rootGetter: () => Data = globalData.root): void {
    rootGetter().at(`ve/factory/version/${keyToPath(key)}`).set(ver);
  },
  number(key: string, rootGetter: () => Data = globalData.root): number {
    const v = rootGetter().find(`ve/factory/version/${keyToPath(key)}`)?.get();
    return typeof v === "number" ? v : 0;
  },
  check(key: string, minApi: number, rootGetter: () => Data = globalData.root): boolean {
    return this.number(key, rootGetter) >= minApi;
  },
};

export const command = new CommandRegistry();
export const cmd = command;
