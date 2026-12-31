import { test } from "node:test";
import assert from "node:assert/strict";
import { execFile } from "node:child_process";
import { promisify } from "node:util";
import { fileURLToPath } from "node:url";
import { setTimeout as delay } from "node:timers/promises";
import ve, { AssetMountTable, CommandRegistry, serve } from "@vein/core/node";
import * as veservice from "@vein/core/veservice";

async function fixture(t, options = {}) {
  const root = new ve.Data("");
  const registry = new CommandRegistry(() => root);
  const assets = new AssetMountTable();
  root.at("system/tick").set(0);
  root.at("system/status").set("running");
  registry.reg("advance", async ({n}) => {
    root.at("system/tick").set(n);
    return {tick: n};
  }, "Advance the clock");
  assets.mount("catalog", ve.Asset.fromNative({arm: {dof: 6}}));
  const server = await ve.serve({port: 0, rootGetter: () => root, registry, assets, ...options});
  t.after(() => server.close());
  return {server, root, assets, registry};
}

test("HTTP and WebSocket share Data and validate the entire envelope before execution", async t => {
  const {server, root} = await fixture(t);
  const http = await veservice.connect(server.httpUrl);
  const ws = await veservice.connect(server.wsUrl);
  t.after(() => {http.close(); ws.close()});
  assert.equal((await (await fetch(server.httpUrl + "/health")).json()).status, "ok");
  assert.equal(await http.get("missing", 17), 17);
  assert.equal(root.find("missing"), null);
  assert.equal((await http.send({op: "subscribe", params: {path: "system"}})).code, -4);
  assert.equal((await ws.send({batch: [{op: "set", params: {path: "a", value: 4}}, {cmd: "unknown"}], async: true})).code, -3);
  assert.equal(root.find("a"), null);
  const batch = await http.batch([
    {op: "set", params: {path: "a", value: false}},
    {op: "get", params: {path: "a"}},
  ]);
  assert.deepEqual(batch[1], {value: false});
  assert.equal(await ws.get("a"), false);
  assert.equal((await ws.meta("a")).type, "Bool");
  await ws.push("items", {one: 1, two: 2});
  assert.equal((await ws.reorder("items", {from: -1, to: 0})).changed, true);
  assert.deepEqual((await http.children("items")).map(c => c.key), ["two", "one"]);
  assert.deepEqual(await http.pull("items"), {two: 2, one: 1});
  const text = await http.op("pull", {path: "items", format: "json"});
  assert.deepEqual(JSON.parse(text.text), {one: 1, two: 2});
  await http.erase("items");
  await assert.rejects(ws.erase(""), /root/);
  assert.equal(root.find("items"), null);
  const reply = await fetch(server.httpUrl + "/command/advance", {method: "POST", body: '{"n":4}'});
  assert.equal((await reply.json()).data.tick, 4);
  assert.equal((await (await fetch(server.httpUrl + "/cmd/advance")).json()).data.description, "Advance the clock");
  assert.equal(await (await fetch(server.httpUrl + "/d/system/tick")).json(), 4);
  assert.equal((await fetch(server.httpUrl + "/data/system/tick", {method: "PUT", body: "5"})).status, 200);
  assert.equal(await ws.get("system/tick"), 5);
  assert.equal((await fetch(server.httpUrl + "/data/a", {method: "DELETE"})).status, 200);
  assert.equal(root.find("a"), null);
});

test("RPC set and push keep local copy flags in sync with the server", async t => {
  const {server, root} = await fixture(t);
  const mirror = new ve.Data("");
  const link = new ve.rpc.NodeClient(server.wsUrl, "", {rootGetter: () => mirror, reconnect: false});
  t.after(() => link.close());
  await link.connect();
  await link.push("cfg", {value: 42, keep: 7});
  await link.set("cfg", {value: null, added: []});
  assert.deepEqual(root.at("cfg").toNative(), {value: null, keep: 7, added: []});
  assert.deepEqual(mirror.at("cfg").toNative(), root.at("cfg").toNative());
  await link.push("cfg", {value: "", added: {}}, {remove: true});
  assert.deepEqual(mirror.at("cfg").toNative(), {value: "", added: {}});
  assert.deepEqual(mirror.at("cfg").toNative(), root.at("cfg").toNative());
  for (const value of [[1, 2], [], null, "", false, 0]) {
    await link.set("sample", value);
    assert.deepEqual(await link.get("sample"), value);
    assert.deepEqual(mirror.get("sample"), value);
  }
  await link.push("", 0, {replace: false});
  assert.equal(root.get(), 0);
  assert.equal(mirror.get(), 0);
  assert.equal(link.data().get("runtime/connected"), true);
});

