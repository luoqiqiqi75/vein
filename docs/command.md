# Command (Commands, Results & Pipelines)

**Command** is Vein's unified invocation and RPC abstraction across C++, Python, and JavaScript. Commands are live nodes inside the `Data` tree, making registration, introspection, schema discovery, local calls, and remote calls share a single model.

---

## Registry & Discovery (`/ve/factory/{name}` + `asset:/ve/factory/{name}`)

All three runtimes discover local commands by walking the current factory `Data` tree. `keys()` follows depth-first tree order, so reordering a node changes the next listing. A callable node is a command and can also have subcommands. Clearing the value of `job` leaves `job.run` available. Repeated siblings use the same keys as other Data nodes, such as `job.run#0` and `job.run#1`. Removing one sibling can change the other's key.

Within one factory, the most recent registration at a given path determines the active handler. Registering the same path again updates the existing node in place and replaces its command instruction overrides without reporting a name conflict.

- **C++** registers a callable and optional target loop in `Data`. The key `robot.arm.move` maps to `/ve/factory/cmd/robot/arm/move`. Mount an immutable instruction shard in `Asset` with `Factory::mount(pack)` or `Factory::mount("plugin", pack)`. The [plugin example](../examples/plugin/job.cpp) mounts [job.json](../examples/plugin/res/job.json) under `job`.
  - `Factory::entry(key)` looks up a node without creating it. `has(key)` checks whether its current value is callable. `keys()` returns full callable keys using the default separator. Use `keys('/')` for slash-separated paths. Registration and Asset lookup share the same key-to-path conversion.
  - `factory::at("cmd")` and `factory::at("/cmd/")` return the same `Factory&`. Like `Command` and `Module`, a `Factory` borrows its node through `DataRef`. Keep global factory roots alive and erase individual entries to unregister them.
  - Different factories can define the same command name independently. The terminal searches `service/repl` before `cmd` and selects the longest matching command in the first factory with a match. Direct `command::create(key)` calls use `cmd`. Node requests use `service/op` for the `op` field and `cmd` for the `cmd` field.
  - Use `command::reg(factory, key, fn)` for a specific factory. The default overload registers in `cmd`. Node operations and terminal commands use separate factories, `service/op` and `service/repl`.
  - `command::instruction(factory, key, out)` loads the mounted instruction, resolves local schema references within its Asset shard, and applies the Data overrides. Help, description, usage and CLI binding read the same definition.
- **Python and JavaScript** store local handlers on `ve/factory/{name}/<path>` (default `ve/factory/cmd/<path>`, and `ve/factory/service/op/<op>` for `SyncHub` protocol operations). Registries over the same root and factory see the same entries. Replacing or erasing a node changes the next lookup and call. `get()` returns the function in process. Serialized values use `"<callable>"`, matching C++.
- All three servers expose `op: "commands"`, `op: "describe"` and HTTP `GET /cmd/<name>` for discovery. A C++ reader can use `command::withInstruction` to keep the Asset shard alive during a read.

---

## Command metadata

The following paths are relative to the command or group in its factory. A description on the group itself works even when only the subcommands have handlers. See the group and command instructions in [job.json](../examples/plugin/res/job.json).

| Tree | Path | Contents |
| --- | --- | --- |
| Asset | `instruction` | Static `description`, `usage`, optional CLI metadata (`short`), and pure JSON Schema `input_schema` / `output_schema` |
| Data | `_instruction` | Registration options, runtime overrides and metadata supplied by remote commands |
| Data | `_loop` | Optional C++ target loop for dispatch |

Keep `input_schema` and `output_schema` **strictly standard JSON Schema** (`type`, `properties`, `required`, `items`, `enum`, `$ref`, etc.) with no non-standard extension keywords, so `describe` and `GET /cmd/<name>` can be consumed directly by AI tool-calling, MCP hosts, and strict schema validators. CLI-only metadata lives at the outer `instruction` level alongside `description` and `usage`:

- `short`: optional object mapping single-letter POSIX short flags to property names in `input_schema/properties` (for example, `{"t": "tree", "l": "long"}`).
- Model multi-operation commands as subcommand nodes in the factory tree (for example, `asset`, `asset.ls`, `asset.mount`, `asset.unmount`, `asset.from`, `asset.to`) rather than generic `action` + `args` parameter bags, and keep Asset instruction nodes aligned 1-to-1 with real factory command paths (no synthetic category nodes).

Registering a command with an omitted or empty description adds no description override. To change the description dynamically, write `_instruction/description` on that node. Removing the override restores the Asset value. Code that accesses these Data fields directly should migrate from `instruction` and `loop` to `_instruction` and `_loop`. The Asset format and the command protocol retain their existing field names.

## Terminal help

| Input | Output |
| --- | --- |
| `help` | Top-level commands and groups in tree order |
| `help job` | Group description and immediate subcommands |
| `help job compute` or `help job.compute` | Command description, usage and parameters |
| `help job --json` | Topic metadata and the next level of entries, with `callable` and `group` flags |
| `help --json` | Full machine-readable inventory of registered commands |

