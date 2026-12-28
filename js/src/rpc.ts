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

function abortError(signal?: AbortSignal): Error {
  const reason = signal?.reason;
  return reason instanceof Error ? reason : new Error(reason ? String(reason) : "Aborted");
}

function createFetchSignal(timeoutMs: number, ...signals: Array<AbortSignal | undefined>): {
  signal: AbortSignal;
  timedOut: () => boolean;
  cleanup: () => void;
} {
  const controller = new AbortController();
  let isTimeout = false;
  const attached: Array<[AbortSignal, () => void]> = [];
  const abortWith = (reason: unknown) => {
    if (!controller.signal.aborted) controller.abort(reason);
  };
  for (const sig of signals) {
    if (!sig) continue;
    if (sig.aborted) {
      abortWith(abortError(sig));
      return { signal: controller.signal, timedOut: () => false, cleanup: () => {} };
    }
    const onAbort = () => abortWith(abortError(sig));
    sig.addEventListener("abort", onAbort, { once: true });
    attached.push([sig, onAbort]);
  }
  const timer = timeoutMs > 0 && Number.isFinite(timeoutMs)
    ? setTimeout(() => {
        isTimeout = true;
        abortWith(new Error("Request timeout"));
      }, timeoutMs)
    : null;
  const cleanup = () => {
    if (timer !== null) clearTimeout(timer);
    for (const [sig, onAbort] of attached) sig.removeEventListener("abort", onAbort);
    attached.length = 0;
  };
  return { signal: controller.signal, timedOut: () => isTimeout, cleanup };
}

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

export interface RequestOptions {
  timeoutMs?: number;
  signal?: AbortSignal;
}

export interface HttpRequestOptions extends RequestOptions {
  headers?: Record<string, string>;
}

export interface AsyncCallOptions extends RequestOptions {
  async?: boolean;
  waitResult?: boolean;
  onAccepted?: () => void;
}

export interface PushOptions extends RequestOptions {
  flags?: number;
  insert?: boolean;
  replace?: boolean;
  remove?: boolean;
  update?: boolean;
}

export interface ChildrenOptions extends RequestOptions {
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
  reconnectMaxMs?: number;
  maxReconnectAttempts?: number;
  timeoutMs?: number;
  socketFactory?: (url: string) => SocketAdapter;
  rootGetter?: () => Data;
  assets?: AssetMountTable;
  registry?: CommandRegistry;
}

export class NodeClient {
  readonly registry: CommandRegistry;

  #mountPath: string;
  #socketFactory?: (url: string) => SocketAdapter;
  #rootGetter: () => Data;
  #assets: AssetMountTable;
  #cmd: CommandRegistry;
  #linkPath: string;
  #origin: string;
  #service?: VeClient;
  #activeUrl = "";
  #connected = false;
  #status = "disconnected";
  #closed = false;
  #generation = 0;
  #connectingPromise: Promise<this> | null = null;
  #reconnectAttempts = 0;
  #subscriptions = new Map<string, { depth: number; once: boolean }>();
  #initialTargets: SubscribeTarget[] | undefined;
  #reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  #urlUnsub: Unsub | null = null;

