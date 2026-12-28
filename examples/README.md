# Vein examples

Run the commands below from the repository root. Start with a local example to use Data, Command and Asset in one process. Then start one server and use any of the clients against it.

| Runtime | Local VE | Plain values with `veservice` | Local mirror with `ve.rpc` | Serve VE |
| --- | --- | --- | --- | --- |
| Python | [local.py](local.py) | [service_client.py](service_client.py) | [client.py](client.py) | [server.py](server.py) · [FastAPI app](fastapi_app.py) |
| Node.js | [local.mjs](local.mjs) | [service_client.mjs](service_client.mjs) | [client.mjs](client.mjs) | [server.mjs](server.mjs) |
| Browser | [index.html](browser/index.html) | [veservice.html](browser/veservice.html) | [rpc.html](browser/rpc.html) | — |
| C++17 | [local.cpp](local.cpp) | — | — | [server.cpp](server.cpp) |

The plain clients use native values and callbacks. The RPC clients discover commands, synchronize `system/tick` with a local Data node and call `ve.cmd.run`. The command-line RPC clients also fetch a binary Asset over HTTP. The C++ runtime exposes the server protocol and adds a local Pipeline and callable Var example. [data_semantics.py](data_semantics.py) shows when `set` and `update` notify listeners, how `copy` handles missing children, and how to address repeated names.

## Run locally

Choose the language you want to try. No service is required.

### Python

```sh
python -m pip install "./py[server]"
python examples/local.py
```

The base package `./py` suffices for local use. The `ws` extra enables WebSocket clients. The `server` extra includes both the client and FastAPI dependencies.

### Node.js

```sh
npm ci --prefix js
npm run build --prefix js
node examples/local.mjs
```

Use Node.js 22.4+ for the client examples. The same build supplies the browser modules.

### C++17

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DVE_BUILD_EXAMPLES=ON
cmake --build build --config Release --target ve_example_local ve_example_server
./build/bin/ve_example_local
```

With a multi-configuration generator, look under `build/bin/Release/`. On Windows, use the corresponding `.exe` files.

Each local example computes twice 21, prints the change from 0 to 42 and reads the six degrees of freedom of `catalog/models/arm6`.

## Connect two processes

In one terminal, run **one** of these commands.

| Server | Command | HTTP port | WebSocket port |
| --- | --- | --- | --- |
| Python | `python examples/server.py` | 12199 | 12199 |
| Node.js | `node examples/server.mjs` | 12199 | 12199 |
| C++ | `./build/bin/ve_example_server` | 12199 | 12198 |
| Existing FastAPI app | `python -m uvicorn examples.fastapi_app:app --host 127.0.0.1 --port 12199` | 12199 | 12199 |

All examples bind to loopback. The FastAPI example adds `/ve` and `/ws` to an application with its own [dashboard route](http://127.0.0.1:12199/dashboard). Refresh that route after a client advances the counter.

In a second terminal, try either language. Each client calls `system.advance` once. The server owns the counter, so its value carries over from one client to the next.

```sh
python examples/service_client.py
node examples/service_client.mjs
python examples/client.py
node examples/client.mjs
```

For C++, pass the WebSocket URL as the first argument. All four clients use the second argument for the HTTP base URL, which defaults to `http://127.0.0.1:12199`.

```sh
python examples/service_client.py ws://127.0.0.1:12198/ws
node examples/client.mjs ws://127.0.0.1:12198/ws http://127.0.0.1:12199
```

## Inspect commands and replies

[client.py](client.py) and [client.mjs](client.mjs) read the schema for `job.compute`, submit `[21]`, print the acceptance and wait up to five seconds for `42`. They also send an invalid `x` and print the error code and field. A timeout stops the wait. The server may still complete the command.

The C++ server links [JobModule](plugin/job.cpp) directly. It mounts [job.json](plugin/res/job.json) under `job` so `describe` resolves the local reference in the input schema. To build the same module as a standalone plugin against an installed SDK, run the following commands.

```sh
cmake -S examples/plugin -B build/job -DCMAKE_PREFIX_PATH=/path/to/vein/install
cmake --build build/job --config Release
```

Pass the generated module path to the installed `ve` executable or add it to the [plugins configuration](../docs/entry.md). The example server already contains this module.

## Binary TCP with Python's standard library

Start `ve_example_server --bin` to enable an additional loopback listener on port 11000. Set `PYTHONPATH` to the repository's `py` directory or the installed `lib/python` directory when built with `VE_INSTALL_PYTHON_CLIENT=ON`. Run `python -B -S examples/bin_client.py`. The [client](bin_client.py) reads status, calls a command and inspects a structured error.

## Two endpoints and reconnection

Run `python examples/server.py` and `node examples/server.mjs 12201` in separate terminals. Run `node examples/endpoints.mjs --watch` in a third terminal. The [example](endpoints.mjs) calls the same command on each connection through a separate registry. Restart one server to see its state change and its tick subscription recover. Press Ctrl+C to exit.

While connected, change `config/url` under `link.data()` to switch endpoints. The `httpUrl` (JS) or `http_url` (Python) getter follows the new URL. Set `config/http_url` to pin a separate HTTP address, or clear it to resume automatic derivation.

## Try the browser clients together

After building the JS package, serve the repository on loopback from a separate terminal.

```sh
python -m http.server 8000 --bind 127.0.0.1
```

1. Open [Local](http://127.0.0.1:8000/examples/browser/). Its counter belongs to the current tab.
2. Start a server and open [veservice](http://127.0.0.1:8000/examples/browser/veservice.html) and [ve.rpc](http://127.0.0.1:8000/examples/browser/rpc.html) in two tabs. Select **C++** on both pages if needed.
3. Click **Advance +1** in either remote tab. Both counters update together. Run a command-line client to advance them again. The local counter stays unchanged.

The plain browser page uses the standalone [veservice.js](../js/veservice.js) and the `veServiceCallback` hook. This page alone works without the JS build.

## Larger trees

[large_tree.py](large_tree.py) serves 500 devices with ten fields apiece by default. Use `python examples/large_tree.py 12199 500` to try `bench.burst`, task commands and dynamic command registration. The [cross-language test](../js/test/e2e_py_js.test.mjs) demonstrates exact-path subscriptions to this dataset.
