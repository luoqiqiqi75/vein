import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import ve, {
  Asset,
  AssetMountTable,
  CommandRegistry,
  COPY_DEFAULT,
  COPY_INSERT,
  COPY_REPLACE,
  COPY_STRICT,
  COPY_UPDATE,
  DATA_ADDED,
  DATA_REORDERED,
  Data,
  VeError,
  a,
  asset,
  cmd,
  d,
  data,
  schema,
  version,
} from "../dist/index.js";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const specPath = path.resolve(__dirname, "../../spec/data_conformance.json");
const spec = JSON.parse(fs.readFileSync(specPath, "utf8"));

const FLAG_MAP = {
  COPY_DEFAULT,
  COPY_INSERT,
  COPY_REPLACE,
  COPY_STRICT,
  COPY_STRICT_UPDATE: COPY_STRICT | COPY_UPDATE,
};

for (const tc of spec.cases) {
  test(`conformance: ${tc.id}`, async () => {
    data.reset();
    asset.unmountAll();
    cmd.clear();

    const events = new Map();
    const refs = new Map();

    for (const step of tc.steps) {
      switch (step.op) {
        case "expect_find_null":
          assert.equal(d(step.path, false), null);
          break;
        case "expect_find_exists":
          assert.notEqual(d(step.path, false), null);
          break;
        case "expect_get":
          assert.deepEqual(data.root().get(step.path), step.expected);
          break;
        case "expect_count": {
          const node = d(step.path, false);
          assert.notEqual(node, null);
          assert.equal(node.count(), step.expected);
          break;
        }
        case "at":
          d(step.path);
          break;
        case "set":
          d(step.path).set(step.value);
          break;
        case "update": {
          const changed = data.root().update(step.path, step.value);
          assert.equal(changed, step.expect_changed);
          break;
        }
        case "append": {
          const ch = d(step.path).append(step.name);
          ch.set(step.value);
          break;
        }
        case "expect_keys": {
          const keys = d(step.path, false).childEntries().map((e) => e.key);
          assert.deepEqual(keys, step.expected);
          break;
        }
        case "expect_child_names":
          assert.deepEqual(d(step.path, false).childNames(), step.expected);
          break;
        case "listen_changed": {
          events.set(step.tag, []);
          d(step.path).onChanged((ev) => events.get(step.tag).push(ev));
          break;
        }
        case "listen_added": {
          events.set(step.tag, []);
          d(step.path).onAdded((ev) => events.get(step.tag).push(ev));
          break;
        }
        case "listen_removed": {
          events.set(step.tag, []);
          d(step.path).onRemoved((ev) => events.get(step.tag).push(ev));
          break;
        }
        case "listen_reordered": {
          events.set(step.tag, []);
          d(step.path).onReordered((ev) => events.get(step.tag).push(ev));
          break;
        }
        case "listen_activated": {
          events.set(step.tag, []);
          d(step.path).onActivated((ev) => events.get(step.tag).push(ev));
          break;
        }
        case "reorder_move": {
          const changed = d(step.path, false).reorder(step.from, step.to);
          assert.equal(changed, step.expect_changed);
          break;
        }
        case "reorder_list": {
          const changed = d(step.path, false).reorder(step.order);
          assert.equal(changed, step.expect_changed);
          break;
        }
        case "watch":
          d(step.path).watch(step.on);
          break;
        case "watch_all":
          d(step.path).watchAll(step.on, step.depth ?? -1);
          break;
        case "silent":
          d(step.path).silent(step.on);
          break;
        case "expect_event_count":
          assert.equal(events.get(step.tag).length, step.expected);
          break;
        case "expect_event_count_gte":
          assert.ok(events.get(step.tag).length >= step.expected);
          break;
        case "clear_events":
          events.get(step.tag).length = 0;
          break;
        case "mark_ref":
          refs.set(step.ref, d(step.path, false));
          break;
        case "expect_same_ref":
          assert.equal(d(step.path, false), refs.get(step.ref));
          break;
        case "copy":
          d(step.to).copy(d(step.from, false), FLAG_MAP[step.flags]);
          break;
        case "asset_from_data_roundtrip_mount": {
          const shard = Asset.fromData(d(step.source, false));
          const raw = shard.toBytes();
          const reloaded = Asset.fromBytes(raw);
          asset.mount(step.mount, reloaded);
          break;
        }
        case "expect_asset_get": {
          const node = a(step.path);
          assert.notEqual(node, null);
          assert.deepEqual(node.get(), step.expected);
          break;
        }
        case "expect_asset_null":
          assert.equal(a(step.path), null);
          break;
        case "data_from_asset": {
          const node = a(step.asset_path);
          assert.notEqual(node, null);
          d(step.data_path).fromAsset(node);
          break;
        }
        case "asset_unmount":
          assert.equal(asset.unmount(step.mount), true);
          break;
        case "cmd_reg_echo": {
          const mul = step.multiplier;
          cmd.reg(step.name, ({ x }) => ({ value: Number(x) * mul }), step.desc);
          break;
        }
        case "cmd_update_echo": {
          const mul = step.multiplier;
          cmd.update(step.name, ({ x }) => ({ value: Number(x) * mul }), step.desc);
          break;
        }
        case "cmd_unreg":
          assert.equal(cmd.unreg(step.name), true);
          break;
        case "cmd_expect_has":
          assert.equal(cmd.has(step.name), step.expected);
          break;
        case "cmd_expect_keys":
          assert.deepEqual(cmd.keys(), step.expected);
          break;
        case "cmd_run": {
          if (step.expect_ok) {
            const out = await cmd.run(step.name, step.params);
            assert.equal(out.value, step.expect_value);
          } else {
            await assert.rejects(
              cmd.run(step.name, step.params),
              (err) => err instanceof VeError && err.code < 0
            );
          }
          break;
        }
        case "from_native":
          d(step.path).fromNative(step.value);
          break;
        case "expect_to_native": {
          const node = d(step.path, false);
          assert.notEqual(node, null);
          assert.deepEqual(node.toNative(), step.expected);
          break;
        }
        case "expect_dump_contains": {
          const node = d(step.path, false);
          assert.notEqual(node, null);
          const text = node.dump();
          for (const sub of step.substrings) {
            assert.ok(text.includes(sub), `Expected ${sub} in:\n${text}`);
          }
          break;
        }
        case "schema_bin_roundtrip": {
          const raw = schema.fromData("bin", d(step.from, false));
          assert.equal(schema.toData("bin", d(step.to), raw), true);
          break;
        }
        case "schema_json_roundtrip": {
          const raw = schema.fromData("json", d(step.from, false));
          assert.equal(schema.toData("json", d(step.to), raw), true);
          break;
        }
      default:
          throw new Error(`Unknown conformance op: ${step.op}`);
      }
    }
  });
}

