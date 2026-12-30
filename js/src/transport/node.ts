import { createServer, type IncomingMessage, type Server, type ServerResponse } from "node:http";
import { once } from "node:events";
import { isIPv4 } from "node:net";
import { type Duplex } from "node:stream";
import { WebSocket, WebSocketServer } from "ws";

import { Asset, AssetMountTable, asset } from "../asset.js";
import { CommandRegistry, command, registerBuiltins } from "../command.js";
import { COPY_DEFAULT, COPY_STRICT, type Data, data, splitPath } from "../data.js";
import { schema } from "../schema.js";
import { SyncHub } from "../sync.js";

export interface AttachOptions {
  wsPath?: string;
  rootGetter?: () => Data;
  registry?: CommandRegistry;
  assets?: AssetMountTable;
  maxPayload?: number;
  /** Additional browser origins allowed to use HTTP and WebSocket. */
  origins?: readonly string[];
  /** Attach HTTP VE route handling to the server (default true). Set false to invoke `handleHttp` manually. */
  http?: boolean;
  /** Expected bind host hint when attaching before `server.listen()`. */
  host?: string;
}

export interface ServerOptions extends AttachOptions {
  port?: number;
}

export interface AttachedService {
  readonly hub: SyncHub;
  readonly wsPath: string;
  handleHttp(req: IncomingMessage, res: ServerResponse): Promise<boolean>;
  close(): Promise<void>;
}

export interface RunningServer {
  readonly port: number;
  readonly httpUrl: string;
  readonly wsUrl: string;
  close(): Promise<void>;
}

const VE_ROUTES = new Set(["health", "ve", "d", "data", "a", "asset", "cmd", "command"]);

type RequestListener = (req: IncomingMessage, res: ServerResponse) => void;

function parseHostName(hostHeader: string): string {
  const h = hostHeader.trim().toLowerCase();
  if (h.startsWith("[")) {
    const end = h.indexOf("]");
    return end > 0 ? h.slice(1, end) : h;
  }
  const colon = h.lastIndexOf(":");
  return colon >= 0 && h.indexOf(":") === colon ? h.slice(0, colon) : h;
}

function isLoopbackHost(host: string): boolean {
  const h = parseHostName(host);
  return h === "localhost" || h === "::1" || (isIPv4(h) && h.startsWith("127.")) || h.endsWith(".localhost");
}

function normalizeHostPort(hostHeader: string, protocol: string): string {
  const lower = hostHeader.trim().toLowerCase();
  if (protocol === "http:" && lower.endsWith(":80")) return lower.slice(0, -3);
  if (protocol === "https:" && lower.endsWith(":443")) return lower.slice(0, -4);
  return lower;
}

function routeOf(req: IncomingMessage): string | null {
  try {
    const url = new URL(req.url ?? "/", "http://localhost");
    const [route] = splitPath(decodeURIComponent(url.pathname));
    return route ?? "";
  } catch {
    return null;
  }
}

function json(res: ServerResponse, value: unknown, status = 200): void {
  const body = JSON.stringify(value ?? null);
  res.writeHead(status, {"Content-Type": "application/json; charset=utf-8"});
  res.end(body);
}

function empty(res: ServerResponse): void {
  res.writeHead(200);
  res.end();
}

async function readBody(req: IncomingMessage, limit: number): Promise<Buffer | null> {
  const chunks: Buffer[] = [];
  let size = 0;
  for await (const chunk of req.iterator({destroyOnReturn: false})) {
    size += chunk.length;
    if (size > limit) {
      req.resume();
      return null;
    }
    chunks.push(chunk);
  }
  return Buffer.concat(chunks, size);
}