test("RPC directly reuses veservice and mirrors remote command summaries, events and binary assets", async t => {
  const {server, root, assets} = await fixture(t, {wsPath: "/live"});
  const clientRoot = new ve.Data("");
  const localRegistry = new CommandRegistry(() => clientRoot);
  const mounts = new AssetMountTable();
  const link = new ve.rpc.NodeClient(server.wsUrl, "", {
    rootGetter: () => clientRoot, assets: mounts, reconnect: false,
  });
  await link.connect();
  t.after(() => link.close());
  assert.ok(link.service instanceof veservice.VeClient);
  assert.equal("registry" in link, false);
  assert.equal(localRegistry.has("advance"), false);
  assert.equal(clientRoot.find("ve/factory"), null);
  assert.equal(link.data().get("runtime/commands/advance"), "Advance the clock");
  assert.equal(await link.subscribe("system/tick", {depth: 0}), 0);
  const tick = clientRoot.at("system/tick");
  let accepted = 0;
  const result = await link.call("advance", {n: 6}, {async: true, onAccepted: () => accepted++});
  assert.equal(accepted, 1);
  assert.equal(result.tick, 6);
  assert.equal(tick.get(), 6);
  assert.equal((await link.call("advance", {n: 9})).tick, 9);
  assert.equal(tick.get(), 9);
  assert.equal(root.get("system/tick"), 9);
  assert.deepEqual(await link.remoteAssets(), ["catalog"]);
  await link.fetchAsset("catalog", "devices", {compress: true});
  assert.equal(mounts.find("devices/arm/dof").get(), 6);
  await link.pushAsset("new", ve.Asset.fromNative({version: 4}), {compress: true});
  assert.equal(assets.find("new/version").get(), 4);
  await link.unmountRemoteAsset("new");
  assert.equal(assets.find("new"), null);

  // A second server on the client side naturally exposes only local ve/factory/cmd commands.
  const second = await serve({rootGetter: () => clientRoot, registry: localRegistry, port: 0});
  t.after(() => second.close());
  const reverse = await veservice.connect(second.httpUrl);
  t.after(() => reverse.close());
  assert.deepEqual(await reverse.commands(), []);
  await assert.rejects(reverse.command("advance", {n: 12}), /unknown/);
  assert.equal(root.get("system/tick"), 9);
  await link.unsubscribe("system/tick");
  await link.call("advance", {n: 13});
  assert.equal(tick.get(), 9);
});

test("subscriptions are per peer, once-only and cleaned up on shutdown", async t => {
  const {server, root} = await fixture(t);
  const one = await veservice.connect(server.wsUrl);
  const two = await veservice.connect(server.wsUrl);
  const seen = [];
  await one.subscribe("system/tick", (_, value) => seen.push(value), {once: true, immediate: true});
  await two.subscribe("system/tick", () => {});
  assert.equal(root.get("ve/service/node/server/ws/runtime/connections"), 2);
  await one.set("system/tick", 1);
  await one.trigger("system/tick");
  assert.deepEqual(seen, [0, 1]);
  one.close();
  for (let i = 0; i < 100 && root.get("ve/service/node/server/ws/runtime/connections") === 2; i++) await delay(5);
  assert.equal(root.get("ve/service/node/server/ws/runtime/connections"), 1);
  await server.close();
  assert.equal(root.get("ve/service/node/server/ws/runtime/connections"), 0);
  assert.equal(root.get("ve/service/node/server/http/runtime/listening"), false);
  root.at("system/tick").set(10);
  two.close();
});

test("a port conflict rejects serve() and keeps the existing service alive", async t => {
  const {server} = await fixture(t);
  await assert.rejects(serve({port: server.port}), {code: "EADDRINUSE"});
  assert.equal((await fetch(server.httpUrl + "/health")).status, 200);
});