test("unified bin schema <-> Asset interop + GZIP compression & checksum auto-detection", () => {
  const src = new ve_Data_helper();
  function ve_Data_helper() {
    data.reset();
    const r = d("unified");
    r.set("root-val");
    for (let i = 0; i < 20; i++) {
      const n = r.append(`node_${i}`);
      n.at("score").set(i * 3.5);
      n.at("title").set(`item_${i}`);
    }
    r.append("dup").set(100);
    r.append("dup").set(200);
    r.append("_hidden").set(999);
    r.at("meta/list").set([1, "two", true, { k: 2.5 }]);
    r.at("meta/bytes").set(new Uint8Array([0x00, 0x01, 0xfe, 0xff]));
    return r;
  }

  // 1. Uncompressed bin -> Asset.fromBytes directly
  const raw = schema.fromData("bin", src, { autoIgnore: true, compress: false, checksum: true });
  assert.equal(String.fromCharCode(raw[0], raw[1], raw[2], raw[3]), "VEIN");
  const aRaw = Asset.fromBytes(raw);
  assert.equal(aRaw.get(), "root-val");
  assert.equal(aRaw.find("_hidden"), null);
  assert.equal(aRaw.at("node_19/score").get(), 19 * 3.5);
  assert.equal(aRaw.at("dup#1").get(), 200);
  assert.deepEqual(aRaw.at("meta/list").get(), [1, "two", true, { k: 2.5 }]);
  assert.deepEqual(aRaw.at("meta/bytes").get(), new Uint8Array([0x00, 0x01, 0xfe, 0xff]));

  // 2. Compressed GZIP -> auto-detected by both Asset.fromBytes and schema.toData("bin")
  const gz = schema.fromData("bin", src, { autoIgnore: true, compress: true, checksum: true });
  assert.equal(gz[0], 0x1f);
  assert.equal(gz[1], 0x8b);
  assert.ok(gz.byteLength < raw.byteLength);

  const aGz = Asset.fromBytes(gz);
  assert.equal(aGz.at("node_15/title").get(), "item_15");

  const dst = d("dst");
  assert.equal(schema.toData("bin", dst, gz, COPY_STRICT), true);
  assert.equal(dst.get(), "root-val");
  assert.equal(dst.at("dup#1").get(), 200);

  // 3. Asset.toBytes({ compress: true, checksum: true }) -> schema.toData("bin")
  const repacked = aRaw.toBytes({ compress: true, checksum: true });
  assert.equal(repacked[0], 0x1f);
  const dst2 = d("dst2");
  assert.equal(schema.toData("bin", dst2, repacked, COPY_STRICT), true);
  assert.deepEqual(dst2.at("meta/list").get(), [1, "two", true, { k: 2.5 }]);

  // 4. Corrupted checksum rejected cleanly
  const bad = raw.slice();
  bad[bad.byteLength - 1] ^= 0xff;
  dst.at("marker").set(777);
  assert.equal(schema.toData("bin", dst, bad), false);
  assert.equal(dst.at("marker").get(), 777);
  assert.throws(() => Asset.fromBytes(bad));

  // 5. Pure longest-prefix mount table (aligned with C++ ve::asset, no virtual mount dirs)
  asset.unmountAll();
  assert.equal(a(), null);
  assert.deepEqual(asset.mounts(), []);
  assert.equal(a("knoledge"), null);

  const lawShard = Asset.fromNative({ 宪法: "1982" }, "法律知识库");
  const taxShard = Asset.fromNative({ 动物界: { 脊索动物门: "ok" } }, "动植物分类");
  asset.mount("knowledge/law", lawShard);
  asset.mount("knowledge/taxonomy", taxShard);

  assert.deepEqual(asset.mounts(), ["knowledge/law", "knowledge/taxonomy"]);
  assert.equal(a(), null);
  assert.equal(a("knowledge"), null);
  assert.equal(a("knowledge/law"), lawShard);
  assert.equal(a("knowledge/law/宪法")?.get(), "1982");
  assert.equal(a("knowledge/taxonomy/动物界/脊索动物门")?.get(), "ok");
  assert.equal(lawShard.parent(), null);
  assert.equal(lawShard.path(), "");
  assert.equal(a("knoledge"), null);
  asset.unmountAll();
});

