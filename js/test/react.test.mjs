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