Help and tab completion read the real factory tree one level at a time without synthetic categories. A group contains at least one callable command below it; a command with subcommands shows its own help followed by the next level. `TerminalSession::complete` always returns candidates for the current token being edited.

### Terminal CLI binding

CLI token parsing happens strictly at the interactive terminal boundary (`command::bind` / `command::bindJson`) and never inside `Command::run()` or network transports. `instruction` and `input_schema` are optional metadata for discovery and CLI binding—never mandatory runtime gates.

- **POSIX-style flags**: Supports `--name value`, `--name=value`, boolean flags (`--flag`), short flags (`-t`), bundled short flags (`-tl`, where a trailing non-boolean flag may take the next token), and `--` to end flag parsing. Negative numbers (`-1`, `-3.5`) are treated as values/positionals rather than flags. Short flags resolve through outer `instruction/short` with fallback to single-letter property names.
- **Positional binding**: Positional tokens bind in `input_schema/properties` declaration order, skipping `boolean` properties (flag-only). An `array` property consumes remaining positional tokens (and repeated flags append to it). Extra unconsumed positionals or missing `required` properties fail binding before command dispatch.
- **Structured JSON input**: For nested objects, arbitrary strings, or complex payloads, pass a JSON body directly after the command name (`<cmd> {...}`), which is bound via `command::bindJson`.
- **Background execution**: Prefix a command with `async ` or append a standalone trailing `&` (`<cmd> [args...] &`) to dispatch asynchronously on the command's target loop.

---

## Result & Error Codes

All three languages share the same wire status code convention:

| Code Range | Meaning | Standard Constants |
| --- | --- | --- |
| `== 0` | Success | `Result::SUCCESS (0)` |
| `< 0` | Error | `FAILED (-1)`, `ERR_INVALID (-2)`, `ERR_NOT_FOUND (-3)`, `ERR_UNSUPPORTED (-4)` |
| `> 0` | Accepted (async) | `Result::ACCEPTED (1)` |

- **Python & JavaScript**: commands and RPC calls return native values directly and signal failures with native exceptions. Use `ve.VeError(message, code, data)` (subclassing `Error` in JS and `RuntimeError` in Python) to carry a negative protocol `code` and optional structured `data`. `SyncHub` translates exceptions at the protocol boundary into `{ code, message, data? }` envelopes, and `NodeClient` raises `ve.VeError` on negative replies.
- **C++**: `ve::Result(code, message)` is an exception-free lightweight value type; structured output is written to the caller-supplied `Data* out` node (zero copy when chaining commands in a `Pipeline`).
  - `operator+` / `operator+=` is available as an explicit helper to combine multiple results into one (`-1 + -2` packs as `-((1 << 16) + 2)` with comma-joined messages, saturating safely on overflow; combining with `0` preserves the single non-zero code).

---

## Local Execution Models

### C++ (`ve/core/command.h`, `ve/core/pipeline.h`, `ve/core/factory.h`)

- **`Proc`**: `std::function<Result(Data* ctx, Data* in, Data* out)>`.
- **Automatic callable adaptation**: `command::reg("math.add", [](int a, int b) { return a + b; })` inspects any lambda or function via `basic::FnTraits` (`convert::parse(F, Proc&)`) — `Result(Data*, Data*, Data*)`, `Result(Data*, Data*)`, `Result(Data*)`, and `Result()` pass directly; plain typed callables unpack positional args from `in` (`VarS`) and write non-`void`/`Result` returns onto `out`.
- **`Command`**: Lightweight handle over a registered factory entry with `contextData()`, `inputData()`, `outputData()`, optional target `Loop*`, synchronous `run()`, and callback-based `call(cb, cb_loop)`.
- **`Pipeline`** runs an ordered queue of commands. Copies share the queue, context and result. `add(command)` keeps the command's input and output bindings. `add(factoryEntry, in, out)` defaults to the pipeline's input and output. All steps see the same `contextData()`.
  - `sync()` executes local steps directly. A step assigned to another loop has 30 seconds to start by default. `sync(caller, queueTimeoutMs)` changes this limit. An expired step is withdrawn. Once started, the step finishes before control returns because it may borrow the caller's data. The caller does not process unrelated events while waiting.
  - `async()` schedules the queue on the calling loop. A step bound to another loop returns control to the calling loop on completion. With no calling loop, unbound steps execute inline.
  - Both modes stop at the first non-success result. `cancel()` stops the queue after any in-flight step. `result()` reports the outcome and `errorData()` exposes the failed step's output until the next run. Keep externally supplied nodes alive through completion.
  - `onStarted` and `onFinished` are one-shot callbacks. The pipeline is idle when it emits `FINISHED`, so a completion callback can add steps and start the next run. Read the previous result before restarting. All observers share the same pipeline state.

### Python & JavaScript (`py/ve/command.py`, `js/src/command.ts`)