test("C++ ve/... system tree alignment, Node<Asset>/Data parity, encapsulation & Promise once()", async () => {
  data.reset();
  cmd.clear();
  asset.unmountAll();

  // 1. C++-aligned ve/factory/cmd & ve/factory/version live on d("ve/...") (no _ve!)
  const ping = ({ x }) => x;
  cmd.reg(
    "demo.ping",
    ping,
    {
      description: "Ping command",
      usage: "demo.ping [x]",
      input_schema: { type: "object", properties: { x: { type: "integer" } } },
    }
  );
  assert.deepEqual(d().ls(), ["ve"]);
  assert.equal(d("_ve", false), null);
  assert.equal(d("ve/factory/cmd/demo/ping")?.get(), ping);
  assert.equal(d("ve/factory/cmd/demo/ping/_instruction/description")?.get(), "Ping command");
  assert.equal(
    d("ve/factory/cmd/demo/ping/_instruction/input_schema/properties/x/type")?.get(),
    "integer"
  );

  // Live two-way truth: editing the Data node directly updates cmd.describe()!
  d("ve/factory/cmd/demo/ping/_instruction/description").set("Updated via Data tree");
  assert.equal(cmd.describe("demo.ping")?.description, "Updated via Data tree");

  version.reg("ve.core", 30000);
  assert.equal(d("ve/factory/version/ve/core")?.get(), 30000);
  assert.equal(version.number("ve.core"), 30000);
  assert.equal(version.check("ve.core", 30000), true);
  assert.equal(version.check("ve.core", 40000), false);
  d("ve/factory/version/ve/core").set(1.5);
  assert.equal(version.number("ve/core"), 0);
  version.reg("//ve//core/", 42.5);
  assert.equal(version.number("ve.core"), 42);

  cmd.unreg("demo.ping");
  assert.equal(d("ve/factory/cmd/demo", false), null);

  // 2. Concise API surface (no mechanical atKey/atPath/findKey/reserve bloat) + root/parent(level)/cd
  const notFoundErr = new VeError("not found", -3);
  assert.ok(notFoundErr instanceof Error);
  assert.equal(notFoundErr.code, -3);
  assert.equal(notFoundErr.message, "not found");
  const badErr = new VeError("bad", -5, { k: 1 });
  assert.equal(badErr.code, -5);
  assert.equal(badErr.data.k, 1);

  const navShard = Asset.fromNative({ a: 10, b: { sub: 25 }, c: 30 }, "nav");
  assert.equal(navShard.first()?.name(), "a");
  assert.equal(navShard.last()?.name(), "c");
  assert.equal(navShard.first()?.next()?.name(), "b");
  assert.equal(navShard.last()?.prev()?.name(), "b");
  const subAsset = navShard.find("b/sub");
  assert.notEqual(subAsset, null);
  assert.equal(subAsset.root(), navShard);
  assert.equal(subAsset.parent(0), subAsset);
  assert.equal(subAsset.parent(1)?.name(), "b");
  assert.equal(subAsset.parent(), subAsset.parent(1));
  assert.equal(subAsset.parent(2), navShard);
  assert.equal(subAsset.parent(3), null);
  assert.equal(subAsset.parent(-1), null);
  assert.equal(subAsset.cd("..")?.name(), "b");
  assert.equal(subAsset.cd("../..")?.cd("c")?.get(), 30);
  assert.equal(subAsset.cd("/a")?.get(), 10);
  assert.equal(navShard.isAncestorOf(subAsset), true);
  assert.equal(navShard.get("a", 999), 10);
  assert.equal(navShard.get("missing/path", 999), 999);
  assert.equal(navShard.get(), null);
  assert.equal(Asset.fromNative(null, "empty").get("", "root-def"), "root-def");
  assert.equal("atPath" in navShard, false);
  assert.equal("atKey" in navShard, false);
  assert.equal("findKey" in navShard, false);

  // 3. Zero _private properties or C++-only shims on Data / Asset / CommandRegistry
  const node = d("sensor/temp");
  assert.equal(node.root(), d());
  assert.equal(node.parent(0), node);
  assert.equal(node.parent(1), d("sensor"));
  assert.equal(node.parent(2), d());
  assert.equal(node.cd(".."), d("sensor"));
  assert.equal(node.cd("/sensor/temp"), node);
  // `find`/`at` treat `..` as a literal child name, NOT parent navigation!
  const dotDotChild = d("sensor").at("..");
  assert.equal(dotDotChild.name(), "..");
  assert.equal(d("sensor").find(".."), dotDotChild);
  d("sensor").rm(dotDotChild);

  // `get(path, defaultValue)` preserves falsy values (0, false, "") and falls back on missing/null
  d("sensor/zero").set(0);
  d("sensor/flag").set(false);
  d("sensor/empty").set("");
  assert.equal(d("sensor").get("zero", 99), 0);
  assert.equal(d("sensor").get("flag", true), false);
  assert.equal(d("sensor").get("empty", "fallback"), "");
  assert.equal(d("sensor").get("missing", 42), 42);
  assert.equal(d("sensor/temp").get("", "unset"), "unset");
  assert.equal(ve.get("sensor/missing", "top-def"), "top-def");

  assert.equal("atPath" in node, false);
  assert.equal("atKey" in node, false);
  assert.equal("findKey" in node, false);
  assert.equal(typeof node.reserve, "function");
  assert.deepEqual(Object.keys(node), []);
  for (const prop of Object.getOwnPropertyNames(Data.prototype)) {
    assert.equal(prop.startsWith("_"), false, `Leaked Data method: ${prop}`);
  }
  assert.equal("toWireTree" in node, false);
  assert.equal("fromWireTree" in Data, false);
  assert.equal("thenChanged" in node, false);
  assert.equal("then" in node, false);

  // 3b. Batch insert, append(name, overlap), XML & Markdown schemas, search & cmd.batch
  const listRoot = new Data("listRoot");
  const addedEvents = [];
  listRoot.on(DATA_ADDED, (ev) => addedEvents.push({ key: ev.key, overlap: ev.overlap }));
  const firstDup = listRoot.append("item", 2); // 1 + 2 = 3 items
  assert.equal(listRoot.count("item"), 3);
  assert.equal(listRoot.child("item", 0), firstDup);
  assert.deepEqual(addedEvents, [{ key: "item#0", overlap: 2 }]);
  assert.equal(listRoot.keyOf(firstDup), "item#0");
  listRoot.append(2); // 1 + 2 = 3 anon items
  assert.deepEqual(listRoot.ls(), ["item#0", "item#1", "item#2", "#3", "#4", "#5"]);
  assert.equal(listRoot.count(""), 3);
  assert.equal(listRoot.count(), 6);
  assert.equal(listRoot.insert(new Data("oob"), 99), false);
  assert.equal(listRoot.insert(new Data("oob"), -99), false);

  // XML Schema (@attr + text + duplicate tags + lenient HTML)
  assert.deepEqual(schema.formats(), ["bin", "json", "md", "xml"]);
  const xmlIn = `<robot id="arm6"><joint name="j1">1.5</joint><joint name="j2">-0.5</joint></robot>`;
  const xmlNode = new Data("robot");
  assert.equal(schema.toData("xml", xmlNode, xmlIn), true);
  assert.equal(xmlNode.get("@id"), "arm6");
  assert.equal(xmlNode.find("joint")?.get("@name"), "j1");
  assert.equal(xmlNode.find("joint")?.get(), "1.5");
  assert.equal(xmlNode.find("joint#1")?.get("@name"), "j2");
  const xmlOut = schema.fromData("xml", xmlNode);
  const xmlRound = new Data("robot");
  assert.equal(schema.toData("xml", xmlRound, xmlOut), true);
  assert.equal(xmlRound.find("joint#1")?.get(), "-0.5");

  const htmlNode = new Data("page");
  assert.equal(schema.toData("xml", htmlNode, `<div><img src="a.png"><p>Hello</div>`), true);
  assert.equal(htmlNode.find("img")?.get("@src"), "a.png");
  assert.equal(htmlNode.find("p")?.get(), "Hello");

  // Markdown Schema (preamble, headings, code fence, _title, _level)
  const mdText = [
    "Preamble intro.",
    "",
    "# **Core** Engine",
    "Main body",
    "```",
    "# Not a heading",
    "```",
    "### Deep Jump",
    "Jumped body",
  ].join("\n");
  const mdNode = new Data("doc");
  assert.equal(schema.toData("md", mdNode, mdText), true);
  assert.equal(mdNode.get(), "Preamble intro.");
  const coreSec = mdNode.child("Core Engine");
  assert.notEqual(coreSec, null);
  assert.equal(coreSec.get("_title"), "**Core** Engine");
  assert.ok(String(coreSec.get()).includes("# Not a heading"));
  const deepSec = coreSec.child("Deep Jump");
  assert.notEqual(deepSec, null);
  assert.equal(deepSec.get("_level"), 3);
  const mdExported = schema.fromData("md", mdNode);
  assert.ok(mdExported.includes("# **Core** Engine"));
  assert.ok(mdExported.includes("### Deep Jump"));

  // Search (Data, Asset, cmd.run("search"), cmd.batch)
  d("cfg/http_port").set(8080);
  d("cfg/ws_port").set(12100);
  d("cfg/host").set("localhost");
  assert.deepEqual(d().search("*_port", { mode: "glob" }), ["cfg/http_port", "cfg/ws_port"]);
  assert.deepEqual(d().search("8080", { target: "value" }), ["cfg/http_port"]);
  assert.deepEqual(navShard.search("sub", { mode: "exact" }), ["b/sub"]);

  ve.registerBuiltins(cmd);
  cmd.reg("math.inc", ({ v }) => Number(v) + 1);
  const batchRes = await cmd.batch([
    ["math.inc", { v: 10 }],
    { cmd: "search", params: { pattern: "*_port", mode: "glob" } },
  ]);
  assert.equal(batchRes[0], 11);
  assert.deepEqual(batchRes[1], { matches: ["cfg/http_port", "cfg/ws_port"], count: 2 });
  cmd.unreg("math.inc");

  const shard = Asset.fromNative({ a: 1 }, "s");
  assert.deepEqual(Object.keys(shard), []);
  for (const prop of Object.getOwnPropertyNames(Asset.prototype)) {
    assert.equal(prop.startsWith("_"), false, `Leaked Asset method: ${prop}`);
  }
  for (const prop of Object.getOwnPropertyNames(Asset)) {
    assert.equal(prop.startsWith("_"), false, `Leaked static Asset member: ${prop}`);
  }
  for (const prop of Object.getOwnPropertyNames(cmd.constructor.prototype)) {
    assert.equal(prop.startsWith("_"), false, `Leaked CommandRegistry method: ${prop}`);
  }
  assert.equal("regRemote" in cmd, false);
  assert.equal("unregRemote" in cmd, false);
  assert.equal("clearRemoteOrigin" in cmd, false);
  assert.equal("list" in cmd, false);
  assert.equal("onChange" in cmd, false);
  assert.equal("onChange" in asset, false);
  assert.equal("runLocal" in cmd, false);

  // 4. Idiomatic Promise once() + callback once() + safe async return of Data (not Thenable!)
  const returnedNode = await (async () => node)();
  assert.equal(returnedNode, node);

  const pChanged = node.once();
  queueMicrotask(() => node.set(42.5));
  const ev = await pChanged;
  assert.equal(ev.value, 42.5);

  const listNode = d("items");
  const pAdded = listNode.once(DATA_ADDED);
  queueMicrotask(() => listNode.append("x").set(1));
  const addEv = await pAdded;
  assert.equal(addEv.key, "x");

  listNode.append("y").set(2);
  const pReordered = listNode.once(DATA_REORDERED);
  queueMicrotask(() => listNode.reorder(0, 1));
  const reEv = await pReordered;
  assert.equal(reEv.signal, DATA_REORDERED);
  assert.equal(reEv.op, "reorder");
  assert.deepEqual(listNode.ls(), ["y", "x"]);
});

