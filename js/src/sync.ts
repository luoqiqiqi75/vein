/** VE envelope execution shared by HTTP requests and streaming peers. */
import { _listCommandMeta, CommandRegistry, VeError } from "./command.js";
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

function valueToReply(val: unknown): Reply {
  return val !== undefined && val !== null ? { code: 0, data: val } : { code: 0 };
}

function errorToReply(err: unknown): Reply {
  if (err && typeof err === "object") {
    const code = (err as { code?: unknown }).code;
    if (typeof code === "number" && Number.isInteger(code) && code < 0) {
      const message = err instanceof Error ? err.message : String((err as { message?: unknown }).message ?? "");
      const dataVal = (err as { data?: unknown }).data;
      return {
        code,
        ...(message ? { message } : {}),
        ...(dataVal !== undefined && dataVal !== null ? { data: dataVal } : {}),
      };
    }
  }
  return error(err instanceof Error ? err.message : String(err), -1);
}

function pathParam(p: Fields): string {
  if (p.path !== undefined && typeof p.path !== "string") {
    throw new VeError("path must be a string", -2);
  }
  return splitPath((p.path as string | undefined) ?? "").join("/");
}

function intParam(value: unknown, fallback: number, name: string): number {
  if (value === undefined || value === null) return fallback;
  if (typeof value !== "number" || !Number.isInteger(value)) {
    throw new VeError(`${name} must be an integer`, -2);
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

function reorder(node: Data, p: Fields, root: Data): { path: string; changed: boolean } {
  const { from, to, order } = p;
  let changed: boolean;
  if (from != null || to != null) {
    if (typeof from !== "number" || typeof to !== "number" ||
        !Number.isInteger(from) || !Number.isInteger(to)) {
      throw new VeError("from and to must be integers", -2);
    }
    const size = node.count();
    if ([from, to].some(i => i < -size || i >= size)) throw new VeError("index out of range", -2);
    changed = node.reorder(from, to);
  } else {
    if (!Array.isArray(order) || !order.length ||
        !order.every(k => typeof k === "string" || Number.isInteger(k))) {
      throw new VeError("order must contain keys or indices", -2);
    }
    changed = node.reorder(order);
  }
  return { path: node.path(root), changed };
}

function registerServiceOps(ops: CommandRegistry): void {
  const rootOf = (): Data => (activeOpCtx ? activeOpCtx.hub.rootGetter() : ops.root());

  const findNode = (p: Fields): { root: Data; path: string; node: Data } => {
    const path = pathParam(p);
    const root = rootOf();
    const node = path ? root.find(path) : root;
    if (!node) throw new VeError("not found: " + path, -3);
    return { root, path, node };
  };

  const regOp = (name: string, desc: string, fn: (p: Fields) => unknown): void => {
    if (!ops.has(name)) ops.reg(name, fn, desc);
  };

  regOp("get", "Read a node value", (p) => {
    const { node } = findNode(p);
    return { value: nativeValue(node.get()) };
  });

  regOp("set", "Create or write a node", (p) => {
    const path = pathParam(p);
    if (!("value" in p)) throw new VeError("value required", -2);
    const root = rootOf();
    let target: Data;
    try {
      target = path ? root.at(path) : root;
    } catch (e) {
      if (e instanceof RangeError) throw new VeError(e.message, -2);
      throw e;
    }
    if (object(p.value)) target.fromNative(p.value);
    else target.set(p.value);
    return { path: target.path(root) };
  });

  regOp("pull", "Read a subtree or formatted text", (p) => {
    const { node } = findNode(p);
    const depth = intParam(p.depth, -1, "depth");
    const format = typeof p.format === "string" ? p.format : (p.format == null ? "" : String(p.format));
    if (!format) return { tree: node.toNative(depth) };
    if (format.toLowerCase() === "bin") throw new VeError("bin is not a text format", -4);
    if (!schema.has(format)) throw new VeError("unknown format: " + format, -2);
    return { format, text: schema.fromData(format, node, { depth }) };
  });

  regOp("push", "Copy a subtree with flags", (p) => {
    const path = pathParam(p);
    if (!("tree" in p)) throw new VeError("tree required", -2);
    const defaultFlags = (p.insert !== false ? COPY_INSERT : 0) | (p.replace !== false ? COPY_REPLACE : 0)
      | (p.remove ? COPY_REMOVE : 0) | (p.update ? COPY_UPDATE : 0);
    const pushFlags = intParam(p.flags, defaultFlags, "flags");
    const root = rootOf();
    let target: Data;
    try {
      target = path ? root.at(path) : root;
    } catch (e) {
      if (e instanceof RangeError) throw new VeError(e.message, -2);
      throw e;
    }
    target.fromNative(p.tree, pushFlags);
    return { path: target.path(root) };
  });

  regOp("meta", "Read the value type and child count", (p) => meta(findNode(p).node));

  regOp("children", "List child keys, values and metadata", (p) => {
    const { node } = findNode(p);
    const offset = intParam(p.offset, 0, "offset");
    const limit = intParam(p.limit, -1, "limit");
    const children = node.childEntries(offset, limit).map(({ key, data }) => ({
      key,
      ...(p.value ? { value: nativeValue(data.get()) } : {}),
      ...(p.meta ? meta(data) : {}),
    }));
    return { children };
  });

  regOp("erase", "Remove a node", (p) => {
    const { root, path } = findNode(p);
    if (!path) throw new VeError("cannot erase root", -2);
    if (!root.erase(path)) throw new VeError("not found: " + path, -3);
    return { path };
  });

  regOp("reorder", "Reorder direct children", (p) => {
    const { root, node } = findNode(p);
    return reorder(node, p, root);
  });

  regOp("trigger", "Emit a change on an existing node", (p) => {
    findNode(p).node.trigger();
  });

  regOp("subscribe", "Watch an exact path", (p) => {
    const ctx = activeOpCtx;
    const peer = ctx?.peer;
    if (!ctx || !peer) throw new VeError("subscribe not supported", -4);
    const { root, path, node } = findNode(p);
    const depth = intParam(p.depth, -1, "depth");
    const key = node.path(root);
    peer.subscriptions.get(key)?.();
    const snapshot = () => depth === 0 ? nativeValue(node.get()) : node.toNative(depth);
    const notify = () => {
      if (p.once) peer.subscriptions.delete(key);
      peer.send({ event: "data.changed", path: key, data: snapshot() });
    };
    peer.subscriptions.set(key, p.once ? node.once(notify) : node.onChanged(notify));
    if (key !== path) ctx.replyPath = key;
    if (p.immediate) {
      ctx.hasData = true;
      return snapshot();
    }
    return undefined;
  });

  regOp("unsubscribe", "Stop watching a path", (p) => {
    const path = pathParam(p);
    const root = rootOf();
    const target = path ? root.find(path) : root;
    const key = target?.path(root) ?? path;
    const peer = activeOpCtx?.peer;
    peer?.subscriptions.get(key)?.();
    peer?.subscriptions.delete(key);
    if (!target) throw new VeError("not found: " + path, -3);
  });

  regOp("commands", "List local commands", () => {
    const reg = activeOpCtx?.hub.registry;
    const commands = reg
      ? _listCommandMeta(reg).map(m => ({ name: m.name, help: m.description }))
      : [];
    return { commands };
  });

  regOp("describe", "Describe an operation or command", (p) => {
    if (p.name !== undefined && typeof p.name !== "string") {
      throw new VeError("name must be a string", -2);
    }
    const name = (p.name as string | undefined) ?? "";
    if (!name) throw new VeError("name required", -2);
    const opReg = activeOpCtx ? activeOpCtx.hub.ops : ops;
    const cmdReg = activeOpCtx?.hub.registry;
    const desc = opReg.describe(name) ?? cmdReg?.describe(name) ?? null;
    if (!desc) throw new VeError("not found: " + name, -3);
    return desc;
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
    let pending: Promise<unknown>;
    try {
      pending = this.ops.run(op, params);
    } finally {
      activeOpCtx = prev;
    }
    try {
      const val = await pending;
      const reply = valueToReply(val);
      if (ctx.replyPath !== undefined) reply.path = ctx.replyPath;
      if (ctx.hasData && !("data" in reply)) reply.data = null;
      return reply;
    } catch (err) {
      return errorToReply(err);
    }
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
              try {
                reply = valueToReply(await this.registry.run(cmd, params ?? {}));
              } catch (err) {
                reply = errorToReply(err);
              }
            }
          }
          if (!batch || reply.code !== 0) return { ...id, ...reply };
          results.push(reply.data ?? null);
        }
        return { ...id, code: 0, data: results };
      } catch (e) {
        return { ...id, ...errorToReply(e) };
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
