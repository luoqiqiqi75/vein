/**
 * Unified VE NodeClient for Browser & Node.js (Data + Asset + Command).
 *
 * Speaks standard C++ Envelope v2.2 + NodeHttpServer routes (`/d`, `/a`, `/cmd`, `/data`, `/asset`, `/command`),
 * interoperating directly with both C++ `NodeWsServer` / `NodeHttpServer` and Python `SyncHub`:
 *   - Client parameters live at `ve/client/node/<linkKey>/config/{url,http_url,mount_path,subscribe_root,subscribe_paths,reconnect,reconnect_ms,timeout_ms}`.
 *   - Live telemetry & state live at `ve/client/node/<linkKey>/runtime/{connected,last_error,bytes_sent,bytes_received,messages_received,events_received}`.
 */

import { Asset, AssetMountTable, asset as globalAsset } from "./asset.js";
import {
  type CommandMeta,
  CommandRegistry,
  Result,
  _clearRemoteOrigin,
  _regRemoteCommand,
  _setRemoteFallback,
  command as globalCommand,
} from "./command.js";
import {
  COPY_INSERT,
  COPY_REPLACE,
  COPY_REMOVE,
  COPY_STRICT,
  COPY_UPDATE,
  Data,
  type Unsub,
  batch,
  data as globalData,
  splitPath,
} from "./data.js";

import { VeClient, type SocketAdapter, type SubscribeOptions } from "./veservice.js";
export type { SocketAdapter, SubscribeOptions } from "./veservice.js";

function normPath(path: string): string {
  return splitPath(path).join("/");
}

function deriveHttpUrl(wsUrl: string): string {
  if (!wsUrl) return "";
  try {
    const u = new URL(wsUrl);
    const proto = u.protocol === "wss:" || u.protocol === "https:" ? "https:" : "http:";
    return `${proto}//${u.host}`;
  } catch {
    return "";
  }
}

/** Sync incoming root snapshot without clobbering the local process's own `ve/` system subtree. */
function syncSnapshotPreservingLocalVe(target: Data, incoming: Data, isGlobalRoot: boolean, flags = COPY_STRICT): void {
  if (!isGlobalRoot) {
    target.copy(incoming, flags | COPY_UPDATE);
    return;
  }
  const incomingEntries = incoming.childEntries().filter((e) => e.key !== "ve");
  const incomingKeys = new Set(incomingEntries.map((e) => e.key));
  for (const { key, data: curChild } of target.childEntries()) {
    if (key === "ve") continue;
    if ((flags & COPY_REMOVE) && !incomingKeys.has(key)) target.take(curChild);
  }
  for (const { key, data: srcChild } of incomingEntries) {
    let dst = target.find(key);
    if (!dst) {
      if (!(flags & COPY_INSERT)) continue;
      dst = target.append(srcChild.name());
    }
    dst.copy(srcChild, flags | COPY_UPDATE);
  }
  if (flags & COPY_REPLACE) target.update(incoming.get());
}

export type SubscribeTarget = string | { path: string; depth?: number; immediate?: boolean; once?: boolean };

export interface AsyncCallOptions {
  async?: boolean;
  waitResult?: boolean;
  onAccepted?: () => void;
}

export interface PushOptions {
  flags?: number;
  insert?: boolean;
  replace?: boolean;
  remove?: boolean;
  update?: boolean;
}

export interface ChildrenOptions {
  offset?: number;
  limit?: number;
  value?: boolean;
  meta?: boolean;
}

export type ReorderSpec =
  | { from: number; to: number }
  | { order: readonly (number | string)[] };

export interface ConnectOptions {
  httpUrl?: string;
  subscribeRoot?: boolean;
  subscribePaths?: SubscribeTarget[];
  reconnect?: boolean;
  reconnectMs?: number;
  timeoutMs?: number;
  socketFactory?: (url: string) => SocketAdapter;
  rootGetter?: () => Data;
  assets?: AssetMountTable;
  registry?: CommandRegistry;
}

export interface LinkStats {
  bytesReceived: number;
  bytesSent: number;
  messagesReceived: number;
  eventsReceived: number;
}

