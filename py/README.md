# Vein for Python

Install from the repository with `python -m pip install "./py[ws]"`. The wheel includes both `veservice` and `ve`. Python 3.10+ is required. HTTP, TCP JSON and MessagePack work with the standard library. The `ws` extra provides WebSockets and the `server` extra adds FastAPI and Uvicorn.

## Run the examples

See [the examples guide](../examples/README.md) for local Python, ordinary values, RPC and cross-language services. [server.py](../examples/server.py) starts a standalone service. [fastapi_app.py](../examples/fastapi_app.py) uses `from ve.transport.fastapi import attach_to` to expose the same operations inside a FastAPI application.

## Use your own application state

```python
import veservice

async def read(url):
    async with veservice.AsyncVeClient(url) as client:
        snapshot = await client.pull("system")
        result = await client.command("job.compute", {"x": 21})
        return snapshot, result
```

Use `veservice.VeClient` for blocking calls or `await veservice.connect(url)` for a connected async client. Close either client after use. Blocking subscription callbacks run on the client's worker thread. Dispatch further blocking calls to the application thread.

- `get` and `set` read and write a node value. Use `pull` and `push` for a subtree.
- `subscribe(path, callback)` passes a path and plain data. Call the returned function to unsubscribe. Await it in async code.
- `command(name, params)` returns the command's data. `send(envelope)` returns the complete reply. Use `op(name, **params)` for other operations.
- Use `http://` or `https://` for POST /ve. Subscriptions need `ws://`, `wss://`, `tcp://` (JSON) or `msgpack://` (binary TCP).

## Use a local Data tree

```python
import ve

async def mirror(url):
    client = await ve.rpc.connect(url)
    try:
        await client.pull("system")
        result = await ve.rpc.run("job.compute", {"x": 21})
        return ve.d("system/status").get(), result
    finally:
        await ve.rpc.unmount()
```

`ve.connect` is a shortcut for `ve.rpc.connect`. The RPC layer uses one `veservice.AsyncVeClient` and returns a `ve.NodeClient`. Use `client.call` to target a specific server, `ve.rpc.run` for the connected client (or `mount=...` for a named mount), and `ve.cmd.run` for local commands. All return the command's value directly and raise `ve.VeError` (`.code`, `.data`) on protocol errors.

`await ve.rpc.mount("remote", url)` maps remote data under `remote/`. A root pull preserves local `ve/` metadata. `push` accepts a Data node or plain data. Asset transfer uses HTTP. Pass `http_url=` when it has a different endpoint.
