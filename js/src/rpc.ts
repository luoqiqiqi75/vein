/**
 * Unified VE NodeClient for Browser & Node.js (Data + Asset + Command).
 *
 * Delegates all Envelope v2.2 protocol operations to `VeClient` (`veservice`) and adds:
 *   - Tree-bound config at `ve/service/node/client/<linkKey>/config/{url,http_url,mount_path,subscribe_root,subscribe_paths,reconnect,reconnect_ms,reconnect_max_ms,max_reconnect_attempts,timeout_ms}`.
 *   - Live telemetry & state at `ve/service/node/client/<linkKey>/runtime/{connected,state,reconnect_attempts,last_error,bytes_sent,bytes_received,messages_received,events_received,commands}`.
 *   - Automatic local `Data` tree mirroring, reconnect + subscription restore, and HTTP Asset routes (`/a`, `/asset`, `/d`).
 */

import { Asset, AssetMountTable, asset as globalAsset } from "./asset.js";
import { type CommandMeta, Result } from "./command.js";
import {
  COPY_DEFAULT,
  COPY_INSERT,
  COPY_REPLACE,
  COPY_REMOVE,
  COPY_STRICT,
  COPY_UPDATE,
  Data,
  type Unsub,
  data as globalData,
  pairChildren,
  splitPath,
} from "./data.js";

import {
  VeClient,
  type ChildrenOptions,
  type PullOptions,
  type PushOptions,
  type RequestOptions,
  type SocketAdapter,
  type SubscribeOptions,
} from "./veservice.js";
export type {
  ChildrenOptions,
  PullOptions,
  PushOptions,
  RequestOptions,
  SocketAdapter,
  SubscribeOptions,
} from "./veservice.js";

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

function httpPath(path: string): string {
  return path.split("/").map(encodeURIComponent).join("/");
}