test("strict copy preserves the first named child and its listeners when multiplicity changes", () => {
  const target = new Data("");
  const first = target.append("a").set(1);
  const changed = [];
  first.onChanged(ev => changed.push(ev.value));
  const source = new Data("");
  source.append("a").set(2);
  source.append("a").set(3);
  target.copy(source, COPY_STRICT);
  assert.equal(target.find("a#0"), first);
  assert.equal(target.get("a#1"), 3);
  target.fromNative({a: 4}, COPY_STRICT);
  assert.equal(target.find("a"), first);
  assert.deepEqual(changed, [2, 4]);
});

test("text formats omit JSON container markers and preserve scalar content", () => {
  const root = new Data("root").fromNative({parent: {name: "item", empty: {}, rows: [], zero: 0}});
  for (const format of ["xml", "md"]) {
    const text = schema.fromData(format, root);
    assert.match(text, /item/);
    assert.match(text, /0/);
    assert.doesNotMatch(text, /\[object Object\]|\{\}|\[\]/);
  }
});

test("unregistering a prefix preserves nested commands and registry stays pure local", async () => {
  const root = new Data();
  const registry = new CommandRegistry(() => root);
  registry.reg("a", () => 0);
  registry.reg("a.b", () => 1);
  const child = root.find("ve/factory/cmd/a/b");
  assert.ok(child);
  registry.unreg("a");
  assert.equal(registry.has("a"), false);
  assert.equal(root.find("ve/factory/cmd/a").get(), null);
  assert.equal(root.find("ve/factory/cmd/a/b"), child);
  assert.equal(root.find("ve/factory/cmd/a/_instruction"), null);
  assert.equal(await registry.run("a.b"), 1);
  registry.unreg("a.b");
  assert.equal(root.find("ve/factory/cmd/a"), null);

  ve.registerBuiltins(registry);
  assert.deepEqual(registry.keys(), ["search"]);
  assert.equal("origin" in registry.describe("search"), false);
  assert.ok((await registry.run("search", { pattern: "a" })).matches.includes("ve/factory/cmd/search"));
  await assert.rejects(
    registry.run("missing"),
    (err) => err instanceof VeError && err.code === -3
  );
});