  constructor(url: string, mountPath: string = "", options: ConnectOptions = {}) {
    this.#mountPath = normPath(mountPath);
    this.#rootGetter = options.rootGetter ?? globalData.root;
    this.#assets = options.assets ?? globalAsset;
    this.#cmd = options.registry ?? (this.#mountPath ? new CommandRegistry(() => this.#mountNode()) : globalCommand);
    this.registry = this.#cmd;
    this.#socketFactory = options.socketFactory;
    this.#initialTargets = options.subscribePaths;
    const linkKey = this.#mountPath || "root";
    this.#linkPath = `ve/client/node/${linkKey}`;
    this.#origin = `link:${linkKey}:${Math.random().toString(36).slice(2, 8)}`;

    const cfg = this.#configNode();
    const resolvedUrl = url || cfg.get<string>("url") || "";
    const resolvedHttp = (
      options.httpUrl ??
      (/^https?:\/\//.test(resolvedUrl) ? resolvedUrl : undefined) ??
      (!url || url === cfg.get("url") ? cfg.get<string>("http_url") : undefined) ??
      deriveHttpUrl(resolvedUrl)
    ).replace(/\/+$/, "");

    const subscribeRoot = options.subscribeRoot ?? Boolean(cfg.get("subscribe_root") ?? false);
    const preSubPaths = cfg.find("subscribe_paths")?.toNative();
    const subscribePathStrings = options.subscribePaths
      ? options.subscribePaths.map((t) => (typeof t === "string" ? t : t.path))
      : Array.isArray(preSubPaths)
        ? preSubPaths.map(String)
        : undefined;
    const reconnect = options.reconnect ?? Boolean(cfg.get("reconnect") ?? true);
    const reconnectMs = options.reconnectMs ?? (Number(cfg.get("reconnect_ms")) || 1000);
    const reconnectMaxMs = options.reconnectMaxMs ?? (Number(cfg.get("reconnect_max_ms")) || 30000);
    const maxReconnectAttempts = options.maxReconnectAttempts ?? (Number(cfg.get("max_reconnect_attempts")) || 0);
    const timeoutMs = options.timeoutMs ?? (Number(cfg.get("timeout_ms")) || 15000);

    batch(() => {
      cfg.update("url", resolvedUrl);
      cfg.update("http_url", resolvedHttp);
      cfg.update("mount_path", this.#mountPath);
      cfg.update("subscribe_root", subscribeRoot);
      if (subscribePathStrings) {
        cfg.at("subscribe_paths").fromNative(subscribePathStrings, COPY_STRICT);
      }
      cfg.update("reconnect", reconnect);
      cfg.update("reconnect_ms", reconnectMs);
      cfg.update("reconnect_max_ms", reconnectMaxMs);
      cfg.update("max_reconnect_attempts", maxReconnectAttempts);
      cfg.update("timeout_ms", timeoutMs);

      const rt = this.#runtimeNode();
      rt.update("connected", false);
      rt.update("state", "disconnected");
      rt.update("reconnect_attempts", 0);
      rt.update("last_error", "");
      rt.update("bytes_sent", 0);
      rt.update("bytes_received", 0);
      rt.update("messages_received", 0);
      rt.update("events_received", 0);
    });
  }

  data(): Data {
    return this.#rootGetter().at(this.#linkPath);
  }

  get url(): string {
    return this.#configNode().get<string>("url") || "";
  }

  get httpUrl(): string {
    return this.#httpBase();
  }

  get mountPath(): string {
    return this.#mountPath;
  }

  get connected(): boolean {
    return this.#connected;
  }

  #configNode(): Data {
    return this.data().at("config");
  }

  #runtimeNode(): Data {
    return this.data().at("runtime");
  }

