# Entry & Process Model (`ve` Process & Modules)

Vein can be embedded as a library in an existing application, or run directly as a modular host process (`ve`). Both share the same lifecycle engine (`ve::entry`) and module system (`ve::Module`).

---

## The `ve` Main Process

The [standalone launcher](../cpp/program/main.cpp) calls [`ve::entry::exec`](../cpp/src/entry.cpp). Applications linked to `Vein::ve` can use the same entry point to get the full CLI, configuration handling, terminal modes and module lifecycle.

```cpp
#include <ve/entry.h>

int main(int argc, char** argv)
{
    return ve::entry::exec(argc, argv);
}
```

### Operating Modes & CLI

```sh
ve                              # Load ./ve.json when present
ve -c my_app.json               # --config FILE
ve -p my_plugin.dll -p other.so  # --plugin PATH, repeatable
ve -v                           # --verbose
ve -t                           # --terminal, local stdio
ve -r localhost                 # --remote HOST, use configured port (default 10000)
ve --remote=127.0.0.1:10000     # Explicit port, use [::1]:10000 for IPv6
ve -h                           # --help
ve -vc my_app.json -- app-arg   # Stop option parsing at --
```

`entry::exec(argc, argv)` and hosts calling `entry::setup(argc, argv)` use the same parser. It handles `--config`, `--plugin`, `--verbose` and `--help`. Use explicit flags for configuration files and plugins. A missing file argument or an unexpected positional argument before `--` stops startup with status 2. `--help` shows the options of modules registered before setup and exits with status 0.

`setup()` keeps other options under `/ve/entry/options` for modules to read during initialization. For example, `-r localhost` sets `options/r` to the string `localhost` and `--terminal` sets `options/terminal` to `true`. Repeated options retain their order. The owning module interprets aliases and validates values. Options with no active owner have no effect. Use `--` to pass the rest of the command line through untouched. `entry::args()` preserves the original argument vector.

### Startup Configuration (`ve.json`)

A missing config file is not an error — every setting has a built-in default (see [cpp/program/ve_full.json](../cpp/program/ve_full.json) for the complete reference). Precedence is **built-in defaults < config file < caller options (CLI)**.

Top-level keys:

| Key | Purpose |
| --- | --- |
| `app` | Application name used for log prefix and fallback log directory |
| `log` | Logger snapshot (`level`, `dir`, `async`, `queue_size`, `worker_threads`, `overflow_policy`, `flush_interval_seconds`, `flush_level`, `console`, `file`) — applied in `setup()` so startup logs honor it |
| `version` | Minimum entry config schema version required (`setup()` refuses if higher than `VE_ENTRY_VERSION`) |
| `whitelist` | A nonempty list selects module branches and their registered ancestors. An empty list allows all branches. |
| `blacklist` | Takes precedence over `whitelist`. Module keys to skip (`"a.b"` also skips every descendant `"a.b.*"`) |
| `plugins` | Dynamic libraries `[{ path?, name?, enabled?, min_api? }, ...]` loaded at the start of `init()` (`name` resolves platform library names automatically) |
| `modules` | Per-module configuration subtrees copied onto the live global node tree (`/ve/entry/modules/a/b` -> `/a/b`) |

During `setup()`, config lands exclusively in the `/ve/entry` staging area. Once `init()` completes and all modules reach `READY`, `/ve/entry` is erased so the live tree contains only active module state.

### Built-In Runtime Modules

Module keys map directly to paths. Write settings under `modules/ve/service/node` to configure the `ve.service.node` module. Its live branch is `/ve/service/node`.

| Module | Responsibility |
| --- | --- |
| `ve.core` | Registers `search`, `save` and `load`. The `config` branch holds crash rescue, plugin policy and `file_io/data_root`. Set `config/plugin/fixed` to `false` to register `plugin` in `init()`. The command binds to the host main loop in `prepare()` after all modules have initialized. |
| `ve.service` | Applies the service template, starts the shared network I/O pool on first use and drains listeners at shutdown. |
| `ve.service.node` | Exposes Data, Asset and Command operations. Named listeners live under `server` and outbound connections under `client`. |
| `ve.service.hosting` | Hosts static files and reverse proxies under `server/http`. Set `server/http/enable` to `true` to listen on port 12400 by default. |
| `ve.service.terminal` | Runs the console and REPL listeners. Set `terminal/enable` to `false` to disable both. |

### Default and custom services