test("HTTP rejects invalid bodies and unknown origins without applying changes", async t => {
  const origin = "http://localhost:5173";
  const {server, root} = await fixture(t, {maxPayload: 128, origins: [origin]});
  assert.deepEqual(root.find("ve/service/node/server/http/config/origins")?.toNative(), [origin]);
  assert.deepEqual(root.find("ve/service/node/server/ws/config/origins")?.toNative(), [origin]);
  const url = server.httpUrl + "/ve";
  const post = (body, headers = {}) => fetch(url, {method: "POST", body, headers});
  const body = JSON.stringify({op: "set", params: {path: "flag", value: 1}});
  assert.equal((await post(body, {origin: "https://example.invalid"})).status, 403);
  assert.equal((await post("x".repeat(129))).status, 413);
  assert.equal((await (await post("{")).json()).code, -2);
  assert.equal(root.find("flag"), null);
  const preflight = await fetch(url, {method: "OPTIONS", headers: {origin}});
  assert.equal(preflight.headers.get("access-control-allow-origin"), origin);
  const reply = await post(body, {origin});
  assert.equal(reply.headers.get("access-control-allow-origin"), origin);
  assert.equal(root.get("flag"), 1);
  const ack = await post(JSON.stringify({cmd: "advance", params: {n: 17}, async: true, id: 0}));
  assert.equal(ack.status, 202);
  assert.deepEqual(await ack.json(), {id: 0, code: 0, accepted: true});
  await delay(10);
  assert.equal(root.get("system/tick"), 17);
});

test("Python veservice and ve.rpc consume a Node.js service", async t => {
  const {server} = await fixture(t);
  const py = fileURLToPath(new URL("../../py", import.meta.url));
  const code = `
import asyncio, sys
sys.path.insert(0, sys.argv[1])
import veservice, ve

async def run():
    async with veservice.AsyncVeClient(sys.argv[2]) as plain:
        assert await plain.get("system/status") == "running"
        assert await plain.command("advance", {"n": 8}) == {"tick": 8}
    link = await ve.rpc.connect(sys.argv[3])
    try:
        await link.subscribe("system/tick", depth=0)
        tick = ve.d("system/tick")
        assert tick.get() == 8
        assert not ve.cmd.has("advance")
        assert link.data().get("runtime/commands/advance") == "Advance the clock"
        result = await ve.rpc.run("advance", {"n": 10})
        assert result == {"tick": 10}
        assert tick.get() == 10
        await link.fetch_asset("catalog")
        assert ve.a("catalog/arm/dof").get() == 6
    finally:
        await ve.rpc.unmount()

asyncio.run(run())
`;
  await promisify(execFile)(process.env.PYTHON || "python", ["-c", code, py, server.httpUrl, server.wsUrl], {timeout: 15000});
});

test("attachTo mounts VE onto an existing http.Server and enforces Host/Origin security", async t => {
  const { createServer, request: httpRequest } = await import("node:http");
  const { once } = await import("node:events");
  const { attachTo } = await import("@vein/core/node");

  const root = new ve.Data("");
  root.at("demo/v").set(123);
  const httpServer = createServer((req, res) => {
    res.writeHead(200, {"Content-Type": "text/plain"});
    res.end("custom:" + req.url);
  });
  const attached = attachTo(httpServer, {
    wsPath: "/ve-ws",
    host: "127.0.0.1",
    rootGetter: () => root,
    registry: new CommandRegistry(() => root),
  });
  httpServer.listen(0, "127.0.0.1");
  await once(httpServer, "listening");
  t.after(async () => {
    await attached.close();
    httpServer.close();
  });
  const { port } = httpServer.address();
  const base = `http://127.0.0.1:${port}`;

  // Custom routes fall through to existing listener; VE routes handled by attachTo
  assert.equal(await (await fetch(base + "/app/index.html")).text(), "custom:/app/index.html");
  assert.equal(await (await fetch(base + "/d/demo/v")).json(), 123);

  // Reverse proxy same-host https:// origin allowed on loopback
  const httpsProxyRes = await fetch(base + "/d/demo/v", {headers: {origin: `https://127.0.0.1:${port}`}});
  assert.equal(httpsProxyRes.status, 200);

  // DNS rebinding Host rejected on loopback
  const rebindStatus = await new Promise((resolve, reject) => {
    const req = httpRequest(
      {host: "127.0.0.1", port, path: "/d/demo/v", method: "GET", headers: {Host: `evil.example:${port}`}},
      (res) => { res.resume(); resolve(res.statusCode); },
    );
    req.on("error", reject);
    req.end();
  });
  assert.equal(rebindStatus, 403);

  // WebSocket on /ve-ws works and unsubscribe on missing path returns -3
  const ws = await veservice.connect(`ws://127.0.0.1:${port}/ve-ws`);
  t.after(() => ws.close());
  assert.equal(await ws.get("demo/v"), 123);
  assert.equal((await ws.send({op: "unsubscribe", params: {path: "missing/node"}})).code, -3);

  // Detaching restores existing HTTP listener without closing httpServer
  await attached.close();
  assert.equal(await (await fetch(base + "/d/demo/v")).text(), "custom:/d/demo/v");
});