export class NodeClient {
  readonly url: string;
  readonly httpUrl: string;
  readonly mountPath: string;
  readonly stats: LinkStats = {
    bytesReceived: 0,
    bytesSent: 0,
    messagesReceived: 0,
    eventsReceived: 0,
  };

  #socketFactory?: (url: string) => SocketAdapter;
  #rootGetter: () => Data;
  #assets: AssetMountTable;
  #cmd: CommandRegistry;
  #linkPath: string;
  #origin: string;
  #service?: VeClient;
  #connected = false;
  #closed = false;
  #subscriptions = new Map<string, { depth: number; once: boolean }>();
  #initialTargets: SubscribeTarget[] | undefined;
  #reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  #stateListeners: Array<(connected: boolean) => void> = [];

  constructor(url: string, mountPath: string = "", options: ConnectOptions = {}) {
    this.mountPath = normPath(mountPath);
    this.#rootGetter = options.rootGetter ?? globalData.root;
    this.#assets = options.assets ?? globalAsset;
    this.#cmd = options.registry ?? globalCommand;
    this.#socketFactory = options.socketFactory;
    this.#initialTargets = options.subscribePaths;
    const linkKey = this.mountPath || "root";
    this.#linkPath = `ve/client/node/${linkKey}`;
    this.#origin = `link:${linkKey}:${Math.random().toString(36).slice(2, 8)}`;

    const cfg = this.#configNode();
    const resolvedUrl = url || cfg.get<string>("url") || "";
    this.url = resolvedUrl;
    const resolvedHttp = (
      options.httpUrl ??
      (/^https?:\/\//.test(resolvedUrl) ? resolvedUrl : undefined) ??
      (!url || url === cfg.get("url") ? cfg.get<string>("http_url") : undefined) ??
      deriveHttpUrl(resolvedUrl)
    ).replace(/\/+$/, "");
    this.httpUrl = resolvedHttp;

    const subscribeRoot = options.subscribeRoot ?? Boolean(cfg.get("subscribe_root") ?? false);
    const preSubPaths = cfg.find("subscribe_paths")?.toNative();
    const subscribePathStrings = options.subscribePaths
      ? options.subscribePaths.map((t) => (typeof t === "string" ? t : t.path))
      : Array.isArray(preSubPaths)
        ? preSubPaths.map(String)
        : undefined;
    const reconnect = options.reconnect ?? Boolean(cfg.get("reconnect") ?? true);
    const reconnectMs = options.reconnectMs ?? (Number(cfg.get("reconnect_ms")) || 1000);
    const timeoutMs = options.timeoutMs ?? (Number(cfg.get("timeout_ms")) || 15000);

    batch(() => {
      cfg.update("url", resolvedUrl);
      cfg.update("http_url", resolvedHttp);
      cfg.update("mount_path", this.mountPath);
      cfg.update("subscribe_root", subscribeRoot);
      if (subscribePathStrings) {
        cfg.at("subscribe_paths").fromNative(subscribePathStrings, COPY_STRICT);
      }
      cfg.update("reconnect", reconnect);
      cfg.update("reconnect_ms", reconnectMs);
      cfg.update("timeout_ms", timeoutMs);

      const rt = this.#runtimeNode();
      rt.update("connected", false);
      rt.update("last_error", "");
      rt.update("bytes_sent", 0);
      rt.update("bytes_received", 0);
      rt.update("messages_received", 0);
      rt.update("events_received", 0);
    });
  }

  #configNode(): Data {
    return this.#rootGetter().at(`${this.#linkPath}/config`);
  }