test("MessagePack rejects incomplete values and treats special keys as ordinary data", async () => {
  const {mpUnpack} = await import("../dist/bin-format.js");
  const read = bytes => mpUnpack(bytes, new DataView(bytes.buffer, bytes.byteOffset, bytes.length), 0);
  const raw = Uint8Array.from([0x81, 0xa9, ...new TextEncoder().encode("__proto__"),
    0x93, 0xd9, 2, 65, 66, 0xc5, 0, 1, 12, 0xcd, 1, 2]);
  for (let end = 0; end < raw.length; ++end) {
    assert.throws(() => read(raw.subarray(0, end)), RangeError);
  }
  const [decoded, end] = read(raw);
  assert.equal(raw.length, end);
  assert.equal(Object.getPrototypeOf(decoded), Object.prototype);
  assert.ok(Object.hasOwn(decoded, "__proto__"));
  assert.deepEqual(decoded.__proto__, ["AB", Uint8Array.of(12), 258]);
  assert.throws(() => read(Uint8Array.of(0xdd, 255, 255, 255, 255)), RangeError);
  assert.throws(() => read(new Uint8Array(150).fill(0x91)), RangeError);
  const input = JSON.parse('{"__proto__":{"x":12}}');
  assert.deepEqual(new Data().fromNative(input).toNative(-1, false), input);
});