test("NodeClient tracks HTTP origin, encodes indexed paths and restores subscriptions", async t => {
  const a = await fixture(t);
  const b = await fixture(t);
  b.root.at("items").fromNative([{v: 7}, {v: 10}]);
  b.root.at("system/tick").set(8);
  b.registry.reg("sum", ([a, b]) => a + b);
  b.registry.reg("busy", () => { throw new ve.VeError("busy", -9, {retry: 2}); });
  const root = new ve.Data("");
  const link = new ve.rpc.NodeClient(a.server.wsUrl, "live", {rootGetter: () => root, reconnect: false});
  t.after(() => link.close());
  await link.connect();
  await link.subscribe("system/tick", {depth: 0});
  const cfg = link.data().at("config");
  cfg.update("url", b.server.wsUrl);
  assert.equal(link.httpUrl, b.server.httpUrl);
  assert.equal(link.data().get("runtime/connected"), false);
  for (let i = 0; i < 100 && !link.connected; i++) await delay(10);
  assert.equal(link.connected, true);
  assert.equal(root.get("live/system/tick"), 8);
  assert.equal(root.find("live/ve"), null);
  assert.equal(root.find("ve/factory"), null);
  assert.ok(link.data().find("runtime/commands/sum"));
  assert.equal(await link.fetchData("items/#1/v"), 10);
  assert.equal(await link.call("sum", [2, 3]), 5);
  await assert.rejects(
    link.call("busy"),
    (err) => err instanceof ve.VeError && err.code === -9 && err.message === "busy" && err.data?.retry === 2
  );
  const sum = await fetch(b.server.httpUrl + "/command/sum", {method: "POST", body: "[3,4]"});
  assert.equal((await sum.json()).data, 7);
  assert.deepEqual(await link.batch([]), []);
  await assert.rejects(
    link.batch([{cmd: "sum", params: [2, 3]}, {cmd: "busy"}], {async: true}),
    (err) => err instanceof ve.VeError && err.code === -9 && err.message === "busy" && err.data?.retry === 2
  );
  // An explicit override can equal the currently derived address.
  cfg.update("http_url", b.server.httpUrl);
  cfg.update("url", a.server.wsUrl);
  assert.equal(link.httpUrl, b.server.httpUrl);
  cfg.update("http_url", "");
  assert.equal(link.httpUrl, a.server.httpUrl);
  link.close();
  assert.equal(link.data().get("runtime/connected"), false);
});

test("failed mount detaches the config watcher", async () => {
  const root = new ve.Data("");
  let opens = 0;
  await assert.rejects(ve.rpc.mount("broken", "ws://offline", {
    rootGetter: () => root, reconnect: false,
    socketFactory() { opens++; throw new Error("offline"); },
  }));
  root.at("ve/service/node/client/broken/config/url").update("ws://other");
  await delay(10);
  assert.equal(opens, 1);
});