  #httpBase(): string {
    return (this.#configNode().get<string>("http_url") || deriveHttpUrl(this.url)).replace(/\/+$/, "");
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

  #reconnectMaxMs(): number {
    return Number(this.#configNode().get("reconnect_max_ms")) || 30000;
  }

  #maxReconnectAttempts(): number {
    return Number(this.#configNode().get("max_reconnect_attempts")) || 0;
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

  #setStatus(next: "disconnected" | "connecting" | "connected" | "reconnecting" | "failed"): void {
    const nextConnected = next === "connected";
    const statusChanged = this.#status !== next;
    const connChanged = this.#connected !== nextConnected;
    this.#status = next;
    this.#connected = nextConnected;
    if (statusChanged || connChanged) {
      batch(() => {
        const rt = this.#runtimeNode();
        if (connChanged) rt.update("connected", nextConnected);
        if (statusChanged) rt.update("state", next);
      });
    }
  }

  #watchConfigUrl(): void {
    if (this.#urlUnsub) return;
    this.#urlUnsub = this.#configNode().at("url").onChanged((ev) => {
      const nextUrl = typeof ev.value === "string" ? ev.value : "";
      if (!nextUrl || this.#closed || nextUrl === this.#activeUrl) return;
      if (this.#reconnectTimer) {
        clearTimeout(this.#reconnectTimer);
        this.#reconnectTimer = null;
      }
      this.#generation++;
      this.#connectingPromise = null;
      const old = this.#service;
      this.#service = undefined;
      old?.close();
      _clearRemoteOrigin(this.#cmd, this.#origin);
      this.#connected = false;
      void this.#connectInternal(false).catch(() => {
        if (!this.#closed && this.#reconnectEnabled()) this.#scheduleReconnect(this.#generation);
      });
    });
  }

  #scheduleReconnect(gen: number): void {
    if (this.#closed || gen !== this.#generation || !this.#reconnectEnabled() || this.#reconnectTimer) return;
    const maxAttempts = this.#maxReconnectAttempts();
    if (maxAttempts > 0 && this.#reconnectAttempts >= maxAttempts) {
      this.#setStatus("failed");
      return;
    }
    const attempt = this.#reconnectAttempts++;
    this.#runtimeNode().update("reconnect_attempts", this.#reconnectAttempts);
    this.#setStatus("reconnecting");
    const base = Math.max(10, this.#reconnectMs());
    const cap = Math.max(base, this.#reconnectMaxMs());
    const exp = Math.min(cap, base * Math.pow(2, Math.min(attempt, 16)));
    const delayMs = Math.max(1, Math.round(exp * (0.75 + Math.random() * 0.25)));
    this.#reconnectTimer = setTimeout(() => {
      this.#reconnectTimer = null;
      if (this.#closed || gen !== this.#generation) return;
      void this.#connectInternal(true).catch(() => {
        if (!this.#closed) this.#scheduleReconnect(this.#generation);
      });
    }, delayMs);
  }

  connect(): Promise<this> {
    if (this.#connected) return Promise.resolve(this);
    if (this.#connectingPromise) return this.#connectingPromise;
    return this.#connectInternal(false);
  }

  #connectInternal(fromReconnect: boolean): Promise<this> {
    if (this.#connected) return Promise.resolve(this);
    if (this.#connectingPromise) return this.#connectingPromise;
    if (this.#reconnectTimer) {
      clearTimeout(this.#reconnectTimer);
      this.#reconnectTimer = null;
    }
    this.#closed = false;
    this.#watchConfigUrl();
    const gen = ++this.#generation;
    if (!fromReconnect) {
      this.#reconnectAttempts = 0;
      this.#runtimeNode().update("reconnect_attempts", 0);
      this.#setStatus("connecting");
    } else {
      this.#setStatus("reconnecting");
    }

    const run = (async (): Promise<this> => {
      const liveUrl = this.url;
      this.#activeUrl = liveUrl;
      const service = new VeClient(liveUrl, {
        socketFactory: this.#socketFactory, timeoutMs: this.#timeoutMs(),
      });
      this.#service = service;
      service.onTraffic = (sent, received) => {
        if (gen !== this.#generation) return;
        const rt = this.#runtimeNode();
        if (sent) rt.set("bytes_sent", Number(rt.get("bytes_sent") ?? 0) + sent);
        if (received) {
          rt.set("bytes_received", Number(rt.get("bytes_received") ?? 0) + received);
          rt.set("messages_received", Number(rt.get("messages_received") ?? 0) + 1);
        }
      };
      service.onEvent = (path, data) => {
        if (gen !== this.#generation) return;
        const rt = this.#runtimeNode();
        rt.set("events_received", Number(rt.get("events_received") ?? 0) + 1);
        const sub = this.#subscriptions.get(path);
        if (sub?.once) this.#subscriptions.delete(path);
        this.#applyIncomingData(path, data, sub?.depth ?? -1);
      };
      try {
        await service.connect({ timeoutMs: this.#timeoutMs() });
        if (gen !== this.#generation || this.#closed) throw new Error("Connection superseded");
        await this.commands();
        if (gen !== this.#generation || this.#closed) throw new Error("Connection superseded");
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
        if (gen !== this.#generation || this.#closed || !service.connected) {
          throw new Error("Disconnected during setup");
        }
      } catch (error) {
        service.close();
        if (gen === this.#generation) {
          _clearRemoteOrigin(this.#cmd, this.#origin);
          this.#runtimeNode().update("last_error", String(error));
          if (!this.#closed && !fromReconnect) {
            this.#setStatus("failed");
          }
        }
        throw error;
      }
      service.onDisconnect = (error) => {
        if (gen !== this.#generation) return;
        _clearRemoteOrigin(this.#cmd, this.#origin);
        if (this.#closed) {
          this.#setStatus("disconnected");
          return;
        }
        this.#runtimeNode().update("last_error", error.message);
        if (this.#reconnectEnabled()) {
          this.#scheduleReconnect(gen);
        } else {
          this.#setStatus("disconnected");
        }
      };
      this.#reconnectAttempts = 0;
      this.#runtimeNode().update("reconnect_attempts", 0);
      this.#runtimeNode().update("last_error", "");
      this.#setStatus("connected");
      return this;
    })();

    this.#connectingPromise = run;
    const clear = () => {
      if (this.#connectingPromise === run) this.#connectingPromise = null;
    };
    run.then(clear, clear);
    return run;
  }

  close(): void {
    this.#closed = true;
    this.#generation++;
    this.#connectingPromise = null;
    this.#urlUnsub?.();
    this.#urlUnsub = null;
    this.#activeUrl = "";
    if (this.#reconnectTimer) clearTimeout(this.#reconnectTimer);
    this.#reconnectTimer = null;
    this.#subscriptions.clear();
    this.#service?.close();
    this.#service = undefined;
    _clearRemoteOrigin(this.#cmd, this.#origin);
    this.#setStatus("disconnected");
  }

  // --- Unified Asset operations over NodeHttpServer (/a, /asset) ---

  async #fetch<T>(
    url: string,
    init: RequestInit,
    options: HttpRequestOptions,
    read: (resp: Response) => Promise<T>
  ): Promise<T> {
    if (options.signal?.aborted) throw abortError(options.signal);
    const timeoutMs = options.timeoutMs ?? this.#timeoutMs();
    const req = createFetchSignal(timeoutMs, options.signal);
    const headers = options.headers
      ? { ...(init.headers as Record<string, string> | undefined), ...options.headers }
      : init.headers;
    try {
      const resp = await globalThis.fetch(url, { ...init, headers, signal: req.signal });
      return await read(resp);
    } catch (error) {
      if (req.timedOut()) throw new Error("Request timeout");
      if (options.signal?.aborted) throw abortError(options.signal);
      throw error;
    } finally {
      req.cleanup();
    }
  }

  async remoteAssets(options: HttpRequestOptions = {}): Promise<string[]> {
    return this.#fetch(`${this.#httpBase()}/a`, {}, options, async (resp) => {
      if (!resp.ok) throw new Error(`HTTP ${resp.status} /a`);
      const list = await resp.json();
      return Array.isArray(list) ? list.map(String) : [];
    });
  }

  async fetchAsset(
    remotePath: string,
    mountAs?: string,
    options: { compress?: boolean } & HttpRequestOptions = {}
  ): Promise<Asset> {
    const p = normPath(remotePath);
    const qs = options.compress ? "?compress=1" : "";
    const shard = await this.#fetch(`${this.#httpBase()}/asset/${p}${qs}`, {}, options, async (resp) => {
      if (!resp.ok) throw new Error(`HTTP ${resp.status} GET /asset/${p}`);
      return Asset.fromBytes(new Uint8Array(await resp.arrayBuffer()));
    });
    const targetMount = mountAs === undefined ? p : normPath(mountAs);
    if (targetMount) this.#assets.mount(targetMount, shard);
    return shard;
  }

  async pushAsset(
    remotePath: string,
    shard: Asset,
    options: { compress?: boolean; checksum?: boolean } & HttpRequestOptions = {}
  ): Promise<void> {
    const p = normPath(remotePath);
    const bytes = shard.toBytes({ compress: options.compress, checksum: options.checksum });
    await this.#fetch(
      `${this.#httpBase()}/asset/${p}`,
      {
        method: "PUT",
        headers: { "Content-Type": "application/octet-stream" },
        body: bytes as unknown as BodyInit,
      },
      options,
      async (resp) => {
        if (!resp.ok) throw new Error(`HTTP ${resp.status} PUT /asset/${p}`);
      }
    );
  }

  async unmountRemoteAsset(remotePath: string, options: HttpRequestOptions = {}): Promise<void> {
    const p = normPath(remotePath);
    await this.#fetch(`${this.#httpBase()}/asset/${p}`, { method: "DELETE" }, options, async (resp) => {
      if (!resp.ok) throw new Error(`HTTP ${resp.status} DELETE /asset/${p}`);
    });
  }

  async fetchData<T = unknown>(remotePath: string = "", options: HttpRequestOptions = {}): Promise<T> {
    const p = normPath(remotePath);
    const urlPath = p ? `/d/${p}` : "/d";
    return this.#fetch(`${this.#httpBase()}${urlPath}`, {}, options, async (resp) => {
      if (!resp.ok) throw new Error(`HTTP ${resp.status} ${urlPath}`);
      return (await resp.json()) as T;
    });
  }

  // --- Standard VE Envelope v2.2 Data & Command Operations ---

  async get<T = unknown>(remotePath: string = "", defaultValue?: T, options: RequestOptions = {}): Promise<T> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "get", params: { path: p } }, options);
    const data = resp.data as Record<string, unknown> | undefined;
    const val = data?.value;
    return (val === null || val === undefined ? (defaultValue === undefined ? null : defaultValue) : val) as T;
  }

  async set(remotePath: string, value: unknown, options: RequestOptions = {}): Promise<void> {
    const p = normPath(remotePath);
    const isPlainObj =
      value !== null &&
      typeof value === "object" &&
      !Array.isArray(value) &&
      !(value instanceof Uint8Array);
    const reply = await this.#request({ op: "set", params: { path: p, value } }, options);
    if (typeof reply.code !== "number" || reply.code < 0) {
      throw Object.assign(new Error(String(reply.message ?? "Remote write failed")), {
        code: typeof reply.code === "number" ? reply.code : -1,
        ...(reply.data !== undefined ? { data: reply.data } : {}),
      });
    }
    this.#applyIncomingData(p, value, isPlainObj ? -1 : 0);
  }

  async pull(
    remotePath: string = "",
    options: { depth?: number; format?: string } & RequestOptions = {}
  ): Promise<unknown> {
    const p = normPath(remotePath);
    const depth = options.depth ?? -1;
    const params: Record<string, unknown> = { path: p, depth };
    if (options.format) params.format = options.format;
    const resp = await this.#request({ op: "pull", params }, { timeoutMs: options.timeoutMs, signal: options.signal });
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
    const reply = await this.#request({ op: "push", params }, { timeoutMs: options.timeoutMs, signal: options.signal });
    if (typeof reply.code !== "number" || reply.code < 0) {
      throw Object.assign(new Error(String(reply.message ?? "Remote write failed")), {
        code: typeof reply.code === "number" ? reply.code : -1,
        ...(reply.data !== undefined ? { data: reply.data } : {}),
      });
    }
    const flags = options.flags ?? ((params.insert ? COPY_INSERT : 0)
      | (params.replace ? COPY_REPLACE : 0) | (params.remove ? COPY_REMOVE : 0));
    batch(() => {
      const target = p ? this.#mountNode().at(p) : this.#mountNode();
      const incoming = new Data(target.name()).fromNative(params.tree);
      syncSnapshotPreservingLocalVe(target, incoming, !this.mountPath && !p, flags);
    }, this.#origin);
  }

  async meta(remotePath: string = "", options: RequestOptions = {}): Promise<{ type: string; count: number } | null> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "meta", params: { path: p } }, options);
    if (resp.code !== 0) return null;
    return (resp.data as { type: string; count: number }) ?? null;
  }

  async children(
    remotePath: string = "",
    options: ChildrenOptions = {}
  ): Promise<Array<{ key: string; value?: unknown; type?: string; count?: number }>> {
    const p = normPath(remotePath);
    const resp = await this.#request(
      {
        op: "children",
        params: {
          path: p,
          offset: options.offset ?? 0,
          limit: options.limit ?? -1,
          value: options.value ?? false,
          meta: options.meta ?? false,
        },
      },
      { timeoutMs: options.timeoutMs, signal: options.signal }
    );
    const data = resp.data as { children?: unknown } | undefined;
    return Array.isArray(data?.children) ? data.children : [];
  }

  async erase(remotePath: string, options: RequestOptions = {}): Promise<boolean> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "erase", params: { path: p } }, options);
    if (p && resp.code === 0) {
      batch(() => {
        this.#mountNode().erase(p);
      }, this.#origin);
    }
    return resp.code === 0;
  }

  async reorder(remotePath: string, spec: ReorderSpec, options: RequestOptions = {}): Promise<boolean> {
    const p = normPath(remotePath);
    const params: Record<string, unknown> =
      "order" in spec
        ? { path: p, order: [...spec.order] }
        : { path: p, from: spec.from, to: spec.to };
    const resp = await this.#request({ op: "reorder", params }, options);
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

  async trigger(remotePath: string = "", options: RequestOptions = {}): Promise<boolean> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "trigger", params: { path: p } }, options);
    return resp.code === 0;
  }

  async subscribe(
    remotePath: string = "",
    options: SubscribeOptions & RequestOptions = {}
  ): Promise<unknown> {
    const p = normPath(remotePath);
    const depth = options.depth ?? -1;
    const immediate = options.immediate ?? true;
    const once = options.once ?? false;
    if (this.#service?.httpOnly) throw new Error("Subscriptions require a streaming transport");
    this.#subscriptions.set(p, { depth, once });

    const resp = await this.#request(
      {
        op: "subscribe",
        params: { path: p, depth, immediate, once },
      },
      { timeoutMs: options.timeoutMs, signal: options.signal }
    );
    if (resp.code !== 0) {
      this.#subscriptions.delete(p);
      throw new Error(String(resp.message ?? "Subscription failed"));
    }
    if (immediate && "data" in resp) {
      this.#applyIncomingData(p, resp.data, depth);
    }
    return resp.data;
  }

  async unsubscribe(remotePath: string = "", options: RequestOptions = {}): Promise<void> {
    const p = normPath(remotePath);
    this.#subscriptions.delete(p);
    if (this.#connected) {
      await this.#request({ op: "unsubscribe", params: { path: p } }, options);
    }
  }

  async commands(options: RequestOptions = {}): Promise<Array<{ name: string; help: string }>> {
    const resp = await this.#request({ op: "commands" }, options);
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

  async describe(name: string, options: RequestOptions = {}): Promise<CommandMeta | null> {
    const resp = await this.#request({ op: "describe", params: { name } }, options);
    if (resp.code !== 0) return null;
    return (resp.data as CommandMeta) ?? null;
  }

  async call<T = unknown>(
    key: string,
    params: unknown = {},
    options: AsyncCallOptions = {}
  ): Promise<Result<T>> {
    const isAsync = Boolean(options.async);
    const waitResult = options.waitResult ?? true;
    const payload: Record<string, unknown> = { cmd: key, params: params === undefined ? {} : params };
    if (isAsync) payload.async = true;

    const resp = await this.#request(payload, {
      waitAsyncResult: isAsync && waitResult,
      onAccepted: options.onAccepted,
      timeoutMs: options.timeoutMs,
      signal: options.signal,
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
      timeoutMs: options.timeoutMs,
      signal: options.signal,
    });
    return Array.isArray(resp.data) ? resp.data : [];
  }

  async #request(
    payload: Record<string, unknown>,
    opts: { waitAsyncResult?: boolean; onAccepted?: () => void; timeoutMs?: number; signal?: AbortSignal } = {}
  ): Promise<Record<string, unknown>> {
    if (!this.#service?.connected) throw new Error("Not connected");
    const { timeoutMs, signal, ...rest } = opts;
    try {
      return await this.#service.send(payload, {
        ...rest,
        timeoutMs: timeoutMs ?? this.#timeoutMs(),
        signal,
      });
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