The C++ host embeds the service template from [ve_full.json](../cpp/program/ve_full.json) at build time. The startup file can supply its own template at `modules/ve/service/default`. `ServiceModule::init()` reads `customize` and loads the template when needed. Each selected module can apply its own options during `init()`.

- Omit `customize` or set it to `false` to use the template. Settings directly under `service/node`, `service/hosting` and `service/terminal` take precedence. For example, set `service/node/server/http/config/port` to change just the HTTP port.
- Set `customize` to `true` to use only the services you specify directly under `service`. With no service branches, this starts no listeners.

After all modules finish `init()`, `ServiceModule::prepare()` fills in missing settings on the selected service branches. The parent removes `default` in both modes. Node, Hosting and Terminal read the resolved settings and open their listeners in `ready()`.

| Default listener | Transport and format | Port |
| --- | --- | --- |
| `terminal/server/repl` | Interactive REPL over TCP | 10000 |
| `terminal/server/ai` | Plain REPL over TCP | 10100 |
| `node/server/bin` | TCP with MessagePack | 11000 |
| `node/server/http` | HTTP with JSON | 12000 |
| `node/server/ws` | WebSocket with JSON | 12100 |
| `node/server/tcp` | TCP with JSON | 12200 |
| `node/server/udp` | UDP with JSON | 12300 |

The listeners bind to all IPv4 interfaces by default. Set an endpoint's `config/host` to `127.0.0.1` for local access. Static file hosting and the terminal client start disabled.

### Configuring node protocols

Each key in `modules/ve/service/node/server` names an independent listener. The C++ host reads `config/transport`, `config/schema` and `config/port` for each configured entry. Two entries can use the same transport and schema. This example names two TCP listeners `control` and `telemetry`. They share node operations and have independent ports and connection counts.

```json
{
  "modules": {
    "ve": {
      "service": {
        "customize": true,
        "node": {
          "server": {
            "control": { "config": { "transport": "tcp", "schema": "json", "port": 12200 } },
            "telemetry": { "config": { "transport": "tcp", "schema": "msgpack", "port": 11000 } }
          }
        }
      }
    }
  }
}
```