test("NodeClient supports multi-endpoint registry isolation, deduped connect, generational reconnect and 5-phase state", async () => {
  const root = new ve.Data("");
  let openedCount = 0;
  let sockets = [];
  let failNext = false;

  const makeFactory = (cmdName, tag) => () => {
    openedCount++;
    let openCb, msgCb, closeCb;
    const sock = {
      closed: false,
      onOpen(fn) {
        openCb = fn;
        setTimeout(() => {
          if (failNext) closeCb?.();
          else openCb?.();
        }, 5);
      },
      onMessage(fn) { msgCb = fn; },
      onClose(fn) { closeCb = fn; },
      onError() {},
      close() {
        if (this.closed) return;
        this.closed = true;
        closeCb?.();
      },
      drop() { closeCb?.(); },
      send(text) {
        const m = JSON.parse(text);
        if (m.op === "commands") {
          msgCb?.(JSON.stringify({id: m.id, code: 0, data: {commands: [{name: cmdName, help: "h"}]}}));
        } else {
          msgCb?.(JSON.stringify({id: m.id, code: 0, data: {echo: tag}}));
        }
      },
    };
    sockets.push(sock);
    return sock;
  };

  // Multi-endpoint named mounts stay pure client wrappers without touching ve/factory or <mountPath>/ve
  const c1 = new ve.rpc.NodeClient("ws://r1", "robot1", {
    rootGetter: () => root, reconnect: true, reconnectMs: 15, reconnectMaxMs: 60, maxReconnectAttempts: 2,
    socketFactory: makeFactory("shared.cmd", "from-r1"),
  });
  const c2 = new ve.rpc.NodeClient("ws://r2", "robot2", {
    rootGetter: () => root, reconnect: false,
    socketFactory: makeFactory("shared.cmd", "from-r2"),
  });
  assert.equal("registry" in c1, false);

  const phases = [];
  const stateNode = c1.data().at("runtime/state");
  stateNode.onChanged((ev) => phases.push(ev.value));
  // Concurrent connect() deduplicates to a single socket open
  const [r1a, r1b] = await Promise.all([c1.connect(), c1.connect()]);
  assert.equal(r1a, c1);
  assert.equal(r1b, c1);
  assert.equal(openedCount, 1);
  assert.equal(stateNode.get(), "connected");
  assert.equal(root.get("ve/service/node/client/robot1/runtime/state"), "connected");

  await c2.connect();
  assert.equal(root.find("robot1"), null);
  assert.equal(root.find("robot2"), null);
  assert.equal(root.find("ve/factory"), null);
  assert.equal(c1.data().get("runtime/commands/shared.cmd"), "h");
  assert.equal(c2.data().get("runtime/commands/shared.cmd"), "h");
  assert.equal((await c1.call("shared.cmd")).echo, "from-r1");
  assert.equal((await c2.call("shared.cmd")).echo, "from-r2");

  // Drop connection and exhaust maxReconnectAttempts -> transitions reconnecting -> failed
  failNext = true;
  sockets[0].drop();
  for (let i = 0; i < 60 && stateNode.get() !== "failed"; i++) await delay(10);
  assert.equal(stateNode.get(), "failed");
  assert.ok(phases.includes("connecting"));
  assert.ok(phases.includes("connected"));
  assert.ok(phases.includes("reconnecting"));
  assert.ok(phases.includes("failed"));

  c1.close();
  c2.close();
  assert.equal(c1.data().find("runtime/commands"), null);
  assert.equal(c2.data().find("runtime/commands"), null);
  assert.equal(stateNode.get(), "disconnected");

  // ve.rpc.mount + ve.rpc.run({ mount, rootGetter }) routes per-tree via _client and rejects after unmount
  failNext = false;
  await ve.rpc.mount("arm", "ws://r2", { rootGetter: () => root, reconnect: false, socketFactory: makeFactory("shared.cmd", "from-arm") });
  try {
    assert.equal((await ve.rpc.run("shared.cmd", {}, { mount: "arm", rootGetter: () => root })).echo, "from-arm");
    assert.ok(root.find("ve/service/node/client/arm/_client"));
    assert.equal("_client" in (root.find("ve/service/node/client/arm")?.toNative() ?? {}), false);
  } finally {
    ve.rpc.unmount("arm", { rootGetter: () => root });
  }
  assert.equal(root.find("ve/service/node/client/arm/_client"), null);
  await assert.rejects(ve.rpc.run("shared.cmd", {}, { mount: "arm", rootGetter: () => root }), /Not connected/);
});

