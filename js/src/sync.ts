/** VE envelope execution shared by HTTP requests and streaming peers. */
import { _listCommandMeta, CommandRegistry } from "./command.js";
import {
  COPY_INSERT, COPY_REMOVE, COPY_REPLACE, COPY_UPDATE, Data, data, splitPath, type Unsub,
} from "./data.js";
import { schema } from "./schema.js";
import { nativeValue } from "./tree-util.js";

type Fields = Record<string, unknown>;
type Reply = { code: number; path?: string; id?: unknown; data?: unknown; message?: string; accepted?: boolean };
type Peer = { send: (frame: Fields) => void; subscriptions: Map<string, Unsub> };

const operations: Record<string, string> = {
  get: "Read a node value",
  set: "Create or write a node",
  pull: "Read a subtree or formatted text",
  push: "Copy a subtree with flags",
  children: "List child keys, values and metadata",
  meta: "Read the value type and child count",
  erase: "Remove a node",
  reorder: "Reorder direct children",
  trigger: "Emit a change on an existing node",
  subscribe: "Watch an exact path",
  unsubscribe: "Stop watching a path",
  commands: "List local commands",
  describe: "Describe an operation or command",
};

function object(value: unknown): value is Fields {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function error(message: string, code = -2): Reply {
  return {code, message};
}

function intParam(value: unknown, fallback: number, name: string): number | Reply {
  if (value === undefined || value === null) return fallback;
  if (typeof value !== "number" || !Number.isInteger(value)) {
    return error(`${name} must be an integer`);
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
  return {type, count: node.count()};
}

function reorder(node: Data, p: Fields, root: Data): Reply {
  const {from, to, order} = p;
  let changed: boolean;
  if (from != null || to != null) {
    if (typeof from !== "number" || typeof to !== "number" ||
        !Number.isInteger(from) || !Number.isInteger(to)) return error("from and to must be integers");
    const size = node.count();
    if ([from, to].some(i => i < -size || i >= size)) return error("index out of range");
    changed = node.reorder(from, to);
  } else {
    if (!Array.isArray(order) || !order.length ||
        !order.every(k => typeof k === "string" || Number.isInteger(k))) {
      return error("order must contain keys or indices");
    }
    changed = node.reorder(order);
  }
  return {code: 0, data: {path: node.path(root), changed}};
}

export class SyncHub {
  #peers = new Set<Peer>();

  constructor(
    readonly rootGetter: () => Data = data.root,
    readonly registry: CommandRegistry = new CommandRegistry(rootGetter),
  ) {}

  open(send: Peer["send"]) {
    const peer: Peer = {send, subscriptions: new Map()};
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
      if (!Object.hasOwn(operations, item.op)) return error("unknown: " + item.op, -3);
    } else if (typeof item.cmd === "string" && item.cmd) {
      if (!this.registry.has(item.cmd, true)) return error("unknown: " + item.cmd, -3);
    } else return error("op or cmd required");
  }

  async handleMessage(message: unknown, peer?: Peer): Promise<Reply> {
    if (!object(message)) return error("invalid envelope");
    const id = message.id == null ? {} : {id: message.id};
    const batch = "batch" in message;
    const items: unknown = batch ? message.batch : [message];
    if (!Array.isArray(items)) return {...id, ...error("batch must be a list")};
    // Validate the whole batch before side effects or an async acknowledgement.
    for (const item of items) {
      const invalid = this.#validate(item);
      if (invalid) return {...id, ...invalid};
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
              reply = this.#op(op, params ?? {}, peer);
            }
          } else {
            if (params !== undefined && !object(params) && !Array.isArray(params)) {
              reply = error("command params must be an object or array");
            } else {
              reply = (await this.registry.runLocal(cmd, params ?? {})).toJSON() as Reply;
            }
          }
          if (!batch || reply.code !== 0) return {...id, ...reply};
          results.push(reply.data ?? null);
        }
        return {...id, code: 0, data: results};
      } catch (e) {
        return {...id, ...error(e instanceof Error ? e.message : String(e), -1)};
      }
    };
    if (!message.async) return execute();
    // Deliver acceptance first, even when the operation itself is synchronous.
    setTimeout(async () => {
      if (peer && !this.#peers.has(peer)) return;
      const reply = await execute();
      if (peer && this.#peers.has(peer)) peer.send(reply);
    }, 0);
    return {...id, code: 0, accepted: true};
  }

  #op(op: string, p: Fields, peer?: Peer): Reply {
    const root = this.rootGetter();
    if (p.path !== undefined && typeof p.path !== "string") return error("path must be a string");
    const path = splitPath(p.path ?? "").join("/");
    if (op === "commands") {
      const commands = _listCommandMeta(this.registry, true).map(m => ({name: m.name, help: m.description}));
      return {code: 0, data: {commands}};
    }
    if (op === "describe") {
      if (p.name !== undefined && typeof p.name !== "string") return error("name must be a string");
      const name = p.name ?? "";
      if (!name) return error("name required");
      if (Object.hasOwn(operations, name)) return {code: 0, data: {name, description: operations[name]}};
      if (!this.registry.has(name, true)) return error("not found: " + name, -3);
      return {code: 0, data: this.registry.describe(name)};
    }
    if (op === "set" || op === "push") {
      const key = op === "set" ? "value" : "tree";
      if (!(key in p)) return error(key + " required");
      let pushFlags = 0;
      if (op === "push") {
        const defaultFlags = (p.insert !== false ? COPY_INSERT : 0) | (p.replace !== false ? COPY_REPLACE : 0)
          | (p.remove ? COPY_REMOVE : 0) | (p.update ? COPY_UPDATE : 0);
        const parsedFlags = intParam(p.flags, defaultFlags, "flags");
        if (typeof parsedFlags !== "number") return parsedFlags;
        pushFlags = parsedFlags;
      }
      let target: Data;
      try {
        target = path ? root.at(path) : root;
      } catch (e) {
        if (e instanceof RangeError) return error(e.message);
        throw e;
      }
      if (op === "set") {
        if (object(p.value)) target.fromNative(p.value);
        else target.set(p.value);
      } else {
        target.fromNative(p.tree, pushFlags);
      }
      return {code: 0, data: {path: target.path(root)}};
    }
    if (op === "unsubscribe") {
      const target = path ? root.find(path) : root;
      const key = target?.path(root) ?? path;
      peer?.subscriptions.get(key)?.();
      peer?.subscriptions.delete(key);
      if (!target) return error("not found: " + path, -3);
      return {code: 0};
    }
    const node = path ? root.find(path) : root;
    if (!node) return error("not found: " + path, -3);
    switch (op) {
      case "get": return {code: 0, data: {value: nativeValue(node.get())}};
      case "meta": return {code: 0, data: meta(node)};
      case "pull": {
        const depth = intParam(p.depth, -1, "depth");
        if (typeof depth !== "number") return depth;
        const format = typeof p.format === "string" ? p.format : (p.format == null ? "" : String(p.format));
        if (!format) return {code: 0, data: {tree: node.toNative(depth)}};
        if (format.toLowerCase() === "bin") return error("bin is not a text format", -4);
        if (!schema.has(format)) return error("unknown format: " + format);
        return {code: 0, data: {format, text: schema.fromData(format, node, {depth})}};
      }
      case "children": {
        const offset = intParam(p.offset, 0, "offset");
        if (typeof offset !== "number") return offset;
        const limit = intParam(p.limit, -1, "limit");
        if (typeof limit !== "number") return limit;
        const children = node.childEntries(offset, limit).map(({key, data}) => ({
          key, ...(p.value ? {value: nativeValue(data.get())} : {}), ...(p.meta ? meta(data) : {}),
        }));
        return {code: 0, data: {children}};
      }
      case "erase":
        if (!path) return error("cannot erase root");
        return root.erase(path) ? {code: 0, data: {path}} : error("not found: " + path, -3);
      case "reorder": return reorder(node, p, root);
      case "trigger":
        node.trigger();
        return {code: 0};
      case "subscribe": {
        if (!peer || !this.#peers.has(peer)) return error("subscribe not supported", -4);
        const depth = intParam(p.depth, -1, "depth");
        if (typeof depth !== "number") return depth;
        const key = node.path(root);
        peer.subscriptions.get(key)?.();
        const snapshot = () => depth === 0 ? nativeValue(node.get()) : node.toNative(depth);
        const notify = () => {
          if (p.once) peer.subscriptions.delete(key);
          peer.send({event: "data.changed", path: key, data: snapshot()});
        };
        peer.subscriptions.set(key, p.once ? node.once(notify) : node.onChanged(notify));
        const reply: Reply = {code: 0};
        if (key !== path) reply.path = key;
        if (p.immediate) reply.data = snapshot();
        return reply;
      }
      default: return error("unknown: " + op, -3);
    }
  }
}