function deriveHttpUrl(wsUrl: string): string {
  if (/^https?:\/\//.test(wsUrl)) return wsUrl.replace(/\/+$/, "");
  if (!wsUrl) return "";
  try {
    const u = new URL(wsUrl);
    const proto = u.protocol === "wss:" || u.protocol === "https:" ? "https:" : "http:";
    return `${proto}//${u.host}`;
  } catch {
    return "";
  }
}

/** Sync incoming root snapshot onto the local process root without clobbering local `ve/`. */
function syncGlobalRoot(target: Data, incoming: Data, flags: number): void {
  if (flags & COPY_REMOVE) {
    for (const [child, match] of pairChildren(target, incoming)) {
      if (child.name() !== "ve" && child.name() !== match?.name()) target.take(child);
    }
  }
  for (let [srcChild, dst] of pairChildren(incoming, target)) {
    if (srcChild.name() === "ve" || dst?.name() === "ve") continue;
    if (!dst) {
      if (!(flags & COPY_INSERT)) continue;
      dst = target.append(srcChild.name());
    }
    dst.copy(srcChild, flags | COPY_UPDATE);
  }
  if ((flags & COPY_REPLACE) || target.get() === null) target.update(incoming.get());
}

export type SubscribeTarget = string | { path: string; depth?: number; immediate?: boolean; once?: boolean };

export interface HttpRequestOptions extends RequestOptions {
  headers?: Record<string, string>;
}

export interface AsyncCallOptions extends RequestOptions {
  async?: boolean;
  waitResult?: boolean;
  onAccepted?: () => void;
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
}

export interface RpcRunOptions extends AsyncCallOptions {
  mount?: string;
  rootGetter?: () => Data;
}

interface SubRecord {
  depth: number;
  once: boolean;
  canonical?: string;
  stop?: () => Promise<void>;
}

export class NodeClient {
  #mountPath: string;
  #socketFactory?: (url: string) => SocketAdapter;
  #rootGetter: () => Data;
  #assets: AssetMountTable;
  #linkPath: string;
  #service?: VeClient;
  #activeUrl = "";
  #connected = false;
  #status = "disconnected";
  #closed = false;
  #generation = 0;
  #connectingPromise: Promise<this> | null = null;
  #reconnectAttempts = 0;
  #subscriptions = new Map<string, SubRecord>();
  #reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  #urlUnsub: Unsub | null = null;

  constructor(url: string, mountPath: string = "", options: ConnectOptions = {}) {
    this.#mountPath = normPath(mountPath);
    this.#rootGetter = options.rootGetter ?? globalData.root;
    this.#assets = options.assets ?? globalAsset;
    const linkKey = this.#mountPath || "root";
    this.#linkPath = `ve/service/node/client/${linkKey}`;
    this.#socketFactory = options.socketFactory;

    const cfg = this.#configNode();
    const resolvedUrl = url || cfg.get<string>("url") || "";
    // An empty override follows config/url through the httpUrl getter.
    const httpOverride = options.httpUrl ??
      (resolvedUrl === cfg.get("url") ? cfg.get<string>("http_url") : undefined) ?? "";
    const subscribeRoot = options.subscribeRoot ?? Boolean(cfg.get("subscribe_root") ?? false);
    const reconnect = options.reconnect ?? Boolean(cfg.get("reconnect") ?? true);
    const reconnectMs = options.reconnectMs ?? (Number(cfg.get("reconnect_ms")) || 1000);
    const reconnectMaxMs = options.reconnectMaxMs ?? (Number(cfg.get("reconnect_max_ms")) || 30000);
    const maxReconnectAttempts = options.maxReconnectAttempts ?? (Number(cfg.get("max_reconnect_attempts")) || 0);
    const timeoutMs = options.timeoutMs ?? (Number(cfg.get("timeout_ms")) || 15000);

    cfg.update("url", resolvedUrl);
    cfg.update("http_url", httpOverride);
    cfg.update("mount_path", this.#mountPath);
    cfg.update("subscribe_root", subscribeRoot);
    if (options.subscribePaths !== undefined) {
      cfg.at("subscribe_paths").fromNative(options.subscribePaths, COPY_STRICT);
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

  #reqOpts(options: RequestOptions = {}): RequestOptions {
    return {
      timeoutMs: options.timeoutMs ?? this.#timeoutMs(),
      signal: options.signal,
    };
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
    const node = this.#configNode().find("subscribe_paths");
    if (!node) return undefined;
    const val = node.toNative();
    if (!Array.isArray(val) || val.length === 0) return undefined;
    const out: SubscribeTarget[] = [];
    for (const item of val) {
      if (typeof item === "string") out.push(item);
      else if (item && typeof item === "object" && !Array.isArray(item) && typeof (item as { path?: unknown }).path === "string") {
        out.push(item as Exclude<SubscribeTarget, string>);
      }
    }
    return out.length > 0 ? out : undefined;
  }

  #mountNode(): Data {
    const root = this.#rootGetter();
    return this.mountPath ? root.at(this.mountPath) : root;
  }

  #applyIncomingData(remotePath: string, payload: unknown, depth = -1, flags = COPY_STRICT): void {
    const p = normPath(remotePath);
    const mount = this.#mountNode();
    const target = p ? mount.at(p) : mount;
    if (depth === 0) target.update(payload);
    else if (target === this.#rootGetter()) {
      syncGlobalRoot(target, new Data(target.name()).fromNative(payload), flags);
    } else {
      target.fromNative(payload, flags | COPY_UPDATE);
    }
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
      const rt = this.#runtimeNode();
      if (connChanged) rt.update("connected", nextConnected);
      if (statusChanged) rt.update("state", next);
    }
  }

  #clearRemoteCommands(): void {
    this.#runtimeNode().erase("commands");
  }

  #watchConfigUrl(): void {
    if (this.#urlUnsub) return;
    this.#urlUnsub = this.#configNode().at("url").onChanged((ev) => {
      const nextUrl = typeof ev.value === "string" ? ev.value : "";
      if (!nextUrl || this.#closed || nextUrl === this.#activeUrl) return;
      this.#generation++;
      this.#connectingPromise = null;
      const old = this.#service;
      this.#service = undefined;
      old?.close();
      this.#clearRemoteCommands();
      this.#setStatus("connecting");
      if (this.#closed) return;
      if (this.#reconnectTimer) {
        clearTimeout(this.#reconnectTimer);
        this.#reconnectTimer = null;
      }
      this.#reconnectAttempts = 0;
      this.#runtimeNode().update("reconnect_attempts", 0);
      const connecting = this.#startConnect(true);
      const gen = this.#generation;
      void connecting.catch(() => this.#scheduleReconnect(gen));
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
      const connecting = this.#startConnect();
      const nextGen = this.#generation;
      void connecting.catch(() => this.#scheduleReconnect(nextGen));
    }, delayMs);
  }

  connect(): Promise<this> {
    if (this.#connected) return Promise.resolve(this);
    if (this.#connectingPromise) return this.#connectingPromise;
    if (this.#reconnectTimer) {
      clearTimeout(this.#reconnectTimer);
      this.#reconnectTimer = null;
    }
    this.#closed = false;
    this.#watchConfigUrl();
    this.#reconnectAttempts = 0;
    this.#runtimeNode().update("reconnect_attempts", 0);
    this.#setStatus("connecting");
    return this.#startConnect();
  }

  #startConnect(autoReconnect = false): Promise<this> {
    if (this.#closed) return Promise.reject(new Error("Connection closed"));
    const gen = ++this.#generation;
    const run = (async (): Promise<this> => {
      const liveUrl = this.url;
      this.#activeUrl = liveUrl;
      const service = new VeClient(liveUrl, {
        socketFactory: this.#socketFactory, timeoutMs: this.#timeoutMs(),
      });
      this.#service = service;
      for (const sub of this.#subscriptions.values()) {
        sub.stop = undefined;
      }
      service.onTraffic = (sent, received) => {
        if (gen !== this.#generation) return;
        const rt = this.#runtimeNode();
        if (sent) rt.set("bytes_sent", Number(rt.get("bytes_sent") ?? 0) + sent);
        if (received) {
          rt.set("bytes_received", Number(rt.get("bytes_received") ?? 0) + received);
          rt.set("messages_received", Number(rt.get("messages_received") ?? 0) + 1);
        }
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
          this.#clearRemoteCommands();
          this.#runtimeNode().update("last_error", String(error));
          if (this.#status === "connecting" && !(autoReconnect && this.#reconnectEnabled())) {
            this.#setStatus("failed");
          }
        }
        throw error;
      }
      service.onDisconnect = (error) => {
        if (gen !== this.#generation) return;
        this.#clearRemoteCommands();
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
    this.#clearRemoteCommands();
    this.#setStatus("disconnected");
    const slot = this.data().find("_client");
    if (slot?.get() === this) this.data().erase("_client");
  }

  // --- Unified Asset operations over NodeHttpServer (/a, /asset, /d) ---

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
    const shard = await this.#fetch(`${this.#httpBase()}/asset/${httpPath(p)}${qs}`, {}, options, async (resp) => {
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
      `${this.#httpBase()}/asset/${httpPath(p)}`,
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
    await this.#fetch(`${this.#httpBase()}/asset/${httpPath(p)}`, { method: "DELETE" }, options, async (resp) => {
      if (!resp.ok) throw new Error(`HTTP ${resp.status} DELETE /asset/${p}`);
    });
  }

  async fetchData<T = unknown>(remotePath: string = "", options: HttpRequestOptions = {}): Promise<T> {
    const p = normPath(remotePath);
    const urlPath = p ? `/d/${httpPath(p)}` : "/d";
    return this.#fetch(`${this.#httpBase()}${urlPath}`, {}, options, async (resp) => {
      if (!resp.ok) throw new Error(`HTTP ${resp.status} ${urlPath}`);
      return (await resp.json()) as T;
    });
  }

  // --- Standard VE Envelope v2.2 Data & Command Operations (delegating to VeClient) ---

  async #track<T>(fn: (service: VeClient) => Promise<T>): Promise<T> {
    const service = this.#service;
    if (!service?.connected) throw new Error("Not connected");
    try {
      return await fn(service);
    } catch (error) {
      this.#runtimeNode().update("last_error", String(error));
      throw error;
    }
  }

  async get<T = unknown>(remotePath: string = "", defaultValue?: T, options: RequestOptions = {}): Promise<T> {
    return this.#track((s) => s.get<T>(remotePath, defaultValue, this.#reqOpts(options)));
  }

  async set(remotePath: string, value: unknown, options: RequestOptions = {}): Promise<void> {
    const p = normPath(remotePath);
    const isPlainObj =
      value !== null &&
      typeof value === "object" &&
      !Array.isArray(value) &&
      !(value instanceof Uint8Array);
    await this.#track((s) => s.set(p, value, this.#reqOpts(options)));
    this.#applyIncomingData(p, value, isPlainObj ? -1 : 0, COPY_DEFAULT);
  }

  async pull(remotePath: string = "", options: PullOptions = {}): Promise<unknown> {
    const p = normPath(remotePath);
    const depth = options.depth ?? -1;
    const out = await this.#track((s) =>
      s.pull(p, { depth, format: options.format, ...this.#reqOpts(options) })
    );
    if (!options.format) {
      this.#applyIncomingData(p, out, depth);
    }
    return out;
  }

  async push(remotePath: string, tree: unknown, options: PushOptions = {}): Promise<void> {
    const p = normPath(remotePath);
    const nativeTree = tree instanceof Data ? tree.toNative() : tree;
    const insert = options.insert ?? true;
    const replace = options.replace ?? true;
    const remove = options.remove ?? false;
    const update = options.update ?? false;
    await this.#track((s) =>
      s.push(p, nativeTree, {
        insert,
        replace,
        remove,
        update,
        ...(options.flags !== undefined ? { flags: options.flags } : {}),
        ...this.#reqOpts(options),
      })
    );
    const flags = options.flags ?? ((insert ? COPY_INSERT : 0) | (replace ? COPY_REPLACE : 0) | (remove ? COPY_REMOVE : 0));
    this.#applyIncomingData(p, nativeTree, -1, flags);
  }

  async meta(remotePath: string = "", options: RequestOptions = {}): Promise<{ type: string; count: number } | null> {
    return this.#track((s) => s.meta(remotePath, this.#reqOpts(options)));
  }

  async children(
    remotePath: string = "",
    options: ChildrenOptions = {}
  ): Promise<Array<{ key: string; value?: unknown; type?: string; count?: number }>> {
    return this.#track((s) =>
      s.children(remotePath, {
        offset: options.offset ?? 0,
        limit: options.limit ?? -1,
        value: options.value ?? false,
        meta: options.meta ?? false,
        ...this.#reqOpts(options),
      })
    );
  }

  async erase(remotePath: string, options: RequestOptions = {}): Promise<boolean> {
    const p = normPath(remotePath);
    const ok = await this.#track((s) => s.erase(p, this.#reqOpts(options)));
    if (p && ok) this.#mountNode().erase(p);
    return ok;
  }

  async reorder(remotePath: string, spec: ReorderSpec, options: RequestOptions = {}): Promise<boolean> {
    const p = normPath(remotePath);
    const body = "order" in spec ? { order: [...spec.order] } : { from: spec.from, to: spec.to };
    const data = await this.#track((s) => s.reorder(p, body, this.#reqOpts(options)));
    if (data?.changed === false) return false;
    const target = p ? this.#mountNode().find(p) : this.#mountNode();
    if (target) {
      if ("order" in spec) target.reorder(spec.order);
      else target.reorder(spec.from, spec.to);
    }
    return true;
  }

  async trigger(remotePath: string = "", options: RequestOptions = {}): Promise<boolean> {
    return this.#track((s) => s.trigger(remotePath, this.#reqOpts(options)));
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

    const gen = this.#generation;
    const previous = this.#subscriptions.get(p);
    let snapshot: unknown;
    let initialPending = immediate;
    let canonical = p;

    const handler = (eventPath: string, data: unknown) => {
      if (gen !== this.#generation) return;
      canonical = eventPath;
      if (initialPending) {
        initialPending = false;
        snapshot = data;
        this.#applyIncomingData(eventPath, data, depth);
        return;
      }
      const rt = this.#runtimeNode();
      rt.set("events_received", Number(rt.get("events_received") ?? 0) + 1);
      if (once) this.#subscriptions.delete(p);
      this.#applyIncomingData(eventPath, data, depth);
    };

    if (previous?.stop && (previous.depth !== depth || previous.once !== once)) {
      try {
        await previous.stop();
      } catch {
        // Ignore stale server path when replacing subscription options.
      }
    }
    const stop = await this.#track((s) =>
      s.subscribe(p, handler, { depth, once, immediate, ...this.#reqOpts(options) })
    );
    initialPending = false;
    if (previous?.stop && previous.depth === depth && previous.once === once) {
      await previous.stop();
    }
    this.#subscriptions.set(p, { depth, once, canonical, stop });
    return snapshot;
  }

  async unsubscribe(remotePath: string = "", options: RequestOptions = {}): Promise<void> {
    const p = normPath(remotePath);
    for (const [k, sub] of [...this.#subscriptions]) {
      if (k === p || sub.canonical === p) this.#subscriptions.delete(k);
    }
    if (this.#connected) {
      await this.#track((s) => s.unsubscribe(p, this.#reqOpts(options)));
    }
  }

  async commands(options: RequestOptions = {}): Promise<Array<{ name: string; help: string }>> {
    const list = await this.#track((s) => s.commands(this.#reqOpts(options)));
    const cmds = this.#runtimeNode().at("commands").reserve(0, 0);
    cmds.clear();
    for (const item of list) {
      if (!item?.name) continue;
      cmds.append(item.name).set(item.help ?? "");
    }
    return list.map((c) => ({ name: c.name, help: c.help ?? "" }));
  }

  async describe(name: string, options: RequestOptions = {}): Promise<CommandMeta | null> {
    return (await this.#track((s) => s.describe(name, this.#reqOpts(options)))) as CommandMeta | null;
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

    const resp = await this.#track((s) =>
      s.send(payload, {
        waitAsyncResult: isAsync && waitResult,
        onAccepted: options.onAccepted,
        ...this.#reqOpts(options),
      })
    );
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
    return this.#track((s) =>
      s.batch(requests, {
        async: isAsync,
        waitAsyncResult: isAsync && waitResult,
        onAccepted: options.onAccepted,
        ...this.#reqOpts(options),
      })
    );
  }
}

function clientSlot(mountPath: string, rootGetter: () => Data = globalData.root): Data | null {
  const linkKey = normPath(mountPath) || "root";
  return rootGetter().find(`ve/service/node/client/${linkKey}/_client`);
}

export function connect(url: string, options: ConnectOptions = {}): Promise<NodeClient> {
  return mount("", url, options);
}

export async function mount(
  mountPath: string,
  url: string,
  options: ConnectOptions = {}
): Promise<NodeClient> {
  const norm = normPath(mountPath);
  const rootGetter = options.rootGetter ?? globalData.root;
  unmount(norm, { rootGetter });
  const client = new NodeClient(url, norm, options);
  client.data().at("_client").set(client);
  try {
    return await client.connect();
  } catch (error) {
    if (client.data().find("_client")?.get() === client) unmount(norm, { rootGetter });
    throw error;
  }
}

export function unmount(mountPath: string = "", options: { rootGetter?: () => Data } = {}): void {
  const slot = clientSlot(mountPath, options.rootGetter);
  const client = slot?.get();
  if (client instanceof NodeClient) {
    client.close();
  }
}

export function run<T = unknown>(
  key: string,
  params: unknown = {},
  options: RpcRunOptions = {}
): Promise<Result<T>> {
  const { mount: mountPath = "", rootGetter, ...callOpts } = options;
  const client = clientSlot(mountPath, rootGetter)?.get();
  if (!(client instanceof NodeClient)) return Promise.reject(new Error("Not connected"));
  return client.call<T>(key, params, callOpts);
}
