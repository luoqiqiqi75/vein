# Vein for JavaScript

For the native runtime, ES module client, Node.js server or optional React hooks, run `npm ci` and `npm run build` in this directory.

## Browser script

Copy [veservice.js](veservice.js) into your web app. It needs no build step or other scripts.

```html
<script src="veservice.js"></script>
<script>
  async function readStatus() {
    const client = await veservice.connect("http://127.0.0.1:12199")
    try {
      return await client.get("system/status")
    } finally {
      client.close()
    }
  }
</script>
```

For automatic initialization, define the callback **before** loading the script. The callback receives the connected client once. The default URL is `ws://127.0.0.1:12100`.

```html
<script>
  window._ve_ws_url = "ws://127.0.0.1:12199/ws"
  window.veServiceCallback = async client => {
    console.log(await client.get("system/status"))
    client.close()
  }
</script>
<script src="veservice.js"></script>
```

Without a callback the script exposes `window.veservice` and waits for you to connect. With a callback it also exposes the connection as `window.veService`. The ES module always leaves connection setup to the caller. The browser file is the source of the standalone client. The package build produces an ES module and its TypeScript declarations from the same file. Edit [veservice.js](veservice.js) directly.

## Node.js server

Use the `@vein/core/node` entry in Node.js. It exports the same Data, Asset and Command APIs as `@vein/core` and adds `serve`. Install the optional peer `ws` alongside the package in a consuming application. This repository includes it in the development dependencies.

```js
import ve from "@vein/core/node"

ve.d("system/tick").set(0)
ve.cmd.reg("advance", ({ n }) => {
  ve.d("system/tick").set(n)
  return { tick: n }
})

const server = await ve.serve({ port: 12199 })
console.log(server.httpUrl, server.wsUrl)
process.once("SIGINT", () => server.close())
```

By default, HTTP listens on `127.0.0.1:12000` with WebSocket at `/ws`. Use `port: 0` for a free port and `await server.close()` to release the listener and subscriptions. The [example server](../examples/server.mjs) works with the [Python, Node.js and browser clients](../examples/README.md).

- Send operations, commands and batches to `POST /ve` or the WebSocket. Subscriptions need a WebSocket. An async WebSocket command sends acceptance and completion with the same request ID. HTTP returns acceptance only.
- Read data, assets or command metadata at `/d`, `/a` and `/cmd`. Use `/data`, `/asset` and `/command` to write data, transfer binary assets or invoke commands. Check `/health` for availability.
- Pass `rootGetter`, `registry` and `assets` to serve an isolated runtime. Only local commands are exposed. The server exposes read/write access without authentication. Keep the default loopback binding for local development. Browser requests from a different origin need an explicit entry such as `origins: ["http://localhost:5173"]`.
- [RPC](src/rpc.ts) imports the ES module built from [veservice.js](veservice.js) directly. The [Node adapter](src/transport/node.ts) delivers incoming messages to [SyncHub](src/sync.ts). Browser code can import `@vein/core` or `@vein/core/veservice` without installing `ws`.

## Plain values and callbacks

```js
import * as veservice from "@vein/core/veservice"

const client = await veservice.connect("ws://127.0.0.1:12199/ws")
try {
  const status = await client.get("system/status")
  const stop = await client.subscribe("system/tick", (path, value) => console.log(path, value))
  const answer = await client.command("job.compute", { x: 21 })
  console.log(status, answer.result)
  await client.command("system.advance")
  await stop()
} finally {
  client.close()
}
```

The standalone ES module `dist/veservice.js` has no runtime imports. Use it directly in a browser with `<script type="module">`. It never creates `window.ve`. HTTP(S) uses POST /ve. Use WebSocket for subscriptions. `client.send(envelope)` preserves the full response. `client.command` unwraps its data.

## Reactive state and remote commands

```js
import ve from "@vein/core"

const client = await ve.rpc.connect("ws://127.0.0.1:12199/ws")
try {
  await client.pull("system")
  await client.fetchAsset("catalog")
  const answer = await ve.rpc.run("job.compute", { x: 21 })
  console.log(ve.d("system/status").get(), ve.a("catalog/models/arm6/dof").get(), answer)
} finally {
  ve.rpc.unmount()
}
```

`ve.connect` is a shortcut for `ve.rpc.connect`. `ve.rpc.mount("remote", url)` places remote data under `remote/`. `get` reads a value, `pull` imports a snapshot and `subscribe` updates the same local nodes on each event. `push` accepts a Data node or a plain value. `client.call` targets that connection, `ve.rpc.run` targets the connected client (or `{ mount }` for a named mount), and `ve.cmd.run` executes local commands. All return the command's value directly and reject with `ve.VeError` (`.code`, `.data`) on protocol errors. Provide `httpUrl` if the HTTP asset endpoint uses a different port.

Use `@vein/core/react` with React 18+ for component subscriptions.