- `transport` accepts `http`, `ws`, `tcp` or `udp`. The [node protocol](command.md#remote-execution--services) supports `json`, `msgpack` and `bin` envelopes.
- `port` accepts 0 through 65535. Set 0 to request an OS-assigned port. For the example above, read `/ve/service/node/server/control/runtime/port` to obtain the bound port. `config/port` keeps the requested value.
- Each named entry starts automatically. To run a subset of the default listeners, set `service/customize` to `true` and list only the desired endpoints. Invalid settings are reported under the endpoint's `runtime/last_error`.
- The C++ host can also connect a named client to a MessagePack TCP listener. Supply `client/<name>/config/{transport,schema,host,port}`. Use `ve::service::binTcpClient(name)` while the module is running. Independently constructed `BinTcpClient` objects manage their own connections.
- JavaScript and Python store RPC links under `/ve/service/node/client/<linkKey>`. Their HTTP and WebSocket adapters share one port and report status under `/ve/service/node/server/{http,ws}/runtime`.

### Enabling a terminal

`TerminalModule::init()` applies `-t` or `-r HOST[:PORT]` to its own client settings. Either option enables the terminal and overrides the configured mode. A host without a port keeps the configured port. Missing hosts, invalid ports and conflicting terminal options request exit code 2. If `ve.service.terminal` is absent or excluded, these options have no effect.

To run only a local console from JSON, select the core and terminal modules.

```json
{
  "whitelist": ["ve.core", "ve.service.terminal"],
  "modules": {
    "ve": {
      "service": {
        "customize": true,
        "terminal": { "client": { "mode": "stdio" } }
      }
    }
  }
}
```

- Under `/ve/service/terminal`, `client/mode` selects local input (`stdio`), a remote console (`tcp`) or no console (empty). The TCP client reads `client/config/{host,port,connect_timeout_ms}` and publishes status under `client/runtime`.
- When the terminal client uses TCP, `ServiceModule::prepare()` skips `default/node/server` and `default/terminal/server`. This applies to both JSON and `-r`. Explicit listeners under `service/node/server` or `service/terminal/server` still start. A custom node listener needs its own `transport`, `schema` and `port`. The selected modules stay loaded.
- `-t` adds a local console to the configured services. To disable an inbound session type, set `server/repl/enable` or `server/ai/enable` to `false` under `terminal`. Each session has its own history and current directory.

The client reads input on a worker thread. Main-loop commands and timers continue to run on `loop::main()`. When the console exits, it requests process shutdown. A host can also call `entry::requestQuit(code)` while input is pending.

### Migrating configuration

Group endpoints under `modules/ve/service/<service>` and then select `server` or `client`. Move static file mounts to `hosting/server/http/config/mounts`. Remove disabled node entries when migrating because the node service ignores `enable`. Migrate the former binary TCP listener to a node listener with `transport` set to `tcp` and `schema` set to `msgpack`. File-access commands (`save`, `load`, REPL `schema -f`, and `asset mount`) all enforce `modules/ve/core/config/file_io/data_root` when configured. See the [reference configuration](../cpp/program/ve_full.json).

---

## Designing Modules (`ve::Module`)

A **Module** is the unit of composition in a Vein process. Register a module statically with `VE_REGISTER_MODULE(key, Class)` (or `VE_REGISTER_PRIORITY_MODULE(key, Class, priority[, ver])`) — either linked directly into the binary or shipped in a shared-library plugin.

### 1. Hierarchy & Ownership

- A module key `"app.robot.arm"` maps directly to `/app/robot/arm` in the global `Data` tree (`data()` returns that node).
- Its configuration subtree under `modules/app/robot/arm` in `ve.json` is copied onto `/app/robot/arm` **before** the module constructor runs, so `data("config/...")` is immediately readable in the constructor.
- Design modules as a clean tree of responsibility:
  - Parent modules own shared domain infrastructure (hardware bus, session state, shared loops).
  - Child modules own focused features or adapters beneath their parent's subtree.

### 2. Initialization Order & Priority

At startup, Vein selects callable nodes from `/ve/factory/module`. A namespace without a selected module is skipped, so its descendants belong to their nearest selected ancestor. Looking up a missing instance with `module::instance(key)` leaves the factory tree unchanged.

The default order is depth-first, parents before children. Siblings sort by ascending priority (default `100`). Equal priorities keep the order of the factory Data tree. A module's `depends` list can name other modules that must initialize first. Vein uses the default order to break ties among modules whose dependencies are ready.

### 3. Lifecycle Hook Responsibilities

| Phase | Order | What Belongs Here |
| --- | --- | --- |
| **Constructor** | Parents first | Read own `data()` config, allocate local resources (no cross-module lookups yet) |
| **`init()`** | Parents first | Apply module options, initialize owned `Data` subtrees, mount `Asset` shards, register `Command` handlers |
| **`prepare()`** | Parents first | Resolve peer modules (`module::instance<T>(key)`), connect cross-module signals |
| **`ready()`** | Children first | Read final settings, start servers, timers and background loops, subscribe to live traffic |
| **`deinit()`** | Children first | Stop servers/timers, disconnect external signals, drain async work |
| **Destructor** | Children first | Release owned memory and handles |

### 4. Module Selection & Dynamic Plugins

All registered modules participate in the lifecycle unless excluded by `whitelist` or `blacklist`. A service module can run without any endpoints. Setting `enable` to `false` on `hosting` or `terminal` keeps its listeners and clients stopped. The node service starts the listeners and clients listed in its resolved configuration.

Startup loads the libraries listed in `plugins` before selecting modules. Repeated `--plugin` arguments append to the file's list in order. Module filters control which registered modules are instantiated. They do not prevent library loading.

#### API versions

`VE_REGISTER_VERSION(robot.driver, 7)` and a module registration with the same key and a positive version write one integer at `/ve/factory/version/robot/driver`. The most recent registration determines the module constructor and priority. Omitting the version leaves the shared version unchanged. Calling `version::reg` explicitly replaces the integer. `Factory::keys()` enumerates callable entries only.

`version::number(key)` reads the current integer and returns zero for missing or non-integer values. `version::check(key, minimum)` compares that value with the minimum. For a plugin specified by path alone, the check uses the library name without the directory, optional `lib` prefix or shared library suffix. An explicit `name` selects the version key. A failed check logs an error and leaves the plugin loaded. `plugin::Info::api_version` records the version at load time.

### 5. Embedding Inside a Host Process

A host can install its event loop between setup and initialization.

```cpp
if (ve::entry::setup(argc, argv)) {
    ve::loop::setMain(&hostLoop);
    ve::entry::init();
    int code = ve::entry::run();
    ve::entry::deinit();
    return code;
}
```

`ve::entry::requestQuit(exit_code)` unblocks `run()` from any thread, after which the caller runs `deinit()` on the entry thread.