- Register ordinary sync/async functions (`@ve.cmd.reg("job.compute")` in Python, `ve.cmd.reg("job.compute", fn)` in JS), or pass `raw=True` to receive `(ctx, in_d, out_d)` `Data` nodes directly.
- Constructing a registry leaves its root untouched. `clear()` erases the entire `ve/factory/cmd` subtree, including built-ins. To use `search` locally, call `ve.registerBuiltins(registry)` in JavaScript or `ve.register_builtins(registry)` in Python. Omitting the argument selects `ve.cmd`. An existing local `search` takes priority.
- Node and FastAPI register built-ins when they set up the default service. A custom root gets its own registry. If you pass a registry or a Python `SyncHub`, the service uses its existing commands unchanged.
- Python infers `input_schema` automatically from type annotations and default values.
- `cmd.batch(items)` runs a sequence of commands and returns `List[Any]` / `unknown[]`.

---

## Remote Execution & Services

The [node service](../cpp/include/ve/service/node_service.h) dispatches the same operations and commands across [configured listeners](entry.md#configuring-node-protocols). Each listener selects a transport and an envelope schema.

| Transport | C++ service | Message boundaries |
| --- | --- | --- |
| HTTP | `NodeHttpServer` | `POST /ve` accepts one encoded envelope. Command routes use the configured encoding for parameters and replies. Data and asset routes retain their own representations. |
| WebSocket | `NodeWsServer` | One envelope per message. JSON uses text frames. MessagePack and `bin` use binary frames. |
| TCP | `NodeTcpServer` | JSON uses one line per envelope. Binary payloads use a one-byte flag followed by a four-byte little-endian payload length and the encoded value. |
| UDP | `NodeUdpServer` | One envelope per datagram. Subscriptions are unavailable. |

`json` selects `JsonS`, `msgpack` selects the node service's `MessagePackS` and `bin` selects `BinS`. TCP framing is independent of payload serialization. Use `BinTcpClient` from `node_service.h` or a `msgpack://` client for MessagePack over TCP.

The [terminal service](entry.md#enabling-a-terminal) uses its own session protocol. Select the console with `/ve/service/terminal/client/mode` and enable listeners under `/ve/service/terminal/server/{repl,ai}`. Use `command::reg` to add commands.

Remote clients choose between two layers:
- **`veservice`** (lightweight protocol client in JS/Python): stateless request/reply, throws native language errors on `code < 0`. Use `send` to inspect the complete envelope.
- **`ve.rpc` / `NodeClient`** syncs subscribed `Data` subtrees, mounts remote `Asset` shards, records discovered remote command summaries as plain data under `ve/service/node/client/<key>/runtime/commands`, and invokes remote commands via `link.call(name, params)` or `ve.rpc.run(name, params)`, returning the command's data directly and raising `ve.VeError` (`.code`, `.data`) on negative protocol replies (or transport/timeout errors).

`ve/factory/cmd` holds local commands only; `NodeClient` never registers remote callables into `ve/factory/` or into a mounted business subtree. Disconnecting clears `ve/service/node/client/<key>/runtime/commands`. A root pull or subscription keeps the local process root’s `ve/` subtree; a named mount mirrors the remote tree including its `ve/`.

### Request behavior

- `set` writes a scalar or array as the node value. An object is merged by key with `COPY_DEFAULT`. Use `push` to import an array as child nodes or to select copy flags. In particular, `push` with `remove: true` also removes unmatched children.
- Use an object for named command parameters or an array for positional arguments. Python expands the array as `fn(*args)`, JavaScript passes it to the handler as one array, and C++ exposes its elements as anonymous children of the input node. This applies to `POST /command/<name>` and to `params` inside a command envelope (no legacy `{"args": ...}` wrapper).
- Envelope replies are constructed from an explicit field whitelist (`id`, `code`, non-empty `message`, success `path`/`data`, error non-empty `data`)—servers never echo unrelated request fields or inject `"data": null` on errors.
- HTTP write/delete routes (`PUT`, `POST`, `DELETE` on `/data/...` and `/asset/...`) return an empty `200 OK` body without a misleading `Content-Type: application/json` header.
- A batch must be an array. Servers validate every operation and command name before execution or async acceptance. An empty batch returns `data: []`. Execution stops at the first failure and returns that step's error and optional data. Earlier writes remain in effect. In Python and JavaScript, `NodeClient.batch` returns the results array on success and raises an exception with `code` and `data` on a negative reply.
- WebSocket clients can wait for the final reply after `accepted: true`. HTTP returns only the acknowledgement for an async request. A timeout or lost connection can leave the outcome unknown. The Python HTTP client does not replay the POST.
- To call the same C++ `BinTcpClient` synchronously from a callback, pass a running worker loop to `callAsync(request, callback, timeoutMs, &worker)` or `onNotify(callback, &worker)`. The default callback runs on the I/O thread that handles replies and timeouts. On that thread, chain `callAsync`. A synchronous `call` logs a warning and returns `false` before sending.
