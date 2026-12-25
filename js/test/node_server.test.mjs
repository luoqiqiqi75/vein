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

test("RPC directly reuses veservice and mirrors local Node commands, events and binary assets", async t => {
  const {server, root, assets} = await fixture(t, {wsPath: "/live"});
  const clientRoot = new ve.Data("");
  const localRegistry = new CommandRegistry(() => clientRoot);
  const mounts = new AssetMountTable();
  const link = new ve.rpc.NodeClient(server.wsUrl, "", {
    rootGetter: () => clientRoot, registry: localRegistry, assets: mounts, reconnect: false,
  });
  await link.connect();
  t.after(() => link.close());
  assert.ok(link.service instanceof veservice.VeClient);
  assert.equal(await link.subscribe("system/tick", {depth: 0}), 0);
  const tick = clientRoot.at("system/tick");
  let accepted = 0;
  const result = await link.call("advance", {n: 6}, {async: true, onAccepted: () => accepted++});
  assert.equal(accepted, 1);
  assert.equal(result.data.tick, 6);
  assert.equal(tick.get(), 6);
  assert.equal((await localRegistry.run("advance", {n: 9})).data.tick, 9);
  assert.equal(tick.get(), 9);
  assert.equal(root.get("system/tick"), 9);
  assert.deepEqual(await link.remoteAssets(), ["catalog"]);
  await link.fetchAsset("catalog", "devices", {compress: true});
  assert.equal(mounts.find("devices/arm/dof").get(), 6);
  await link.pushAsset("new", ve.Asset.fromNative({version: 4}), {compress: true});
  assert.equal(assets.find("new/version").get(), 4);
  await link.unmountRemoteAsset("new");
  assert.equal(assets.find("new"), null);

  // A second server on the client side must not relay its discovered commands.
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
  assert.equal(root.get("ve/server/node/ws/runtime/peers"), 2);
  await one.set("system/tick", 1);
  await one.trigger("system/tick");
  assert.deepEqual(seen, [0, 1]);
  one.close();
  for (let i = 0; i < 100 && root.get("ve/server/node/ws/runtime/peers") === 2; i++) await delay(5);
  assert.equal(root.get("ve/server/node/ws/runtime/peers"), 1);
  await server.close();
  assert.equal(root.get("ve/server/node/ws/runtime/peers"), 0);
  assert.equal(root.get("ve/server/node/http/runtime/listening"), false);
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
        result = await ve.cmd.run("advance", n=10)
        assert result.data == {"tick": 10}
        assert tick.get() == 10
        await link.fetch_asset("catalog")
        assert ve.a("catalog/arm/dof").get() == 6
    finally:
        await ve.rpc.unmount()

asyncio.run(run())
`;
  await promisify(execFile)(process.env.PYTHON || "python", ["-c", code, py, server.httpUrl, server.wsUrl], {timeout: 15000});
});
