import test from "node:test";
import assert from "node:assert/strict";
import React from "react";
import { act, create } from "react-test-renderer";
import { Asset, asset, batch, cmd, d, data } from "../dist/index.js";
import { useAsset, useChildren, useCommands, useData, useWatch } from "../dist/react.js";

test("React reads do not create nodes, coalesce via microtasks, and follow removal/recreation", async () => {
  const root = data.reset();
  const renders = [];
  function View({path}) {
    const value = useData(path, "missing");
    const children = useChildren(path);
    useWatch(path);
    renders.push({value, children});
    return null;
  }
  const view = path => React.createElement(View, {path});
  let renderer;
  await act(async () => { renderer = create(view("device/item")); });
  assert.equal(root.find("device"), null);
  assert.equal(renders.at(-1).value, "missing");
  await act(async () => { d("device"); });
  await act(async () => { d("device/item").set(0); });
  assert.equal(renders.at(-1).value, 0);
  await act(async () => { d("device/item/leaf").set(42); });
  assert.equal(renders.at(-1).children.length, 1);
  const count = renders.length;
  await act(async () => { d("unrelated").set(1); });
  assert.equal(renders.length, count);

  await act(async () => renderer.update(view(null)));
  const empty = renders.at(-1).children;
  assert.deepEqual(empty, []);
  await act(async () => renderer.update(view(null)));
  assert.equal(renders.at(-1).children, empty);
  await act(async () => renderer.update(view("device/item")));
  await act(async () => { root.erase("device"); });
  assert.equal(renders.at(-1).value, "missing");
  await act(async () => batch(() => d("device/item").set(false)));
  assert.equal(renders.at(-1).value, false);
  await act(async () => renderer.unmount());
});

test("useData coalesces multiple synchronous writes into a single microtask re-render", async () => {
  data.reset();
  d("counter").set(0);
  const seen = [];
  function Counter() {
    const v = useData("counter");
    seen.push(v);
    return null;
  }
  let renderer;
  await act(async () => { renderer = create(React.createElement(Counter)); });
  assert.deepEqual(seen, [0]);

  await act(async () => {
    d("counter").set(1);
    d("counter").set(2);
    d("counter").set(3);
    d("counter").set(4);
    d("counter").set(5);
  });
  assert.deepEqual(seen, [0, 5]);
  await act(async () => renderer.unmount());
});

test("useChildren catches render-to-subscribe drift and useWatch tracks batch inserts", async () => {
  data.reset();
  const list = d("items");
  list.append("first").set(1);

  let injected = false;
  const snapshots = [];
  function ListView() {
    const items = useChildren("items");
    snapshots.push(items.map(e => e.key));
    if (!injected) {
      injected = true;
      // Simulate a mutation occurring after snapshot read, before effect subscribe runs
      list.append("second").set(2);
    }
    return null;
  }

  let renderer;
  await act(async () => { renderer = create(React.createElement(ListView)); });
  assert.deepEqual(snapshots.at(-1), ["first", "second"]);
  await act(async () => renderer.unmount());

  // useWatch with depth=2 must watch all children of a batch insert, not just the first
  const revs = [];
  function Watcher() {
    revs.push(useWatch("items", 2));
    return null;
  }
  await act(async () => { renderer = create(React.createElement(Watcher)); });
  const before = revs.at(-1);
  const b1 = new (list.constructor)("b1", 10);
  const b2 = new (list.constructor)("b2", 20);
  await act(async () => { list.insert([b1, b2]); });
  const afterInsert = revs.at(-1);
  assert.ok(afterInsert > before);
  await act(async () => { b2.set(21); });
  assert.ok(revs.at(-1) > afterInsert);
  await act(async () => renderer.unmount());
});

