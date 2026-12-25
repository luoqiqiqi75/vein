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