test("bin shared name offsets respect the string length of each record", async () => {
  const {BIN_HEADER_SIZE, BIN_RECORD_SIZE, decodeBinRecords} = await import("../dist/bin-format.js");
  const bytes = Asset.fromNative({alpha: 1, beta: 2}).toBytes({checksum: false});
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const first = BIN_HEADER_SIZE + BIN_RECORD_SIZE;
  const second = first + BIN_RECORD_SIZE;
  dv.setUint32(second + 8, dv.getUint32(first + 8, true), true);
  dv.setUint32(second + 12, 3, true);
  assert.deepEqual(decodeBinRecords(bytes).map(r => r.name), ["", "alpha", "alp"]);
});

test("GZIP asset output is bounded by both ISIZE and the decompression limit", () => {
  const gz = Asset.fromNative({value: 1}).toBytes({compress: true});
  const dv = new DataView(gz.buffer, gz.byteOffset, gz.length);
  for (const n of [1, 256 * 1024 * 1024 + 1]) {
    dv.setUint32(gz.length - 4, n, true);
    assert.throws(() => Asset.fromBytes(gz), /GZIP output exceeds/);
  }
});

test("reserve/capacity persistence, direct Asset schema ops, strict parseKey & child(name, -1)", async () => {
  const { parseKey } = await import("../dist/data.js");

  // 1. Lazy storage via reserve / capacity without polluting node value
  const leaf = new Data("leaf");
  assert.equal(leaf.get(), null);
  assert.deepEqual(leaf.capacity(), [-1, -1]);
  assert.equal(leaf.toNative(), null);

  const listNode = new Data("arr").reserve(0);
  assert.equal(listNode.get(), null);
  assert.deepEqual(listNode.capacity(), [0, -1]);
  assert.deepEqual(listNode.toNative(), []);

  const dictNode = new Data("obj").reserve(0, 0);
  assert.equal(dictNode.get(), null);
  assert.deepEqual(dictNode.capacity(), [0, 0]);
  assert.deepEqual(dictNode.toNative(), {});

  // Persistence across take() / clear()
  listNode.append("").set(10);
  listNode.clear();
  assert.deepEqual(listNode.capacity(), [0, -1]);
  assert.deepEqual(listNode.toNative(), []);

  dictNode.append("k").set(1);
  dictNode.take("k");
  assert.deepEqual(dictNode.capacity(), [0, 0]);
  assert.deepEqual(dictNode.toNative(), {});

  // Round-trip empty {} / [] / null across Data, Asset, JSON, and bin
  const sample = { obj: {}, arr: [], nil: null, nonempty: { a: 1 }, nums: [1, 2] };
  const root = new Data("root").fromNative(sample);
  assert.equal(root.find("obj")?.get(), null);
  assert.ok((root.find("obj")?.capacity()[1] ?? -1) >= 0);
  assert.equal(root.find("arr")?.get(), null);
  assert.deepEqual(root.find("arr")?.capacity(), [0, -1]);
  assert.equal(root.find("nil")?.get(), null);
  assert.deepEqual(root.find("nil")?.capacity(), [-1, -1]);
  assert.deepEqual(root.toNative(), sample);

  const shard = Asset.fromNative(sample, "root");
  assert.equal(shard.find("obj")?.get(), null);
  assert.deepEqual(shard.find("obj")?.capacity(), [0, 0]);
  assert.equal(shard.find("arr")?.get(), null);
  assert.deepEqual(shard.find("arr")?.capacity(), [0, -1]);
  assert.equal(shard.find("nil")?.get(), null);
  assert.deepEqual(shard.find("nil")?.capacity(), [-1, -1]);
  assert.equal(shard.find("nonempty")?.get(), null);
  assert.deepEqual(shard.find("nonempty")?.capacity(), [1, 1]);
  assert.equal(shard.find("nums")?.get(), null);
  assert.deepEqual(shard.find("nums")?.capacity(), [2, -1]);
  assert.deepEqual(shard.toNative(), sample);
  assert.deepEqual(Asset.fromAsset(shard).toNative(), sample);

  for (const fmt of ["xml", "md"]) {
    assert.doesNotMatch(schema.fromAsset(fmt, shard), /\[object Object\]|\{\}|\[\]/);
  }

  const binBytes = schema.fromAsset("bin", shard);
  const fromBinAsset = schema.toAsset("bin", binBytes);
  assert.notEqual(fromBinAsset, null);
  assert.deepEqual(fromBinAsset.toNative(), sample);

  const fromBinData = new Data("root");
  assert.equal(schema.toData("bin", fromBinData, binBytes), true);
  assert.deepEqual(fromBinData.toNative(), sample);

  const jsonAsset = schema.toAsset("json", schema.fromAsset("json", shard));
  assert.notEqual(jsonAsset, null);
  assert.deepEqual(jsonAsset.toNative(), sample);

  // COPY_INSERT fills null node values (including lazy empty containers) and preserves non-null scalars
  const mergeDst = new Data("dst").fromNative({ nil: null, str: "", list: [], dict: {} });
  mergeDst.fromNative({ nil: 1, str: 2, list: 3, dict: 4, added: 5 }, COPY_INSERT);
  assert.deepEqual(mergeDst.toNative(), { nil: 1, str: "", list: 3, dict: 4, added: 5 });

  // 2. Strict parseKey & child(name, -1) rejected on both Data and Asset
  assert.deepEqual(parseKey("item"), ["item", 0]);
  assert.deepEqual(parseKey("item#2"), ["item", 2]);
  assert.deepEqual(parseKey("#3"), ["", 3]);
  assert.deepEqual(parseKey("item#"), ["item", 0]);
  assert.deepEqual(parseKey("#"), ["", 0]);
  assert.equal(parseKey(""), null);
  assert.equal(parseKey("item#-1"), null);
  assert.equal(parseKey("#-1"), null);
  assert.equal(parseKey("item#abc"), null);

  const dup = new Data("dup");
  dup.append("tag").set("first");
  dup.append("tag").set("second");
  assert.equal(dup.child("tag", 0)?.get(), "first");
  assert.equal(dup.child("tag", 1)?.get(), "second");
  assert.equal(dup.child("tag", -1), null);
  assert.equal(dup.find("tag#-1"), null);
  assert.equal(dup.child(-1)?.get(), "second");

  const dupAsset = Asset.fromData(dup);
  assert.equal(dupAsset.child("tag", 0)?.get(), "first");
  assert.equal(dupAsset.child("tag", 1)?.get(), "second");
  assert.equal(dupAsset.child("tag", -1), null);
  assert.equal(dupAsset.find("tag#-1"), null);
  assert.equal(dupAsset.child(-1)?.get(), "second");
});