  #runtimeNode(): Data {
    return this.#rootGetter().at(`${this.#linkPath}/runtime`);
  }

  #httpBase(): string {
    const live = (this.#configNode().get<string>("http_url") || this.httpUrl || deriveHttpUrl(this.url)).replace(
      /\/+$/,
      ""
    );
    return live;
  }

  #timeoutMs(): number {
    return Number(this.#configNode().get("timeout_ms")) || 15000;
  }

  #reconnectEnabled(): boolean {
    return Boolean(this.#configNode().get("reconnect") ?? true);
  }

  #reconnectMs(): number {
    return Number(this.#configNode().get("reconnect_ms")) || 1000;
  }

  #subscribeRootEnabled(): boolean {
    return Boolean(this.#configNode().get("subscribe_root") ?? false);
  }

  #resolveInitialTargets(): SubscribeTarget[] | undefined {
    if (this.#initialTargets && this.#initialTargets.length > 0) return this.#initialTargets;
    const node = this.#configNode().find("subscribe_paths");
    if (!node) return undefined;
    const val = node.toNative();
    return Array.isArray(val) && val.length > 0 ? val.map(String) : undefined;
  }

  get connected(): boolean {
    return this.#connected;
  }

  onStateChange(fn: (connected: boolean) => void): Unsub {
    this.#stateListeners.push(fn);
    return () => {
      const idx = this.#stateListeners.indexOf(fn);
      if (idx >= 0) this.#stateListeners.splice(idx, 1);
    };
  }

  #mountNode(): Data {
    const root = this.#rootGetter();
    return this.mountPath ? root.at(this.mountPath) : root;
  }

  #applyIncomingData(remotePath: string, payload: unknown, depth: number = -1): void {
    const p = normPath(remotePath);
    const isGlobalRoot = !this.mountPath && !p;
    batch(() => {
      const target = p ? this.#mountNode().at(p) : this.#mountNode();
      if (depth === 0) {
        target.update(payload);
        return;
      }
      const tmp = new Data(target.name());
      tmp.fromNative(payload);
      syncSnapshotPreservingLocalVe(target, tmp, isGlobalRoot);
    }, this.#origin);
  }

  get service(): VeClient | undefined {
    return this.#service;
  }

  #state(connected: boolean): void {
    if (this.#connected === connected) return;
    this.#connected = connected;
    this.#runtimeNode().update("connected", connected);
    for (const fn of [...this.#stateListeners]) fn(connected);
  }

  #scheduleReconnect(): void {
    if (this.#closed || !this.#reconnectEnabled() || this.#reconnectTimer) return;
    this.#reconnectTimer = setTimeout(() => {
      this.#reconnectTimer = null;
      if (!this.#closed) void this.connect().catch(() => this.#scheduleReconnect());
    }, this.#reconnectMs());
  }

  async connect(): Promise<this> {
    if (this.#connected) return this;
    this.#closed = false;
    const liveUrl = this.#configNode().get<string>("url") || this.url;
    const service = this.#service = new VeClient(liveUrl, {
      socketFactory: this.#socketFactory, timeoutMs: this.#timeoutMs(),
    });
    service.onTraffic = (sent, received) => {
      const rt = this.#runtimeNode();
      if (sent) rt.set("bytes_sent", this.stats.bytesSent += sent);
      if (received) {
        rt.set("bytes_received", this.stats.bytesReceived += received);
        rt.set("messages_received", ++this.stats.messagesReceived);
      }
    };
    service.onEvent = (path, data) => {
      this.#runtimeNode().set("events_received", ++this.stats.eventsReceived);
      const sub = this.#subscriptions.get(path);
      if (sub?.once) this.#subscriptions.delete(path);
      this.#applyIncomingData(path, data, sub?.depth ?? -1);
    };
    try {
      await service.connect();
      await this.commands();
      if (this.#subscriptions.size) {
        for (const [p, sub] of [...this.#subscriptions]) {
          if (!sub.once) await this.subscribe(p, { depth: sub.depth, immediate: true });
        }
      } else {
        const targets = this.#resolveInitialTargets();
        if (targets?.length) {
          for (const item of targets) {
            if (typeof item === "string") await this.subscribe(item);
            else await this.subscribe(item.path, item);
          }
        } else if (this.#subscribeRootEnabled()) await this.subscribe("");
      }
      if (!service.connected) throw new Error("Disconnected during setup");
    } catch (error) {
      service.close();
      _clearRemoteOrigin(this.#cmd, this.#origin);
      this.#runtimeNode().update("last_error", String(error));
      throw error;
    }
    service.onDisconnect = (error) => {
      _clearRemoteOrigin(this.#cmd, this.#origin);
      this.#state(false);
      if (!this.#closed) {
        this.#runtimeNode().update("last_error", error.message);
        this.#scheduleReconnect();
      }
    };
    this.#runtimeNode().update("last_error", "");
    this.#state(true);
    return this;
  }

  close(): void {
    this.#closed = true;
    if (this.#reconnectTimer) clearTimeout(this.#reconnectTimer);
    this.#reconnectTimer = null;
    this.#subscriptions.clear();
    this.#service?.close();
    _clearRemoteOrigin(this.#cmd, this.#origin);
    this.#state(false);
  }

  // --- Unified Asset operations over NodeHttpServer (/a, /asset) ---

  async remoteAssets(): Promise<string[]> {
    const resp = await globalThis.fetch(`${this.#httpBase()}/a`);
    if (!resp.ok) throw new Error(`HTTP ${resp.status} /a`);
    const list = await resp.json();
    return Array.isArray(list) ? list.map(String) : [];
  }

  async fetchAsset(
    remotePath: string,
    mountAs?: string,
    options: { compress?: boolean } = {}
  ): Promise<Asset> {
    const p = normPath(remotePath);
    const qs = options.compress ? "?compress=1" : "";
    const shard = await Asset.fetch(`${this.#httpBase()}/asset/${p}${qs}`);
    const targetMount = mountAs === undefined ? p : normPath(mountAs);
    if (targetMount) this.#assets.mount(targetMount, shard);
    return shard;
  }

  async pushAsset(
    remotePath: string,
    shard: Asset,
    options: { compress?: boolean; checksum?: boolean } = {}
  ): Promise<void> {
    const p = normPath(remotePath);
    const bytes = shard.toBytes({ compress: options.compress, checksum: options.checksum });
    const resp = await globalThis.fetch(`${this.#httpBase()}/asset/${p}`, {
      method: "PUT",
      headers: { "Content-Type": "application/octet-stream" },
      body: bytes as unknown as BodyInit,
    });
    if (!resp.ok) throw new Error(`HTTP ${resp.status} PUT /asset/${p}`);
  }

  async unmountRemoteAsset(remotePath: string): Promise<void> {
    const p = normPath(remotePath);
    const resp = await globalThis.fetch(`${this.#httpBase()}/asset/${p}`, { method: "DELETE" });
    if (!resp.ok) throw new Error(`HTTP ${resp.status} DELETE /asset/${p}`);
  }

  async fetchData<T = unknown>(remotePath: string = ""): Promise<T> {
    const p = normPath(remotePath);
    const urlPath = p ? `/d/${p}` : "/d";
    const resp = await globalThis.fetch(`${this.#httpBase()}${urlPath}`);
    if (!resp.ok) throw new Error(`HTTP ${resp.status} ${urlPath}`);
    return (await resp.json()) as T;
  }

  // --- Standard VE Envelope v2.2 Data & Command Operations ---

  async get<T = unknown>(remotePath: string = "", defaultValue?: T): Promise<T> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "get", params: { path: p } });
    const data = resp.data as Record<string, unknown> | undefined;
    const val = data?.value;
    return (val === null || val === undefined ? (defaultValue === undefined ? null : defaultValue) : val) as T;
  }

  async set(remotePath: string, value: unknown): Promise<void> {
    const p = normPath(remotePath);
    const isPlainObj =
      value !== null &&
      typeof value === "object" &&
      !Array.isArray(value) &&
      !(value instanceof Uint8Array);
    const reply = await this.#request({ op: "set", params: { path: p, value } });
    if (reply.code !== 0) throw new Error(String(reply.message ?? "Remote write failed"));
    this.#applyIncomingData(p, value, isPlainObj ? -1 : 0);
  }

  async pull(
    remotePath: string = "",
    options: { depth?: number; format?: string } = {}
  ): Promise<unknown> {
    const p = normPath(remotePath);
    const depth = options.depth ?? -1;
    const params: Record<string, unknown> = { path: p, depth };
    if (options.format) params.format = options.format;
    const resp = await this.#request({ op: "pull", params });
    const data = resp.data as Record<string, unknown> | undefined;
    if (options.format) return data;
    if (data && "tree" in data) {
      this.#applyIncomingData(p, data.tree, depth);
      return data.tree;
    }
    return null;
  }

  async push(remotePath: string, tree: unknown, options: PushOptions = {}): Promise<void> {
    const p = normPath(remotePath);
    const params: Record<string, unknown> = {
      path: p,
      tree: tree instanceof Data ? tree.toNative() : tree,
      insert: options.insert ?? true,
      replace: options.replace ?? true,
      remove: options.remove ?? false,
      update: options.update ?? false,
    };
    if (options.flags !== undefined) params.flags = options.flags;
    const reply = await this.#request({ op: "push", params });
    if (reply.code !== 0) throw new Error(String(reply.message ?? "Remote write failed"));
    const flags = options.flags ?? ((params.insert ? COPY_INSERT : 0)
      | (params.replace ? COPY_REPLACE : 0) | (params.remove ? COPY_REMOVE : 0));
    batch(() => {
      const target = p ? this.#mountNode().at(p) : this.#mountNode();
      const incoming = new Data(target.name()).fromNative(params.tree);
      syncSnapshotPreservingLocalVe(target, incoming, !this.mountPath && !p, flags);
    }, this.#origin);
  }

  async meta(remotePath: string = ""): Promise<{ type: string; count: number } | null> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "meta", params: { path: p } });
    if (resp.code !== 0) return null;
    return (resp.data as { type: string; count: number }) ?? null;
  }

  async children(
    remotePath: string = "",
    options: ChildrenOptions = {}
  ): Promise<Array<{ key: string; value?: unknown; type?: string; count?: number }>> {
    const p = normPath(remotePath);
    const resp = await this.#request({
      op: "children",
      params: {
        path: p,
        offset: options.offset ?? 0,
        limit: options.limit ?? -1,
        value: options.value ?? false,
        meta: options.meta ?? false,
      },
    });
    const data = resp.data as { children?: unknown } | undefined;
    return Array.isArray(data?.children) ? data.children : [];
  }

  async erase(remotePath: string): Promise<boolean> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "erase", params: { path: p } });
    if (p && resp.code === 0) {
      batch(() => {
        this.#mountNode().erase(p);
      }, this.#origin);
    }
    return resp.code === 0;
  }

  async reorder(remotePath: string, spec: ReorderSpec): Promise<boolean> {
    const p = normPath(remotePath);
    const params: Record<string, unknown> =
      "order" in spec
        ? { path: p, order: [...spec.order] }
        : { path: p, from: spec.from, to: spec.to };
    const resp = await this.#request({ op: "reorder", params });
    const data = resp.data as { changed?: boolean } | undefined;
    if (resp.code !== 0 || data?.changed === false) return false;
    batch(() => {
      const target = p ? this.#mountNode().find(p) : this.#mountNode();
      if (!target) return;
      if ("order" in spec) target.reorder(spec.order);
      else target.reorder(spec.from, spec.to);
    }, this.#origin);
    return true;
  }

  async trigger(remotePath: string = ""): Promise<boolean> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "trigger", params: { path: p } });
    return resp.code === 0;
  }

  async subscribe(
    remotePath: string = "",
    options: SubscribeOptions = {}
  ): Promise<unknown> {
    const p = normPath(remotePath);
    const depth = options.depth ?? -1;
    const immediate = options.immediate ?? true;
    const once = options.once ?? false;
    if (this.#service?.httpOnly) throw new Error("Subscriptions require a streaming transport");
    this.#subscriptions.set(p, { depth, once });

    const resp = await this.#request({
      op: "subscribe",
      params: { path: p, depth, immediate, once },
    });
    if (resp.code !== 0) {
      this.#subscriptions.delete(p);
      throw new Error(String(resp.message ?? "Subscription failed"));
    }
    if (immediate && "data" in resp) {
      this.#applyIncomingData(p, resp.data, depth);
    }
    return resp.data;
  }

  async unsubscribe(remotePath: string = ""): Promise<void> {
    const p = normPath(remotePath);
    this.#subscriptions.delete(p);
    if (this.#connected) {
      await this.#request({ op: "unsubscribe", params: { path: p } });
    }
  }

  async commands(): Promise<Array<{ name: string; help: string }>> {
    const resp = await this.#request({ op: "commands" });
    if (resp.code !== 0) throw new Error(String(resp.message ?? "Command discovery failed"));
    const data = resp.data as { commands?: Array<{ name: string; help?: string }> } | undefined;
    const list = Array.isArray(data?.commands) ? data.commands : [];
    _clearRemoteOrigin(this.#cmd, this.#origin);
    _setRemoteFallback(this.#cmd, this.#origin, (k, p) => this.call(k, p));
    for (const item of list) {
      if (!item?.name) continue;
      const meta: CommandMeta = {
        name: item.name,
        description: item.help ?? "",
        input_schema: { type: "object", properties: {} },
        output_schema: { type: "object" },
        origin: this.#origin,
      };
      _regRemoteCommand(this.#cmd, meta, this.#origin, (k, p) => this.call(k, p));
    }
    return list.map((c) => ({ name: c.name, help: c.help ?? "" }));
  }

  async describe(name: string): Promise<CommandMeta | null> {
    const resp = await this.#request({ op: "describe", params: { name } });
    if (resp.code !== 0) return null;
    return (resp.data as CommandMeta) ?? null;
  }

  async call<T = unknown>(
    key: string,
    params: Record<string, unknown> = {},
    options: AsyncCallOptions = {}
  ): Promise<Result<T>> {
    const isAsync = Boolean(options.async);
    const waitResult = options.waitResult ?? true;
    const payload: Record<string, unknown> = { cmd: key, params };
    if (isAsync) payload.async = true;

    const resp = await this.#request(payload, {
      waitAsyncResult: isAsync && waitResult,
      onAccepted: options.onAccepted,
    });
    if (resp.accepted === true && (!waitResult || this.#service?.httpOnly)) {
      return Result.accept<T>();
    }
    return new Result<T>(
      typeof resp.code === "number" ? resp.code : 0,
      typeof resp.message === "string" ? resp.message : "",
      (resp.data ?? null) as T
    );
  }

  async batch(
    requests: Array<Record<string, unknown>>,
    options: AsyncCallOptions = {}
  ): Promise<unknown[]> {
    const isAsync = Boolean(options.async);
    const waitResult = options.waitResult ?? true;
    const payload: Record<string, unknown> = { batch: requests };
    if (isAsync) payload.async = true;
    const resp = await this.#request(payload, {
      waitAsyncResult: isAsync && waitResult,
      onAccepted: options.onAccepted,
    });
    return Array.isArray(resp.data) ? resp.data : [];
  }

  async #request(
    payload: Record<string, unknown>,
    opts: { waitAsyncResult?: boolean; onAccepted?: () => void } = {}
  ): Promise<Record<string, unknown>> {
    if (!this.#service?.connected) throw new Error("Not connected");
    this.#service.timeoutMs = this.#timeoutMs();
    try {
      return await this.#service.send(payload, opts);
    } catch (error) {
      this.#runtimeNode().update("last_error", String(error));
      throw error;
    }
  }
}

const activeClients = new Map<string, NodeClient>();

export function connect(url: string, options: ConnectOptions = {}): Promise<NodeClient> {
  return mount("", url, options);
}

export async function mount(
  mountPath: string,
  url: string,
  options: ConnectOptions = {}
): Promise<NodeClient> {
  const norm = normPath(mountPath);
  const existing = activeClients.get(norm);
  if (existing) existing.close();
  const client = new NodeClient(url, norm, options);
  activeClients.set(norm, client);
  try {
    return await client.connect();
  } catch (error) {
    if (activeClients.get(norm) === client) activeClients.delete(norm);
    throw error;
  }
}

export function unmount(mountPath: string = ""): void {
  const norm = normPath(mountPath);
  const client = activeClients.get(norm);
  if (client) {
    client.close();
    activeClients.delete(norm);
  }
}