test("SyncHub registers built-in ops in ve/factory/service/op and dispatches live without hub interference", async () => {
  const { SyncHub } = await import("../dist/sync.js");
  const root = new ve.Data("");
  root.at("sensor/v").set(null);

  const reg1 = new CommandRegistry(() => root);
  reg1.reg("only.one", () => 1, "One");
  const hub1 = new SyncHub(() => root, reg1);

  const opNode = root.find("ve/factory/service/op");
  assert.ok(opNode);
  assert.deepEqual(hub1.ops.keys(), [
    "get", "set", "pull", "push", "meta", "children", "erase", "reorder",
    "trigger", "subscribe", "unsubscribe", "commands", "describe",
  ]);

  // Live edit on ve/factory/service/op/_instruction reflects immediately in describe
  root.at("ve/factory/service/op/get/_instruction/description").set("Live op doc");
  const desc = await hub1.handleMessage({ op: "describe", params: { name: "get" } });
  assert.equal(desc.code, 0);
  assert.equal(desc.data.description, "Live op doc");

  // Custom op registered on ve/factory/service/op is live-dispatched and removable
  hub1.ops.reg("ping", ({ n = 1 }) => ({ pong: n }), "Custom ping");
  assert.deepEqual(await hub1.handleMessage({ op: "ping", params: { n: 7 } }), { code: 0, data: { pong: 7 } });
  assert.equal((await hub1.handleMessage({ op: "describe", params: { name: "ping" } })).data.description, "Custom ping");
  hub1.ops.unreg("ping");
  assert.equal((await hub1.handleMessage({ op: "ping" })).code, -3);

  // Two SyncHubs sharing one root keep separate command registries and peer sessions
  const root2 = new ve.Data("");
  const reg2 = new CommandRegistry(() => root2);
  reg2.reg("only.two", () => 2, "Two");
  const hub2 = new SyncHub(() => root, reg2);
  assert.deepEqual((await hub1.handleMessage({ op: "commands" })).data.commands.map(c => c.name), ["only.one"]);
  assert.deepEqual((await hub2.handleMessage({ op: "commands" })).data.commands.map(c => c.name), ["only.two"]);

  // subscribe with immediate:true on a null-valued node includes explicit data:null
  const peer = hub1.open(() => {});
  const sub = await peer.handle({ op: "subscribe", params: { path: "sensor/v", depth: 0, immediate: true } });
  assert.deepEqual(sub, { code: 0, data: null });
  peer.close();
});

test("NodeClient keeps subscriptions across a missing path and matches canonical notifications", async t => {
  const {root, server} = await fixture(t);
  const local = new ve.Data("");
  const link = new ve.rpc.NodeClient(server.wsUrl, "live", {
    rootGetter: () => local, reconnect: false,
  });
  await link.connect();
  t.after(() => link.close());
  for (const op of ["get", "pull", "children"]) {
    await assert.rejects(link[op]("missing"), {code: -3});
  }
  assert.equal(await link.get("missing", false), false);
  const item = root.at("items/tag");
  item.set(1);
  local.at("live/items/tag/nested").set("keep");
  assert.equal(await link.subscribe("items/#0", {depth: 0}), 1);
  assert.equal(local.get("live/items/tag"), 1);
  const other = await veservice.connect(server.wsUrl);
  t.after(() => other.close());
  const events = [];
  const off = await other.subscribe("items/tag#0", (p, v) => events.push([p, v]), {depth: 0});
  item.set(2);
  await Promise.all([link.get("items/tag"), other.get("items/tag")]);
  assert.deepEqual(events, [["items/tag", 2]]);
  assert.equal(local.get("live/items/tag"), 2);
  assert.equal(local.get("live/items/tag/nested"), "keep");
  await off();
  root.erase("items");
  await assert.rejects(link.subscribe("items/#0", {depth: 0}), {code: -3});
  const replacement = await fixture(t);
  replacement.root.at("items/tag").set(3);
  link.data().update("config/url", replacement.server.wsUrl);
  for (let i = 0; i < 150 && !link.connected; i++) await delay(10);
  assert.equal(link.connected, true);
  assert.equal(local.get("live/items/tag"), 3);
  assert.equal(local.get("live/items/tag/nested"), "keep");
  await link.unsubscribe("items/#0");
  replacement.root.at("items/tag").set(4);
  await link.get("items/tag");
  assert.equal(local.get("live/items/tag"), 3);
});

test("serve reads per-transport limits and asset text formats from the configured runtime", async t => {
  const root = new ve.Data("");
  root.at("ve/service/node/server/ws/config/max_payload").set(128);
  root.at("ve/service/node/server/http/config/max_payload").set(64);
  const {server, assets} = await fixture(t, {rootGetter: () => root});
  assert.equal(root.get("ve/service/node/server/ws/config/max_payload"), 128);
  for (const transport of ["http", "ws"]) {
    assert.equal(root.find(`ve/service/node/server/${transport}/enable`), null);
    const config = root.find(`ve/service/node/server/${transport}/config`);
    assert.equal(config.get("transport"), transport);
    assert.equal(config.get("schema"), "json");
    assert.equal(config.get("port"), 0);
    assert.equal(root.get(`ve/service/node/server/${transport}/runtime/port`), server.port);
  }
  const post = await fetch(server.httpUrl + "/ve", {method: "POST", body: "x".repeat(65)});
  assert.equal(post.status, 413);
  for (const route of ["/a/", "/asset/"]) {
    for (const format of ["xml", "md"]) {
      const response = await fetch(server.httpUrl + route + "catalog?format=" + format);
      assert.match(response.headers.get("content-type"), /^text\/plain/);
      assert.equal(await response.text(), ve.schema.fromAsset(format, assets.find("catalog")));
    }
  }
});