function requestHandler(hub: SyncHub, assets: AssetMountTable, limit: number) {
  const started = Date.now();
  return async (req: IncomingMessage, res: ServerResponse) => {
    const {method} = req;
    const url = new URL(req.url ?? "/", "http://localhost");
    const [route, ...segments] = splitPath(decodeURIComponent(url.pathname));
    const path = segments.join("/");
    const hasColonFallback = path.includes(":") && !path.includes("#");
    const flag = (name: string) => ["1", "true", "yes", "on"].includes(url.searchParams.get(name) ?? "");
    const missing = () => json(res, {error: "not found"}, 404);
    if (method === "GET") {
      if (route === "health" && !path) {
        return json(res, {status: "ok", uptime_s: Math.floor((Date.now() - started) / 1000), ve: "js"});
      }
      if (route === "d" || route === "data") {
        const root = hub.rootGetter();
        let node = path ? root.find(path, "/", "#") : root;
        if (!node && path && hasColonFallback) node = root.find(path, "/", ":");
        return node ? json(res, node.toNative()) : missing();
      }
      if (route === "a" || route === "asset") {
        if (!path) return json(res, assets.mounts());
        let node = assets.find(path, "/", "#");
        if (!node && hasColonFallback) node = assets.find(path, "/", ":");
        if (!node) return missing();
        const format = url.searchParams.get("format")?.toLowerCase();
        if (format ? format === "bin" : route === "asset") {
          const raw = node.toBytes({compress: flag("compress")});
          res.writeHead(200, {"Content-Type": "application/octet-stream"});
          res.end(raw);
          return;
        }
        if (format && format !== "json" && schema.has(format)) {
          const text = schema.fromAsset<string>(format, node);
          res.writeHead(200, {"Content-Type": "text/plain; charset=utf-8"});
          res.end(text);
          return;
        }
        return json(res, node.toNative(-1, false));
      }
      if (route === "cmd" || route === "command") {
        const reply = await hub.handleMessage(path ? {op: "describe", params: {name: path}} : {op: "commands"});
        return json(res, reply, reply.code === -3 ? 404 : 200);
      }
      return missing();
    }

    if (method === "DELETE") {
      if (route === "asset") return path && assets.unmount(path) ? empty(res) : missing();
      if (route !== "data") return missing();
      if (!path) return json(res, {error: "cannot delete root"}, 403);
      const node = hub.rootGetter().find(path, "/", "#");
      return node?.parent()?.take(node) ? empty(res) : missing();
    }

    if (method !== "POST" && method !== "PUT") return missing();
    const body = await readBody(req, limit);
    if (!body) return json(res, {error: "payload too large"}, 413);
    if (route === "asset" && path) {
      try {
        const binary = body.toString("ascii", 0, 4) === "VEBN" || (body[0] === 31 && body[1] === 139);
        const format = url.searchParams.get("format")?.toLowerCase();
        let shard: Asset | null;
        if (binary || format === "bin") {
          shard = Asset.fromBytes(body);
        } else if (format && schema.has(format)) {
          shard = schema.toAsset(format, body);
        } else {
          shard = Asset.fromNative(JSON.parse(body.toString()));
        }
        if (!shard) return json(res, {error: "invalid asset"}, 400);
        assets.mount(path, shard);
        return empty(res);
      } catch {
        return json(res, {error: "invalid asset"}, 400);
      }
    }
    const envelope = method === "POST" && route === "ve" && !path;
    const command = method === "POST" && route === "command" && path.length > 0;
    if (route !== "data" && !envelope && !command) return missing();
    let payload: unknown;
    try {
      payload = command && !body.length ? {} : JSON.parse(body.toString());
    } catch {
      return json(res, {code: -2, message: "invalid JSON"}, route === "data" ? 400 : 200);
    }
    if (route === "data") {
      const root = hub.rootGetter();
      let node: Data;
      try {
        node = path ? root.at(path, 0, "/", "#") : root;
      } catch (e) {
        if (e instanceof RangeError) return json(res, {error: "invalid path"}, 400);
        throw e;
      }
      node.fromNative(payload, method === "POST" ? COPY_STRICT : COPY_DEFAULT);
      return empty(res);
    }
    if (command) {
      const params = payload && typeof payload === "object" ? payload : {args: payload};
      payload = {cmd: path, params, async: flag("async")};
    }
    const reply = await hub.handleMessage(payload);
    json(res, reply, reply.accepted ? 202 : 200);
  };
}