test("useWatch cleans up watch flags on unmount, ref-counts overlapping hooks, and preserves user watches", async () => {
  data.reset();
  const list = d("items");
  const child = list.append("first").set(1);
  const pre = d("user_owned").set(0);
  pre.watch(true);

  function WatchView({ path, depth = 0 }) {
    useWatch(path, depth);
    return null;
  }

  let r1;
  let r2;
  await act(async () => { r1 = create(React.createElement(WatchView, { path: "items", depth: 2 })); });
  assert.equal(list.isWatching(), true);
  assert.equal(child.isWatching(), true);

  // Dynamically inserted child is watched, and detaching it releases its watch immediately
  const dyn = new (list.constructor)("dyn", 10);
  await act(async () => { list.insert(dyn); });
  assert.equal(dyn.isWatching(), true);
  await act(async () => { list.take(dyn); });
  assert.equal(dyn.isWatching(), false);

  // Overlapping watcher keeps watch active until all hooks unmount
  await act(async () => { r2 = create(React.createElement(WatchView, { path: "items", depth: 2 })); });
  await act(async () => r1.unmount());
  assert.equal(list.isWatching(), true);
  assert.equal(child.isWatching(), true);

  await act(async () => r2.unmount());
  assert.equal(list.isWatching(), false);
  assert.equal(child.isWatching(), false);

  // User-owned watch(true) set prior to useWatch stays true after unmount
  let r3;
  await act(async () => { r3 = create(React.createElement(WatchView, { path: "user_owned", depth: 0 })); });
  assert.equal(pre.isWatching(), true);
  await act(async () => r3.unmount());
  assert.equal(pre.isWatching(), true);
});

test("useCommands observes ve/factory/cmd directly and useAsset reads immutable shards without shadow buses", async () => {
  data.reset();
  asset.unmountAll();
  cmd.clear();

  assert.equal("onChange" in cmd, false);
  assert.equal("onChange" in asset, false);

  const lists = [];
  function CmdView({ prefix = "" }) {
    const list = useCommands(prefix);
    lists.push(list.map(m => `${m.name}:${m.description}`));
    return null;
  }

  let renderer;
  await act(async () => { renderer = create(React.createElement(CmdView)); });
  assert.equal(d("ve/factory/cmd", false), null);
  assert.deepEqual(lists.at(-1), []);

  await act(async () => { cmd.reg("demo.ping", () => "pong", "Ping"); });
  assert.deepEqual(lists.at(-1), ["demo.ping:Ping"]);

  // Direct Data tree mutation under ve/factory/cmd updates useCommands without any shadow bus
  await act(async () => { d("ve/factory/cmd/demo/ping/_instruction/description").set("Live edited"); });
  assert.deepEqual(lists.at(-1), ["demo.ping:Live edited"]);

  await act(async () => { cmd.unreg("demo.ping"); });
  assert.deepEqual(lists.at(-1), []);

  await act(async () => { cmd.reg("demo.keep", () => 1, "Keep"); });
  assert.deepEqual(lists.at(-1), ["demo.keep:Keep"]);
  const cmdNode = d("ve/factory/cmd", false);
  assert.equal(cmdNode.isWatching(), true);

  await act(async () => { cmd.clear(); });
  assert.deepEqual(lists.at(-1), []);

  await act(async () => { cmd.reg("demo.after", () => 2, "After"); });
  const cmdNode2 = d("ve/factory/cmd", false);
  assert.equal(cmdNode2.isWatching(), true);
  await act(async () => renderer.unmount());
  assert.equal(cmdNode2.isWatching(), false);

  // useAsset pure read-only lookup
  asset.mount("cfg", Asset.fromNative({ mode: "auto" }));
  let assetVal;
  function AssetView({ path }) {
    assetVal = useAsset(path, "fallback");
    return null;
  }
  await act(async () => { renderer = create(React.createElement(AssetView, { path: "cfg/mode" })); });
  assert.equal(assetVal, "auto");
  await act(async () => { renderer.update(React.createElement(AssetView, { path: "cfg/missing" })); });
  assert.equal(assetVal, "fallback");
  await act(async () => renderer.unmount());
  asset.unmountAll();
});
