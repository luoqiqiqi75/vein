import test from "node:test";
import assert from "node:assert/strict";

test("standalone client does not initialize the runtime or request command discovery", async () => {
  globalThis.window = {};
  try {
    const { connect } = await import("@vein/core/veservice");
    assert.equal("veservice" in globalThis, false);
    assert.equal("veService" in globalThis, false);
    const messages = [];
    let receive;
    const client = await connect("ws://test", {
      socketFactory: () => ({
        onOpen: (fn) => queueMicrotask(fn),
        onMessage: (fn) => { receive = fn; },
        onError() {}, onClose() {}, close() {},
        send(text) {
          const msg = JSON.parse(text);
          messages.push(msg);
          receive(JSON.stringify({id: msg.id, code: 0, data: msg.params}));
        },
      }),
    });
    assert.equal("ve" in window, false);
    assert.deepEqual(messages, []);
    const params = {id: 0, wait: false};
    assert.deepEqual(await client.command("echo", params), params);
    const events = [];
    const stop = await client.subscribe("state", (path, value) => events.push([path, value]));
    receive(JSON.stringify({event: "data.changed", path: "state", data: 0}));
    await stop();
    receive(JSON.stringify({event: "data.changed", path: "state", data: 1}));
    assert.deepEqual(events, [["state", 0]]);
    assert.equal("ve" in window, false);
    client.close();
  } finally {
    delete globalThis.window;
  }
});

test("standalone client supports error code/data, code>0 ACCEPTED, array params, per-request timeoutMs & AbortSignal", async () => {
  const { connect } = await import("@vein/core/veservice");
  let receive;
  const sent = [];
  const client = await connect("ws://test", {
    timeoutMs: 5000,
    socketFactory: () => ({
      onOpen: (fn) => queueMicrotask(fn),
      onMessage: (fn) => { receive = fn; },
      onError() {}, onClose() {}, close() {},
      send(text) {
        const msg = JSON.parse(text);
        sent.push(msg);
        if (msg.cmd === "move") {
          receive(JSON.stringify({id: msg.id, code: 0, data: msg.params}));
        } else if (msg.cmd === "accepted") {
          receive(JSON.stringify({id: msg.id, code: 1, data: {seq: 7}}));
        } else if (msg.cmd === "fail") {
          receive(JSON.stringify({id: msg.id, code: -103, message: "blocked", data: {axis: 2}}));
        } else if (msg.cmd === "slow") {
          setTimeout(() => receive(JSON.stringify({id: msg.id, code: 0, data: "ok"})), 80);
        }
      },
    }),
  });
  try {
    assert.deepEqual(await client.command("move", [1, 2, 3]), [1, 2, 3]);
    assert.deepEqual(await client.command("accepted"), {seq: 7});
    await assert.rejects(
      client.command("fail"),
      (err) => err instanceof Error && err.code === -103 && err.message === "blocked" && err.data.axis === 2,
    );
    // Short per-request timeout fails without mutating client.timeoutMs while concurrent long call succeeds
    const [shortRes, longRes] = await Promise.allSettled([
      client.command("slow", {}, {timeoutMs: 20}),
      client.command("slow", {}, {timeoutMs: 1000}),
    ]);
    assert.equal(shortRes.status, "rejected");
    assert.match(shortRes.reason.message, /timeout/i);
    assert.equal(longRes.status, "fulfilled");
    assert.equal(longRes.value, "ok");
    assert.equal(client.timeoutMs, 5000);
    // AbortSignal cancels a pending call without closing the client
    const ac = new AbortController();
    const pending = client.command("slow", {}, {signal: ac.signal});
    ac.abort(new Error("user cancelled"));
    await assert.rejects(pending, /user cancelled/);
    assert.deepEqual(await client.command("move", [9]), [9]);
  } finally {
    client.close();
  }
});
