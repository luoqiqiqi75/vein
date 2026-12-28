import test from "node:test";
import assert from "node:assert/strict";
import React from "react";
import { act, create } from "react-test-renderer";
import { data, d, batch } from "../dist/index.js";
import { useData, useChildren, useWatch } from "../dist/react.js";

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