test("CommandRegistry Asset instruction mount, $ref expansion, Data overlay & unreg isolation", () => {
  const root = new Data("");
  const assets = new AssetMountTable();
  const registry = new CommandRegistry(() => root, assets);

  const pack = Asset.fromNative({
    definitions: {
      Pose: {
        type: "object",
        properties: {
          x: { type: "number" },
          unit: { $ref: "#/definitions/Unit" },
        },
      },
      Unit: { type: "string", enum: ["mm", "m"] },
    },
    robot: {
      move: {
        instruction: {
          description: "Static Asset description",
          usage: "robot.move <pose>",
          input_schema: { $ref: "#/definitions/Pose" },
        },
      },
    },
  });
  assert.equal(registry.mount(pack), true);

  // Register handler with no ad-hoc metadata: Asset instruction supplies all fields, Data stays clean
  registry.reg("robot.move", () => "ok");
  assert.equal(root.find("ve/factory/cmd/robot/move/_instruction"), null);
  const meta1 = registry.describe("robot.move");
  assert.equal(meta1?.description, "Static Asset description");
  assert.equal(meta1?.usage, "robot.move <pose>");
  assert.deepEqual(meta1?.input_schema?.properties?.x, { type: "number" });
  assert.deepEqual(meta1?.definitions?.Unit, { type: "string", enum: ["mm", "m"] });

  // Ad-hoc reg description lives on Data and overlays on top of Asset without mutating Asset
  registry.reg("robot.move", () => "ok2", "Ad-hoc Data override");
  assert.equal(root.find("ve/factory/cmd/robot/move/_instruction/description")?.get(), "Ad-hoc Data override");
  assert.equal(assets.find("ve/factory/cmd/robot/move/instruction/description")?.get(), "Static Asset description");
  const meta2 = registry.describe("robot.move");
  assert.equal(meta2?.description, "Ad-hoc Data override");
  assert.equal(meta2?.usage, "robot.move <pose>");
  assert.deepEqual(meta2?.input_schema?.properties?.x, { type: "number" });

  // unreg cleans Data only and leaves Asset untouched
  assert.equal(registry.unreg("robot.move"), true);
  assert.equal(root.find("ve/factory/cmd/robot"), null);
  assert.equal(assets.find("ve/factory/cmd/robot/move/instruction/description")?.get(), "Static Asset description");

  // Re-registering without ad-hoc opts immediately sees the untouched Asset instruction again
  registry.reg("robot.move", () => "ok3", "");
  assert.equal(registry.describe("robot.move")?.description, "Static Asset description");
  assert.equal(registry.unmount(), true);
});