/** Attach VE HTTP routes and path-scoped WebSocket handling onto an existing Node `http.Server`. */
export function attachTo(server: Server, options: AttachOptions = {}): AttachedService {
  return attach(server, options, false);
}

function attach(server: Server, options: ServerOptions, standalone: boolean): AttachedService {
  const rootGetter = options.rootGetter ?? data.root;
  const config = rootGetter().at("ve/service/node/server");
  const wsPath = options.wsPath ?? config.get<string>("ws/config/path") ?? "/ws";
  const maxPayload = options.maxPayload
    ?? Number(config.get("ws/config/max_payload") ?? config.get("http/config/max_payload") ?? 16 * 1024 * 1024);
  const httpLimit = options.maxPayload ?? Number(config.get("http/config/max_payload") ?? maxPayload);
  if (!wsPath.startsWith("/") || /[?#]/.test(wsPath)) throw new Error("Invalid WebSocket path");
  if (!Number.isSafeInteger(maxPayload) || maxPayload < 1) throw new Error("Invalid maxPayload");
  if (!Number.isSafeInteger(httpLimit) || httpLimit < 1) throw new Error("Invalid HTTP maxPayload");
  const pingIntervalMs = Number(config.get("ws/config/ping_interval_ms") ?? 0);
  config.at("ws/config").update("path", wsPath);
  config.at("ws/config").update("max_payload", maxPayload);
  config.at("ws/config").update("ping_interval_ms", pingIntervalMs);
  if (options.origins !== undefined) {
    config.at("http/config/origins").fromNative([...options.origins], COPY_STRICT);
    config.at("ws/config/origins").fromNative([...options.origins], COPY_STRICT);
  }
  const assets = options.assets ?? asset;
  let registry = options.registry;
  if (registry === undefined) {
    registry = rootGetter === data.root ? command : new CommandRegistry(rootGetter, assets);
    registerBuiltins(registry);
  }
  const hub = new SyncHub(rootGetter, registry);
  const handle = requestHandler(hub, assets, httpLimit);

  function readOrigins(): { allowed: Set<string>; allowedHosts: Set<string> } {
    const node = config.find("ws/config/origins") ?? config.find("http/config/origins");
    const raw = node?.toNative();
    const list = Array.isArray(raw) ? raw.map(String) : (typeof raw === "string" && raw ? [raw] : []);
    const allowed = new Set(list);
    const allowedHosts = new Set<string>();
    for (const o of allowed) {
      try {
        allowedHosts.add(parseHostName(new URL(o).hostname));
      } catch {
        // Ignore malformed entries
      }
    }
    return { allowed, allowedHosts };
  }

  function isServerLoopback(): boolean {
    const addr = server.address();
    if (addr && typeof addr !== "string" && addr.address) {
      return isLoopbackHost(addr.address);
    }
    return options.host ? isLoopbackHost(options.host) : false;
  }

  function allowRequest(req: IncomingMessage): boolean {
    const rawHost = req.headers.host;
    const origin = req.headers.origin;
    const loopback = isServerLoopback();
    const needAllowed = Boolean(origin) || (loopback && Boolean(rawHost) && !isLoopbackHost(parseHostName(rawHost!)));
    const { allowed, allowedHosts } = needAllowed ? readOrigins() : { allowed: new Set<string>(), allowedHosts: new Set<string>() };
    if (loopback && rawHost) {
      const hostName = parseHostName(rawHost);
      if (!isLoopbackHost(hostName) && !allowedHosts.has(hostName)) {
        return false;
      }
    }
    if (!origin) return true;
    if (allowed.has(origin) || allowed.has("*")) return true;
    if (!rawHost) return false;
    try {
      const parsed = new URL(origin);
      if (parsed.protocol !== "http:" && parsed.protocol !== "https:") return false;
      if (parsed.username || parsed.password || parsed.pathname !== "/" || parsed.search || parsed.hash) return false;
      return normalizeHostPort(parsed.host, parsed.protocol) === normalizeHostPort(rawHost, parsed.protocol);
    } catch {
      return false;
    }
  }

  function executeHttp(req: IncomingMessage, res: ServerResponse): Promise<void> {
    if (!allowRequest(req)) {
      json(res, {error: "origin not allowed"}, 403);
      return Promise.resolve();
    }
    if (req.headers.origin) {
      res.setHeader("Vary", "Origin");
      res.setHeader("Access-Control-Allow-Origin", req.headers.origin);
      if (req.method === "OPTIONS") {
        res.setHeader("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE");
        res.setHeader("Access-Control-Allow-Headers", "Content-Type");
        empty(res);
        return Promise.resolve();
      }
    }
    return handle(req, res).catch(err => {
      if (res.headersSent) res.destroy();
      else if (err instanceof URIError) json(res, {error: "invalid URL"}, 400);
      else json(res, {error: "request failed"}, 500);
    });
  }

  async function handleHttp(req: IncomingMessage, res: ServerResponse): Promise<boolean> {
    const route = routeOf(req);
    if (route === null || !VE_ROUTES.has(route)) return false;
    await executeHttp(req, res);
    return true;
  }

  const attachHttp = options.http !== false;
  const wrappedListeners: RequestListener[] = [];
  let requestDispatcher: RequestListener | null = null;
  if (attachHttp) {
    const existing = server.listeners("request") as RequestListener[];
    if (existing.length > 0) {
      for (const fn of existing) {
        wrappedListeners.push(fn);
        server.removeListener("request", fn);
      }
      requestDispatcher = (req: IncomingMessage, res: ServerResponse) => {
        const route = routeOf(req);
        if (route !== null && VE_ROUTES.has(route)) {
          void executeHttp(req, res);
          return;
        }
        for (const fn of wrappedListeners) fn.call(server, req, res);
      };
    } else {
      requestDispatcher = (req: IncomingMessage, res: ServerResponse) => {
        void executeHttp(req, res);
      };
    }
    server.on("request", requestDispatcher);
  }

  const sockets = new WebSocketServer({ noServer: true, maxPayload });
  const activeSessions = new Set<() => void>();
  const aliveSockets = new WeakMap<WebSocket, boolean>();
  const pingTimer = pingIntervalMs > 0
    ? setInterval(() => {
        for (const client of sockets.clients) {
          if (aliveSockets.get(client) === false) {
            client.terminate();
            continue;
          }
          aliveSockets.set(client, false);
          try {
            client.ping?.();
          } catch {
            client.terminate();
          }
        }
      }, pingIntervalMs)
    : null;
  pingTimer?.unref?.();

  sockets.on("connection", socket => {
    aliveSockets.set(socket, true);
    socket.on("pong", () => aliveSockets.set(socket, true));
    const send = (frame: unknown) => {
      if (socket.readyState !== WebSocket.OPEN) return;
      try {
        socket.send(JSON.stringify(frame));
      } catch {
        socket.close(1011, "Unable to send response");
      }
    };
    const session = hub.open(send);
    const cleanup = () => {
      activeSessions.delete(cleanup);
      session.close();
    };
    activeSessions.add(cleanup);
    socket.once("close", cleanup);
    socket.on("error", () => socket.terminate());
    socket.on("message", raw => {
      aliveSockets.set(socket, true);
      let message: unknown;
      try {
        message = JSON.parse(raw.toString());
      } catch {
        send({code: -2, message: "invalid JSON"});
        return;
      }
      void session.handle(message).then(send, () => send({code: -1, message: "request failed"}));
    });
  });

  const onUpgrade = (req: IncomingMessage, socket: Duplex, head: Buffer) => {
    let pathname: string | undefined;
    try {
      pathname = new URL(req.url ?? "/", "http://localhost").pathname;
    } catch {
      // Leave unmatched upgrades to other handlers on shared servers.
    }
    if (pathname !== wsPath) {
      if (standalone) {
        const status = pathname === undefined ? "400 Bad Request" : "404 Not Found";
        socket.write(`HTTP/1.1 ${status}\r\nConnection: close\r\n\r\n`);
        socket.destroy();
      }
      return;
    }
    if (!allowRequest(req)) {
      socket.write("HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\n");
      socket.destroy();
      return;
    }
    sockets.handleUpgrade(req, socket, head, ws => {
      sockets.emit("connection", ws, req);
    });
  };
  server.on("upgrade", onUpgrade);

  const syncRuntime = () => {
    const address = server.address();
    if (!address || typeof address === "string") return;
    const host = options.host ?? address.address;
    for (const transport of ["http", "ws"]) {
      const settings = config.at(transport + "/config");
      settings.update("transport", transport);
      settings.update("schema", "json");
      settings.update("port", options.port ?? address.port);
      const runtime = config.at(transport + "/runtime");
      runtime.update("host", host);
      runtime.update("port", address.port);
      runtime.update("listening", true);
    }
    config.at("ws/runtime").update("path", wsPath);
    if (config.find("ws/runtime/connections") === null) {
      config.at("ws/runtime").update("connections", 0);
    }
  };
  if (server.listening) syncRuntime();
  else server.once("listening", syncRuntime);

  let closing: Promise<void> | undefined;
  return {
    hub,
    wsPath,
    handleHttp,
    close() {
      return closing ??= (async () => {
        if (pingTimer) clearInterval(pingTimer);
        server.removeListener("listening", syncRuntime);
        server.removeListener("upgrade", onUpgrade);
        if (requestDispatcher) {
          server.removeListener("request", requestDispatcher);
          for (const fn of wrappedListeners) server.on("request", fn);
          wrappedListeners.length = 0;
          requestDispatcher = null;
        }
        for (const closeSession of [...activeSessions]) closeSession();
        for (const client of sockets.clients) client.terminate();
        const done = once(sockets, "close");
        sockets.close();
        await done;
        config.at("http/runtime").update("listening", false);
        config.at("ws/runtime").update("listening", false);
      })();
    },
  };
}

/** Serve the native JS runtime over HTTP and WebSocket on one port. */
export async function serve(options: ServerOptions = {}): Promise<RunningServer> {
  const root = (options.rootGetter ?? data.root)();
  const config = root.at("ve/service/node/server");
  const host = options.host ?? config.get<string>("http/config/host") ?? "127.0.0.1";
  const port = options.port ?? config.get<number>("http/config/port") ?? 12000;
  const server = createServer();
  // Bind first so a failed listen rejects serve() before ws relays server errors.
  server.listen(port, host);
  await once(server, "listening");
  const address = server.address();
  if (!address || typeof address === "string") {
    server.close();
    throw new Error("Missing server address");
  }
  let attached: AttachedService;
  try {
    attached = attach(server, { ...options, host, port, http: true }, true);
  } catch (error) {
    server.close();
    throw error;
  }
  const authority = (host.includes(":") ? "[" + host + "]" : host) + ":" + address.port;

  let closing: Promise<void> | undefined;
  return {
    port: address.port,
    httpUrl: "http://" + authority,
    wsUrl: "ws://" + authority + attached.wsPath,
    close() {
      return closing ??= (async () => {
        const stopped = once(server, "close");
        await attached.close();
        server.close();
        await stopped;
      })();
    },
  };
}
