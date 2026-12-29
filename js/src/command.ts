import { Asset, AssetMountTable, asset as globalAsset } from "./asset.js";
import { COPY_STRICT, Data, data as globalData, type Unsub } from "./data.js";

export const CMD_SEP = ".";
const CMD_ROOT = "ve/factory/cmd";
const REMOTE_ROOT = `${CMD_ROOT}/_remote`;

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

/** @internal */
export let _regRemoteCommand!: (
  reg: CommandRegistry,
  meta: CommandMeta,
  origin: string,
  runner: _RemoteRunner
) => void;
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

function writeInstruction(node: Data, opts: CommandRegOptions): void {
  const description = opts.description ?? opts.desc;
  if (description !== undefined) node.update("_instruction/description", description);
  if (opts.usage !== undefined) node.update("_instruction/usage", opts.usage);
  if (opts.input_schema !== undefined) {
    node.at("_instruction/input_schema").fromNative(opts.input_schema, COPY_STRICT);
  }
  if (opts.output_schema !== undefined) {
    node.at("_instruction/output_schema").fromNative(opts.output_schema, COPY_STRICT);
  }
}

function* commandKeys(root: Data, prefix = ""): IterableIterator<string> {
  for (const { key: segment, data: node } of root.childEntries()) {
    const name = node.name();
    if (!prefix && name === "_remote") continue;
    if (name === "_instruction" || name === "_loop") continue;
    if (segment.includes(CMD_SEP)) continue;
    const key = prefix + segment;
    if (typeof node.get() === "function") yield key;
    if (!node.empty()) yield* commandKeys(node, key + CMD_SEP);
  }
}

export class CommandRegistry {
  #rootGetter: () => Data;
  #assets: AssetMountTable;
  #listeners: Array<(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta) => void> = [];

  static {
    _regRemoteCommand = (reg, meta, origin, runner) => reg.#regRemote(meta, origin, runner);
    _clearRemoteOrigin = (reg, origin) => reg.#clearRemoteOrigin(origin);
    _setRemoteFallback = (reg, origin, runner) => reg.#peer(origin).set(runner);
    _listCommandMeta = (reg, localOnly = false) => reg.#listMeta(localOnly);
  }

  constructor(
    rootGetter: () => Data = globalData.root,
    assets: AssetMountTable = globalAsset
  ) {
    this.#rootGetter = rootGetter;
    this.#assets = assets;
  }

  root(): Data {
    return this.#rootGetter();
  }

  assetPath(key = ""): string {
    const path = keyToPath(key);
    return path ? `${CMD_ROOT}/${path}` : CMD_ROOT;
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

  #notify(op: "reg" | "update" | "unreg", name: string): void {
    if (!this.#listeners.length) return;
    const meta = op === "unreg" ? undefined : this.describe(name) ?? undefined;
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
    const options: CommandRegOptions = typeof opts === "string" ? { description: opts } : (opts ?? {});
    const node = this.root().at(CMD_ROOT).at(keyToPath(key));
    const existed = typeof node.get() === "function";
    if (existed) node.erase("_instruction");
    if (options.raw) node.set("_raw", true);
    else node.erase("_raw");
    writeInstruction(node, {
      description: (options.description ?? options.desc) || undefined,
      usage: options.usage || undefined,
      input_schema: options.input_schema,
      output_schema: options.output_schema,
    });
    node.set(fn);
    this.#notify(existed ? "update" : "reg", key);
    return this;
  }

  update<P = Record<string, any>>(
    key: string,
    fn?: CommandHandler<P> | RawCommandHandler,
    opts: CommandRegOptions | string = {}
  ): boolean {
    const node = this.#resolve(key, true)?.node;
    if (!node) {
      if (!fn) return false;
      this.reg(key, fn as CommandHandler<P>, opts as Omit<CommandRegOptions, "raw"> | string);
      return true;
    }
    const options: CommandRegOptions = typeof opts === "string" ? { description: opts } : opts;
    if (options.raw) node.set("_raw", true);
    else if (options.raw === false) node.erase("_raw");
    writeInstruction(node, options);
    if (fn) node.set(fn);
    this.#notify("update", key);
    return true;
  }

  unreg(key: string): boolean {
    const node = this.#resolve(key, true)?.node;
    if (!node) return false;
    node.erase("_raw");
    node.erase("_instruction");
    node.set(null);
    this.#prune(node);
    this.#notify("unreg", key);
    return true;
  }

  #prune(node: Data): void {
    const root = this.root().find(CMD_ROOT);
    while (node !== root && node.empty() && node.get() === null) {
      const parent = node.parent()!;
      parent.take(node);
      node = parent;
    }
  }

