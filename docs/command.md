# Command (Commands, Results & Pipelines)

**Command** is Vein's unified invocation and RPC abstraction across C++, Python, and JavaScript. Commands are live nodes inside the `Data` tree, making registration, introspection, schema discovery, local calls, and remote calls share a single model.

---

## Registry & Discovery (`/ve/factory/{name}` + `asset:/ve/factory/{name}`)

- Every command is registered under a dot-separated key (e.g. `robot.arm.move`), projected onto the global `Data` tree at `/ve/factory/cmd/robot/arm/move` (`.` -> `/`) holding only the live `Var::CALLABLE` and optional target `Loop*`.
- Command **instructions are immutable** and live in the mirrored read-only `Asset` namespace `asset:/ve/factory/{name}` (`Factory::mount(pack)` / `Factory::mount("plugin", pack)`), never mutating `/ve/factory/{name}`:
  - `<key>/instruction/description` — one-line summary
  - `<key>/instruction/usage` — optional CLI usage line (otherwise synthesized from `input_schema`)
  - `<key>/instruction/input_schema` / `output_schema` — JSON Schema (local `$ref` such as `#/definitions/...` resolves strictly against the enclosing `Asset` shard root, isolating plugins from one another)
  - Because registration (`Data`) and documentation (`Asset`) are separated, registering callables and mounting JSON instruction shards work in any order without clobbering `Var::CALLABLE`.
- HTTP (`/cmd`, `/a/ve/factory/...`), WebSocket, TCP/UDP, Terminal REPL (`help`, `asset`), and remote `NodeClient` peers discover commands uniformly via `command::withInstruction` / `op::describe` without a separate IDL or code generator.

---

## Result & Error Codes

All three languages share the same `Result` code convention:

| Code Range | Meaning | Standard Constants |
| --- | --- | --- |
| `== 0` | Success | `Result::SUCCESS (0)` |
| `< 0` | Error | `FAILED (-1)`, `ERR_INVALID (-2)`, `ERR_NOT_FOUND (-3)`, `ERR_UNSUPPORTED (-4)` |
| `> 0` | Accepted (async) | `Result::ACCEPTED (1)` |

- **Python & JavaScript**: `Result(code, message, data)` carries the return value directly in `data`. Exceptions thrown inside local command handlers are caught by `CommandRegistry` and converted to `Result.fail(msg)` so failures never break the protocol boundary.
- **C++**: `Result(code, message)` is a lightweight value type; structured output is written to the caller-supplied `Data* out` node (zero copy when chaining commands in a `Pipeline`).
  - `operator+` / `operator+=` is available as an explicit helper to combine multiple results into one (`-1 + -2` packs as `-((1 << 16) + 2)` with comma-joined messages, saturating safely on overflow; combining with `0` preserves the single non-zero code).

---

## Local Execution Models

### C++ (`ve/core/command.h`, `ve/core/pipeline.h`, `ve/core/factory.h`)

- **`Proc`**: `std::function<Result(Data* ctx, Data* in, Data* out)>`.
- **Automatic callable adaptation**: `command::reg("math.add", [](int a, int b) { return a + b; })` inspects any lambda or function via `basic::FnTraits` (`convert::parse(F, Proc&)`) — `Result(Data*, Data*, Data*)`, `Result(Data*, Data*)`, `Result(Data*)`, and `Result()` pass directly; plain typed callables unpack positional args from `in` (`VarS`) and write non-`void`/`Result` returns onto `out`.
- **`Command`**: Lightweight handle over a registered factory entry with `contextData()`, `inputData()`, `outputData()`, optional target `Loop*`, synchronous `run()`, and callback-based `call(cb, cb_loop)`.
- **`Pipeline`**: Copyable handle over a shared execution graph of `Command` / `Proc` steps. Steps share `contextData()` and pass `Data*` nodes without copying; executes via `async()` or `sync(cur_loop)` (pumping the caller's loop if bound to the same thread) and stops cleanly on error or `cancel()`.

### Python & JavaScript (`py/ve/command.py`, `js/src/command.ts`)

- Register ordinary sync/async functions (`@ve.cmd.reg("job.compute")` in Python, `ve.cmd.reg("job.compute", fn)` in JS), or pass `raw=True` to receive `(ctx, in_d, out_d)` `Data` nodes directly.
- Python infers `input_schema` automatically from type annotations and default values.
- `cmd.batch(items)` runs a sequence of commands and returns `List[Result]` / `Result[]`.

---

## Remote Execution & Services

The service layer exposes both Node operations and registered commands uniformly across transports:

| Transport | C++ Service (`ve/service/`) | Notes |
| --- | --- | --- |
| HTTP | `NodeHttpServer` (`node_service.h`) | Routes `/d`, `/a`, `/cmd` (and `/data`, `/asset`, `/command`) |
| WebSocket | `NodeWsServer` (`node_service.h`) | Envelope v2.2 request/reply + `data.changed` push subscriptions |
| TCP / UDP | `NodeTcpServer`, `NodeUdpServer` (`node_service.h`) | Framed JSON envelopes |
| Binary TCP | `BinTcpServer`, `BinTcpClient` (`bin_service.h`) | `[flag:1][len:4 LE][bin::writeVar]` IPC frames |
| Terminal REPL | `TerminalReplServer`, `TerminalStdioClient`, `TerminalTcpClient` (`terminal_service.h`) | Interactive shell (`ls`, `cd`, `get`, `set`, `run`, ...) over stdio or TCP |

Remote clients choose between two layers:
- **`veservice`** (lightweight protocol client in JS/Python): stateless request/reply, throws native language errors on `code != 0`.
- **`ve.rpc` / `NodeClient`**: mirrors remote commands into local `CommandRegistry`, syncs subscribed `Data` subtrees, mounts remote `Asset` shards, and returns `Result` objects without throwing.