test("IPv6 loopback origins match bracketed authorities", async t => {
  const {server} = await fixture(t, {host: "::1", origins: ["http://[::1]:5173"]});
  const resp = await fetch(server.httpUrl + "/health", {headers: {origin: server.httpUrl}});
  assert.equal(resp.status, 200);
  const allowed = await fetch(server.httpUrl + "/health", {headers: {origin: "http://[::1]:5173"}});
  assert.equal(allowed.status, 200);
});

test("VeClient API parity, live subscribe_paths, named-mount ve/ mirroring, per-tree _client, and no batch/origin", async t => {
  const {server, root} = await fixture(t);
  root.at("items").fromNative([{v: 1}]);

  // 1. No batch(), Result, or DataEvent.origin dead code; VeError exported
  assert.equal("batch" in ve, false);
  assert.equal("Result" in ve, false);
  assert.equal(typeof ve.VeError, "function");
  let seenEvent = null;
  const probe = new ve.Data("p");
  probe.onChanged((ev) => { seenEvent = ev; });
  probe.set(1);
  assert.equal("origin" in seenEvent, false);

  // 2. VeClient direct parity & no send() subscribe backdoors
  const raw = await veservice.connect(server.wsUrl);
  t.after(() => raw.close());
  assert.equal("subscriptionKey" in raw, false);
  assert.equal("onEvent" in raw, false);
  await assert.rejects(raw.get("missing"), {code: -3});
  assert.equal(await raw.get("missing", false), false);
  assert.equal(await raw.meta("missing"), null);
  assert.equal(await raw.describe("missing"), null);
  assert.equal(await raw.erase("missing"), false);
  assert.equal(await raw.trigger("missing"), false);
  const xmlPull = await raw.pull("system", {format: "xml"});
  assert.equal(xmlPull.format, "xml");
  assert.match(xmlPull.text, /running/);

  // 3. config/subscribe_paths on the Data tree is single source of truth (no #initialTargets shadow)
  const local = new ve.Data("");
  const link = new ve.rpc.NodeClient(server.wsUrl, "remote", {
    rootGetter: () => local,
    reconnect: false,
    subscribePaths: [{path: "system/tick", depth: 0}],
  });
  t.after(() => link.close());
  assert.deepEqual(link.data().find("config/subscribe_paths")?.toNative(), [{path: "system/tick", depth: 0}]);
  // Edit config/subscribe_paths on the tree before connect() — live tree wins
  link.data().at("config/subscribe_paths").fromNative([{path: "system/status", depth: 0}], ve.COPY_STRICT);
  await link.connect();
  assert.equal(local.get("remote/system/status"), "running");
  assert.equal(local.find("remote/system/tick"), null);

  // 4. Named mount pull("") preserves remote ve/ subtree (only root mount protects local ve/)
  await link.pull("");
  assert.equal(local.get("remote/ve/service/node/server/http/config/transport"), "http");
  assert.equal(local.get("ve/service/node/client/remote/runtime/connected"), true);

  // 5. Two isolated Data roots can mount the same name ("arm") simultaneously via tree _client slot
  const second = await fixture(t);
  second.registry.reg("whoami", () => "second");
  const rootA = new ve.Data("");
  const rootB = new ve.Data("");
  await ve.rpc.mount("arm", server.wsUrl, {rootGetter: () => rootA, reconnect: false});
  await ve.rpc.mount("arm", second.server.wsUrl, {rootGetter: () => rootB, reconnect: false});
  try {
    assert.equal((await ve.rpc.run("advance", {n: 2}, {mount: "arm", rootGetter: () => rootA})).tick, 2);
    assert.equal(await ve.rpc.run("whoami", {}, {mount: "arm", rootGetter: () => rootB}), "second");
  } finally {
    ve.rpc.unmount("arm", {rootGetter: () => rootA});
    ve.rpc.unmount("arm", {rootGetter: () => rootB});
  }
});