  #peer(origin: string): Data {
    const peers = this.root().at(REMOTE_ROOT);
    return peers.child(origin) ?? peers.append(origin);
  }

  #regRemote(meta: CommandMeta, origin: string, runner: _RemoteRunner): void {
    const node = this.#peer(origin).at(keyToPath(meta.name));
    const existed = typeof node.get() === "function";
    node.erase("_instruction");
    writeInstruction(node, meta);
    node.set(runner);
    this.#notify(existed ? "update" : "reg", meta.name);
  }

  #clearRemoteOrigin(origin: string): void {
    const peer = this.root().find(REMOTE_ROOT)?.take(origin);
    if (peer && this.#listeners.length) {
      for (const key of commandKeys(peer)) this.#notify("unreg", key);
    }
  }

  #resolve(key: string, localOnly = false): { node: Data; origin: string } | null {
    const root = this.root().find(CMD_ROOT);
    const path = keyToPath(key);
    if (!root || !path) return null;
    const peers = root.child("_remote");
    const local = root.find(path);
    if (local && typeof local.get() === "function" && !peers?.isAncestorOf(local)) {
      return { node: local, origin: "local" };
    }
    if (!localOnly && peers) {
      for (const peer of peers) {
        const node = peer.find(path);
        if (node && typeof node.get() === "function") return { node, origin: peer.name() };
      }
    }
    return null;
  }

  #listMeta(localOnly: boolean = false): CommandMeta[] {
    return this.keys("", localOnly).map(key => this.describe(key)!);
  }

  has(key: string, localOnly = false): boolean {
    return this.#resolve(key, localOnly) !== null;
  }

  keys(prefix: string = "", localOnly: boolean = false): string[] {
    const root = this.root().find(CMD_ROOT);
    if (!root) return [];
    const keys = new Set(commandKeys(root));
    if (!localOnly) {
      for (const peer of root.child("_remote") ?? []) {
        for (const key of commandKeys(peer)) keys.add(key);
      }
    }
    return [...keys].filter(key => key.startsWith(prefix));
  }

  describe(key: string): CommandMeta | null {
    const entry = this.#resolve(key);
    if (!entry) return null;
    const { node, origin } = entry;

    const asset = this.#readAssetInstruction(key);
    const instruction = node.child("_instruction");
    const description = instruction?.get("description") ?? asset?.description;
    const usage = instruction?.get("usage") ?? asset?.usage;
    const input = instruction?.child("input_schema")?.toNative() ?? asset?.input_schema;
    const output = instruction?.child("output_schema")?.toNative() ?? asset?.output_schema;
    const definitions = instruction?.child("definitions")?.toNative() ?? asset?.definitions;
    return {
      name: key,
      description: typeof description === "string" ? description : "",
      ...(typeof usage === "string" && usage ? { usage } : {}),
      input_schema: isPlainObject(input) ? input : { type: "object", properties: {} },
      output_schema: isPlainObject(output) ? output : { type: "object" },
      ...(isPlainObject(definitions) ? { definitions } : {}),
      origin,
    };
  }

  clear(): void {
    this.root().erase(CMD_ROOT);
  }

  async runLocal<T = unknown>(key: string, params: CommandParams = {}): Promise<Result<T>> {
    const entry = this.#resolve(key, true);
    if (entry) return this.#runLocal<T>(entry.node, params);
    return Result.fail<T>("command not found: " + key, -3);
  }

  async run<T = unknown>(key: string, params: CommandParams = {}): Promise<Result<T>> {
    const local = this.#resolve(key, true);
    if (local) return this.#runLocal<T>(local.node, params);

    const path = keyToPath(key);
    const runners: _RemoteRunner[] = [];
    const fallbacks: _RemoteRunner[] = [];
    for (const peer of this.root().find(REMOTE_ROOT) ?? []) {
      const runner = peer.get<_RemoteRunner>(path);
      if (typeof runner === "function") runners.push(runner);
      else if (typeof peer.get() === "function") fallbacks.push(peer.get<_RemoteRunner>());
    }
    let result = Result.fail<T>("command not found: " + key, -3);
    for (const runner of [...runners, ...fallbacks]) {
      result = (await runner(key, params)) as Result<T>;
      if (result.code !== -3) break;
    }
    return result;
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

  async #runLocal<T>(node: Data, params: CommandParams): Promise<Result<T>> {
    const fn = node.get<CommandHandler<CommandParams> | RawCommandHandler>();
    try {
      if (node.get("_raw")) {
        const ctx = new Data("_ctx");
        const inD = new Data("_in");
        inD.fromNative(params);
        const outD = new Data("_out");
        const ret = await (fn as RawCommandHandler)(ctx, inD, outD);
        if (ret instanceof Result) {
          if (ret.data === null && (outD.get() !== null || outD.count() > 0)) {
            ret.data = outD.toNative();
          }
          return ret as Result<T>;
        }
        return Result.ok<T>((ret === undefined ? outD.toNative() : ret) as T);
      }
      const ret = await (fn as CommandHandler<CommandParams>)(params);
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
    rootGetter().at(`ve/factory/version/${keyToPath(key)}`).set(Math.trunc(ver));
  },
  number(key: string, rootGetter: () => Data = globalData.root): number {
    const v = rootGetter().find(`ve/factory/version/${keyToPath(key)}`)?.get();
    return typeof v === "number" && Number.isInteger(v) ? v : 0;
  },
  check(key: string, minApi: number, rootGetter: () => Data = globalData.root): boolean {
    return this.number(key, rootGetter) >= minApi;
  },
};

export const command = new CommandRegistry();
export const cmd = command;

export function registerBuiltins(registry: CommandRegistry = command): void {
  if (registry.has("search", true)) return;

  registry.reg("search", (params: CommandParams) => {
    if (Array.isArray(params)) return Result.fail("search requires named params", -2);
    const pattern = typeof params.pattern === "string" ? params.pattern : "";
    const rootPath = typeof params.root === "string" ? params.root : "";
    const mode = (params.mode ?? "contains") as "contains" | "glob" | "exact";
    const target = (params.target ?? "key") as "key" | "value";
    const caseSensitive = Boolean(params.case_sensitive ?? params.caseSensitive ?? false);
    const top = typeof params.top === "number" ? params.top : 100;

    const baseRoot = registry.root();
    const startNode = rootPath ? baseRoot.find(rootPath) : baseRoot;
    if (!startNode) return Result.fail(`not found: ${rootPath}`, -3);
    try {
      const matches = startNode.search(pattern, { mode, target, caseSensitive, top });
      return Result.ok({ matches, count: matches.length });
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      return Result.fail(msg, -2);
    }
  }, "Search the data tree");
}
