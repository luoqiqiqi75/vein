/** VE envelope execution shared by HTTP requests and streaming peers. */
import { _listCommandMeta, CommandRegistry, Result } from "./command.js";
import {
  COPY_INSERT, COPY_REMOVE, COPY_REPLACE, COPY_UPDATE, Data, data, splitPath, type Unsub,
} from "./data.js";
import { schema } from "./schema.js";
import { nativeValue } from "./tree-util.js";

type Fields = Record<string, unknown>;
type Reply = { code: number; path?: string; id?: unknown; data?: unknown; message?: string; accepted?: boolean };
type Peer = { send: (frame: Fields) => void; subscriptions: Map<string, Unsub> };
type OpContext = { hub: SyncHub; peer?: Peer; replyPath?: string; hasData?: boolean };

let activeOpCtx: OpContext | null = null;

function object(value: unknown): value is Fields {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function error(message: string, code = -2): Reply {
  return { code, message };
}

function pathParam(p: Fields): string | Result {
  if (p.path !== undefined && typeof p.path !== "string") {
    return Result.fail("path must be a string", -2);
  }
  return splitPath((p.path as string | undefined) ?? "").join("/");
}

function intParam(value: unknown, fallback: number, name: string): number | Result {
  if (value === undefined || value === null) return fallback;
  if (typeof value !== "number" || !Number.isInteger(value)) {
    return Result.fail(`${name} must be an integer`, -2);
  }
  return value;
}

function meta(node: Data) {
  const v = node.get();
  const type = v == null ? "Null" : typeof v === "boolean" ? "Bool"
    : typeof v === "number" ? (Number.isInteger(v) ? "Int" : "Double")
    : typeof v === "string" ? "String" : v instanceof Uint8Array ? "Bin"
    : typeof v === "function" ? "Callable"
    : Array.isArray(v) ? "List" : object(v) ? "Dict" : "Custom";
  return { type, count: node.count() };
}

function reorder(node: Data, p: Fields, root: Data): Result {
  const { from, to, order } = p;
  let changed: boolean;
  if (from != null || to != null) {
    if (typeof from !== "number" || typeof to !== "number" ||
        !Number.isInteger(from) || !Number.isInteger(to)) {
      return Result.fail("from and to must be integers", -2);
    }
    const size = node.count();
    if ([from, to].some(i => i < -size || i >= size)) return Result.fail("index out of range", -2);
    changed = node.reorder(from, to);
  } else {
    if (!Array.isArray(order) || !order.length ||
        !order.every(k => typeof k === "string" || Number.isInteger(k))) {
      return Result.fail("order must contain keys or indices", -2);
    }
    changed = node.reorder(order);
  }
  return Result.ok({ path: node.path(root), changed });
}

function registerServiceOps(ops: CommandRegistry): void {
  const rootOf = (): Data => (activeOpCtx ? activeOpCtx.hub.rootGetter() : ops.root());

  const findNode = (p: Fields): { root: Data; path: string; node: Data } | Result => {
    const path = pathParam(p);
    if (path instanceof Result) return path;
    const root = rootOf();
    const node = path ? root.find(path) : root;
    if (!node) return Result.fail("not found: " + path, -3);
    return { root, path, node };
  };

  const regOp = (name: string, desc: string, fn: (p: Fields) => Result): void => {
    if (!ops.has(name)) ops.reg(name, fn, desc);
  };

  regOp("get", "Read a node value", (p) => {
    const found = findNode(p);
    if (found instanceof Result) return found;
    return Result.ok({ value: nativeValue(found.node.get()) });
  });

  regOp("set", "Create or write a node", (p) => {
    const path = pathParam(p);
    if (path instanceof Result) return path;
    if (!("value" in p)) return Result.fail("value required", -2);
    const root = rootOf();
    let target: Data;
    try {
      target = path ? root.at(path) : root;
    } catch (e) {
      if (e instanceof RangeError) return Result.fail(e.message, -2);
      throw e;
    }
    if (object(p.value)) target.fromNative(p.value);
    else target.set(p.value);
    return Result.ok({ path: target.path(root) });
  });

  regOp("pull", "Read a subtree or formatted text", (p) => {
    const found = findNode(p);
    if (found instanceof Result) return found;
    const depth = intParam(p.depth, -1, "depth");
    if (depth instanceof Result) return depth;
    const format = typeof p.format === "string" ? p.format : (p.format == null ? "" : String(p.format));
    if (!format) return Result.ok({ tree: found.node.toNative(depth) });
    if (format.toLowerCase() === "bin") return Result.fail("bin is not a text format", -4);
    if (!schema.has(format)) return Result.fail("unknown format: " + format, -2);
    return Result.ok({ format, text: schema.fromData(format, found.node, { depth }) });
  });

  regOp("push", "Copy a subtree with flags", (p) => {
    const path = pathParam(p);
    if (path instanceof Result) return path;
    if (!("tree" in p)) return Result.fail("tree required", -2);
    const defaultFlags = (p.insert !== false ? COPY_INSERT : 0) | (p.replace !== false ? COPY_REPLACE : 0)
      | (p.remove ? COPY_REMOVE : 0) | (p.update ? COPY_UPDATE : 0);
    const pushFlags = intParam(p.flags, defaultFlags, "flags");
    if (pushFlags instanceof Result) return pushFlags;
    const root = rootOf();
    let target: Data;
    try {
      target = path ? root.at(path) : root;
    } catch (e) {
      if (e instanceof RangeError) return Result.fail(e.message, -2);
      throw e;
    }
    target.fromNative(p.tree, pushFlags);
    return Result.ok({ path: target.path(root) });
  });

  regOp("meta", "Read the value type and child count", (p) => {
    const found = findNode(p);
    if (found instanceof Result) return found;
    return Result.ok(meta(found.node));
  });

  regOp("children", "List child keys, values and metadata", (p) => {
    const found = findNode(p);
    if (found instanceof Result) return found;
    const offset = intParam(p.offset, 0, "offset");
    if (offset instanceof Result) return offset;
    const limit = intParam(p.limit, -1, "limit");
    if (limit instanceof Result) return limit;
    const children = found.node.childEntries(offset, limit).map(({ key, data }) => ({
      key,
      ...(p.value ? { value: nativeValue(data.get()) } : {}),
      ...(p.meta ? meta(data) : {}),
    }));
    return Result.ok({ children });
  });

  regOp("erase", "Remove a node", (p) => {
    const found = findNode(p);
    if (found instanceof Result) return found;
    if (!found.path) return Result.fail("cannot erase root", -2);
    return found.root.erase(found.path)
      ? Result.ok({ path: found.path })
      : Result.fail("not found: " + found.path, -3);
  });

  regOp("reorder", "Reorder direct children", (p) => {
    const found = findNode(p);
    if (found instanceof Result) return found;
    return reorder(found.node, p, found.root);
  });

  regOp("trigger", "Emit a change on an existing node", (p) => {
    const found = findNode(p);
    if (found instanceof Result) return found;
    found.node.trigger();
    return Result.ok();
  });

  regOp("subscribe", "Watch an exact path", (p) => {
    const ctx = activeOpCtx;
    const peer = ctx?.peer;
    if (!ctx || !peer) return Result.fail("subscribe not supported", -4);
    const found = findNode(p);
    if (found instanceof Result) return found;
    const depth = intParam(p.depth, -1, "depth");
    if (depth instanceof Result) return depth;
    const key = found.node.path(found.root);
    peer.subscriptions.get(key)?.();
    const snapshot = () => depth === 0 ? nativeValue(found.node.get()) : found.node.toNative(depth);
    const notify = () => {
      if (p.once) peer.subscriptions.delete(key);
      peer.send({ event: "data.changed", path: key, data: snapshot() });
    };
    peer.subscriptions.set(key, p.once ? found.node.once(notify) : found.node.onChanged(notify));
    if (key !== found.path) ctx.replyPath = key;
    if (p.immediate) {
      ctx.hasData = true;
      return Result.ok(snapshot());
    }
    return Result.ok();
  });

  regOp("unsubscribe", "Stop watching a path", (p) => {
    const path = pathParam(p);
    if (path instanceof Result) return path;
    const root = rootOf();
    const target = path ? root.find(path) : root;
    const key = target?.path(root) ?? path;
    const peer = activeOpCtx?.peer;
    peer?.subscriptions.get(key)?.();
    peer?.subscriptions.delete(key);
    if (!target) return Result.fail("not found: " + path, -3);
    return Result.ok();
  });

  regOp("commands", "List local commands", () => {
    const reg = activeOpCtx?.hub.registry;
    const commands = reg
      ? _listCommandMeta(reg).map(m => ({ name: m.name, help: m.description }))
      : [];
    return Result.ok({ commands });
  });

  regOp("describe", "Describe an operation or command", (p) => {
    if (p.name !== undefined && typeof p.name !== "string") {
      return Result.fail("name must be a string", -2);
    }
    const name = (p.name as string | undefined) ?? "";
    if (!name) return Result.fail("name required", -2);
    const opReg = activeOpCtx ? activeOpCtx.hub.ops : ops;
    const cmdReg = activeOpCtx?.hub.registry;
    const desc = opReg.describe(name) ?? cmdReg?.describe(name) ?? null;
    if (!desc) return Result.fail("not found: " + name, -3);
    return Result.ok(desc);
  });
}

export class SyncHub {
  readonly ops: CommandRegistry;

  #peers = new Set<Peer>();
  #opsRoot: Data | null = null;

  constructor(
    readonly rootGetter: () => Data = data.root,
    readonly registry: CommandRegistry = new CommandRegistry(rootGetter),
  ) {
    this.ops = new CommandRegistry(rootGetter, undefined, "service/op");
    this.#ensureOps();
  }

  #ensureOps(): void {
    const root = this.rootGetter();
    if (this.#opsRoot === root) return;
    this.#opsRoot = root;
    registerServiceOps(this.ops);
  }

  open(send: Peer["send"]) {
    const peer: Peer = { send, subscriptions: new Map() };
    this.#peers.add(peer);
    const updateCount = () => this.rootGetter().at("ve/service/node/server/ws/runtime").update("connections", this.#peers.size);
    updateCount();
    return {
      handle: (message: unknown) => this.handleMessage(message, peer),
      close: () => {
        if (!this.#peers.delete(peer)) return;
        for (const stop of peer.subscriptions.values()) stop();
        peer.subscriptions.clear();
        updateCount();
      },
    };
  }

  #validate(item: unknown): Reply | undefined {
    if (!object(item)) return error("op or cmd required");
    if (typeof item.op === "string" && item.op) {
      if (!this.ops.has(item.op)) return error("unknown: " + item.op, -3);
    } else if (typeof item.cmd === "string" && item.cmd) {
      if (!this.registry.has(item.cmd)) return error("unknown: " + item.cmd, -3);
    } else return error("op or cmd required");
  }

  async #runOp(op: string, params: Fields, peer?: Peer): Promise<Reply> {
    const prev = activeOpCtx;
    const ctx: OpContext = {
      hub: this,
      peer: peer && this.#peers.has(peer) ? peer : undefined,
    };
    activeOpCtx = ctx;
    let pending: Promise<Result>;
    try {
      pending = this.ops.run(op, params);
    } finally {
      activeOpCtx = prev;
    }
    const res = await pending;
    const reply = res.toJSON() as Reply;
    if (ctx.replyPath !== undefined) reply.path = ctx.replyPath;
    if (ctx.hasData && !("data" in reply)) reply.data = null;
    return reply;
  }

  async handleMessage(message: unknown, peer?: Peer): Promise<Reply> {
    this.#ensureOps();
    if (!object(message)) return error("invalid envelope");
    const id = message.id == null ? {} : { id: message.id };
    const batch = "batch" in message;
    const items: unknown = batch ? message.batch : [message];
    if (!Array.isArray(items)) return { ...id, ...error("batch must be a list") };
    // Validate the whole batch before side effects or an async acknowledgement.
    for (const item of items) {
      const invalid = this.#validate(item);
      if (invalid) return { ...id, ...invalid };
    }
    const execute = async (): Promise<Reply> => {
      const results = [];
      try {
        for (const item of items) {
          const { op, cmd, params } = item;
          let reply: Reply;
          if (op) {
            if (params !== undefined && !object(params)) {
              reply = error("operation params must be an object");
            } else {
              reply = await this.#runOp(op, params ?? {}, peer);
            }
          } else {
            if (params !== undefined && !object(params) && !Array.isArray(params)) {
              reply = error("command params must be an object or array");
            } else {
              reply = (await this.registry.run(cmd, params ?? {})).toJSON() as Reply;
            }
          }
          if (!batch || reply.code !== 0) return { ...id, ...reply };
          results.push(reply.data ?? null);
        }
        return { ...id, code: 0, data: results };
      } catch (e) {
        return { ...id, ...error(e instanceof Error ? e.message : String(e), -1) };
      }
    };
    if (!message.async) return execute();
    // Deliver acceptance first, even when the operation itself is synchronous.
    setTimeout(async () => {
      if (peer && !this.#peers.has(peer)) return;
      const reply = await execute();
      if (peer && this.#peers.has(peer)) peer.send(reply);
    }, 0);
    return { ...id, code: 0, accepted: true };
  }
}