test("raw command adapts at registration without _raw child node and custom factory namespaces stay isolated", async () => {
  const root = new Data("");
  const assets = new AssetMountTable();
  const registry = new CommandRegistry(() => root, assets);

  registry.reg("raw.echo", (_ctx, inD, outD) => {
    outD.set("got", inD.toNative());
  }, { raw: true });
  const rawNode = root.find("ve/factory/cmd/raw/echo");
  assert.ok(rawNode);
  assert.equal(rawNode.find("_raw"), null);
  assert.equal(rawNode.count(), 0);
  assert.deepEqual(await registry.run("raw.echo", { x: 3 }), { got: { x: 3 } });
  assert.deepEqual(await registry.run("raw.echo", [4, 5]), { got: [4, 5] });

  // Updating description preserves wrapped raw handler
  assert.equal(registry.update("raw.echo", undefined, "Raw echo"), true);
  assert.equal(registry.describe("raw.echo")?.description, "Raw echo");
  assert.deepEqual(await registry.run("raw.echo", { ok: true }), { got: { ok: true } });

  // Explicit return overrides outD; throwing VeError propagates code and data
  registry.reg("raw.out", (_ctx, inD, outD) => {
    outD.set("v", inD.get("n"));
  }, { raw: true });
  assert.equal(root.find("ve/factory/cmd/raw/out/_raw"), null);
  assert.deepEqual(await registry.run("raw.out", { n: 9 }), { v: 9 });
  registry.reg("raw.fail", () => {
    throw new VeError("bad raw", -2, { field: "n" });
  }, { raw: true });
  await assert.rejects(
    registry.run("raw.fail"),
    (err) => err instanceof VeError && err.code === -2 && err.data?.field === "n"
  );

  // Custom factory namespace maps cleanly under ve/factory/<name>
  const opReg = new CommandRegistry(() => root, assets, "service/op");
  assert.equal(opReg.assetPath("get"), "ve/factory/service/op/get");
  opReg.reg("ping", () => "pong", "Ping op");
  assert.equal(typeof root.get("ve/factory/service/op/ping"), "function");
  assert.equal(registry.has("ping"), false);
  assert.equal(await opReg.run("ping"), "pong");

  // registerBuiltins does not overwrite an existing local search handler
  registry.reg("search", () => "custom-search");
  ve.registerBuiltins(registry);
  assert.equal(await registry.run("search", { pattern: "x" }), "custom-search");
});
