import { createServer, type IncomingMessage, type ServerResponse } from "node:http";
import { once } from "node:events";
import { WebSocket, WebSocketServer } from "ws";

import { Asset, AssetMountTable, asset } from "../asset.js";
import { type CommandRegistry } from "../command.js";
import { COPY_DEFAULT, COPY_STRICT, type Data, splitPath } from "../data.js";
import { SyncHub } from "../sync.js";

export interface ServerOptions {
  host?: string;
  port?: number;
  wsPath?: string;
  rootGetter?: () => Data;
  registry?: CommandRegistry;
  assets?: AssetMountTable;
  maxPayload?: number;
  /** Additional browser origins allowed to use HTTP and WebSocket. */
  origins?: readonly string[];
}

export interface RunningServer {
  readonly port: number;
  readonly httpUrl: string;
  readonly wsUrl: string;
  close(): Promise<void>;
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
    const sep = path.includes(":") && !path.includes("#") ? ":" : "#";
    const flag = (name: string) => ["1", "true", "yes", "on"].includes(url.searchParams.get(name) ?? "");
    const missing = () => json(res, {error: "not found"}, 404);
    if (method === "GET") {
      if (route === "health" && !path) {
        return json(res, {status: "ok", uptime_s: Math.floor((Date.now() - started) / 1000), ve: "js"});
      }
      if (route === "d" || route === "data") {
        const root = hub.rootGetter();
        const node = path ? root.find(path, "/", sep) : root;
        return node ? json(res, node.toNative()) : missing();
      }
      if (route === "a" || route === "asset") {
        if (!path) return json(res, assets.mounts());
        const node = assets.find(path, "/", sep);
        if (!node) return missing();
        const format = url.searchParams.get("format");
        if (format ? format === "bin" : route === "asset") {
          const raw = node.toBytes({compress: flag("compress")});
          res.writeHead(200, {"Content-Type": "application/octet-stream"});
          res.end(raw);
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
      const node = hub.rootGetter().find(path, "/", sep);
      return node?.parent()?.take(node) ? empty(res) : missing();
    }

    if (method !== "POST" && method !== "PUT") return missing();
    const body = await readBody(req, limit);
    if (!body) return json(res, {error: "payload too large"}, 413);
    if (route === "asset" && path) {
      try {
        const binary = body.toString("ascii", 0, 4) === "VEBN" || (body[0] === 31 && body[1] === 139);
        const shard = binary ? Asset.fromBytes(body) : Asset.fromNative(JSON.parse(body.toString()));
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
      const node = path ? root.at(path, 0, "/", sep) : root;
      node.fromNative(payload, method === "POST" ? COPY_STRICT : COPY_DEFAULT);
      return empty(res);
    }
    if (command) {
      const params = payload && typeof payload === "object" && !Array.isArray(payload) ? payload : {args: payload};
      payload = {cmd: path, params, async: flag("async")};
    }
    const reply = await hub.handleMessage(payload);
    json(res, reply, reply.accepted ? 202 : 200);
  };
}

/** Serve the native JS runtime over HTTP and WebSocket on one port. */
export async function serve(options: ServerOptions = {}): Promise<RunningServer> {
  const hub = new SyncHub(options.rootGetter, options.registry);
  const config = hub.rootGetter().at("ve/server/node");
  const host = options.host ?? config.get<string>("http/config/host") ?? "127.0.0.1";
  const port = options.port ?? config.get<number>("http/config/port") ?? 12000;
  const path = options.wsPath ?? config.get<string>("ws/config/path") ?? "/ws";
  const maxPayload = options.maxPayload ?? 16 * 1024 * 1024;
  if (!path.startsWith("/") || /[?#]/.test(path)) throw new Error("Invalid WebSocket path");
  if (!Number.isSafeInteger(maxPayload) || maxPayload < 1) throw new Error("Invalid maxPayload");
  const handle = requestHandler(hub, options.assets ?? asset, maxPayload);
  const allowed = new Set(options.origins);
  function allowOrigin(req: IncomingMessage): boolean {
    const origin = req.headers.origin;
    return !origin || origin === "http://" + req.headers.host || allowed.has(origin);
  }
  const server = createServer((req, res) => {
    if (!allowOrigin(req)) return json(res, {error: "origin not allowed"}, 403);
    if (req.headers.origin) {
      res.setHeader("Vary", "Origin");
      res.setHeader("Access-Control-Allow-Origin", req.headers.origin);
      if (req.method === "OPTIONS") {
        res.setHeader("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE");
        res.setHeader("Access-Control-Allow-Headers", "Content-Type");
        return empty(res);
      }
    }
    handle(req, res).catch(err => {
      if (res.headersSent) res.destroy();
      else if (err instanceof URIError) json(res, {error: "invalid URL"}, 400);
      else json(res, {error: "request failed"}, 500);
    });
  });
  // Bind first so a failed listen rejects serve() before ws relays server errors.
  server.listen(port, host);
  await once(server, "listening");
  const address = server.address();
  if (!address || typeof address === "string") throw new Error("Missing server address");
  const sockets = new WebSocketServer({
    server, path, maxPayload,
    verifyClient: ({req}: {req: IncomingMessage}) => allowOrigin(req),
  });
  sockets.on("connection", socket => {
    const send = (frame: unknown) => {
      if (socket.readyState !== WebSocket.OPEN) return;
      try {
        socket.send(JSON.stringify(frame));
      } catch {
        socket.close(1011, "Unable to send response");
      }
    };
    const session = hub.open(send);
    socket.once("close", session.close);
    socket.on("error", () => socket.terminate());
    socket.on("message", raw => {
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

  const authority = (host.includes(":") ? "[" + host + "]" : host) + ":" + address.port;
  for (const transport of ["http", "ws"]) {
    const runtime = config.at(transport + "/runtime");
    runtime.update("host", host);
    runtime.update("port", address.port);
    runtime.update("listening", true);
  }
  config.at("ws/runtime").update("path", path);
  config.at("ws/runtime").update("peers", 0);

  let closing: Promise<void> | undefined;
  return {
    port: address.port,
    httpUrl: "http://" + authority,
    wsUrl: "ws://" + authority + path,
    close() {
      return closing ??= (async () => {
        for (const client of sockets.clients) client.terminate();
        const done = once(sockets, "close");
        sockets.close();
        const stopped = once(server, "close");
        server.close();
        await Promise.all([done, stopped]);
        config.at("http/runtime").update("listening", false);
        config.at("ws/runtime").update("listening", false);
      })();
    },
  };
}
