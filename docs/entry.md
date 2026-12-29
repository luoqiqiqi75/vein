# Entry & Process Model (`ve` Process & Modules)

Vein can be embedded as a library in an existing application, or run directly as a modular host process (`ve`). Both share the same lifecycle engine (`ve::entry`) and module system (`ve::Module`).

---

## The `ve` Main Process

The standalone executable ([cpp/program/main.cpp](../cpp/program/main.cpp)) is a thin launcher around `ve::entry::exec(argc, argv)`:

```cpp
#include <ve/entry.h>

int main(int argc, char** argv) {
    return ve::entry::exec(argc, argv);
}
```

Everything inside a running `ve` process — built-in core/server/client modules, application modules, and dynamically loaded plugins — mounts into the same global `Data` tree and coordinates through `ve::loop::main()` and `ve::loop::pool()`.

### Operating Modes & CLI

```sh
ve                              # Load ./ve.json if present; run default modules + configured services
ve my_app.json                  # Use a specific config file (or: ve -c my_app.json)
ve my_plugin.dll                # Append a dynamic plugin to load at startup (.dll / .so / .dylib)
ve -v                           # Verbose entry/module lifecycle logs
ve -t                           # Enable local stdio interactive REPL
ve -r [host:port]               # Remote terminal client mode (loads only ve.core + ve.client)
```

- `-t` and `-r` are mutually exclusive.
- Unrecognized flags are never rejected; every token stays in `/ve/entry/argv` (`ve::entry::args()`) so downstream applications can parse their own flags without pre-registering them with Vein.

### Startup Configuration (`ve.json`)

A missing config file is not an error — every setting has a built-in default (see [cpp/program/ve_full.json](../cpp/program/ve_full.json) for the complete reference). Precedence is **built-in defaults < config file < caller options (CLI)**.

Top-level keys:

| Key | Purpose |
| --- | --- |
| `app` | Application name used for log prefix and fallback log directory |
| `log` | Logger snapshot (`level`, `dir`, `async`, `queue_size`, `worker_threads`, `overflow_policy`, `flush_interval_seconds`, `flush_level`, `console`, `file`) — applied in `setup()` so startup logs honor it |
| `version` | Minimum entry config schema version required (`setup()` refuses if higher than `VE_ENTRY_VERSION`) |
| `blacklist` | Module keys to skip (`"a.b"` also skips every descendant `"a.b.*"`) |
| `plugins` | Dynamic libraries `[{ path?, name?, enabled?, min_api? }, ...]` loaded at the start of `init()` (`name` resolves platform library names automatically) |
| `modules` | Per-module configuration subtrees copied onto the live global node tree (`/ve/entry/modules/a/b` -> `/a/b`) |

During `setup()`, config lands exclusively in the `/ve/entry` staging area. Once `init()` completes and all modules reach `READY`, `/ve/entry` is erased so the live tree contains only active module state.

### Built-In Runtime Modules

- **`ve.core`**: Installs crash rescue (`ve/core/config/rescue/enabled`), core loop/runtime plumbing, and optional runtime plugin loading (`ve/core/config/plugin/fixed`, default `true`; set `false` to register the `plugin` command).
- **`ve.server`**: Built-in service suite configured under `modules/ve/server` (individual listeners toggle via `enable`, or disable the module via `blacklist`):
  - `node/{http,ws,tcp,udp}` (default ports `12000`–`12300`)
  - `bin/tcp` (default port `11000`)
  - `terminal/{repl,ai}` (default ports `10000` / `10100`)
  - `static` (static file hosting + HTTP reverse proxy, default port `12400`)
  - `file_io/data_root` (sandbox root for file save/load commands)
- **`ve.client`**: Local stdio (`-t`) and remote TCP (`-r`) terminal clients.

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
| **`init()`** | Parents first | Initialize owned `Data` subtrees, mount `Asset` shards, register `Command` handlers |
| **`prepare()`** | Parents first | Resolve peer modules (`module::instance<T>(key)`), connect cross-module signals |
| **`ready()`** | Children first | Start servers, timers, and background loops; subscribe to live traffic |
| **`deinit()`** | Children first | Stop servers/timers, disconnect external signals, drain async work |
| **Destructor** | Children first | Release owned memory and handles |

### 4. Opt-In Services & Dynamic Plugins

- Regular registered modules load by default unless listed in `blacklist`.
- Modules registered under `ve.service.*` are **opt-in**: they only instantiate when a matching subtree exists under `modules` in startup config.
- Dynamic plugins (`.dll`/`.so`/`.dylib`) **never** auto-load; they load only when listed in `plugins` (config or CLI), and can declare an API version (`ve::version`) checked against `min_api`.

#### API versions

`VE_REGISTER_VERSION(robot.driver, 7)` and a module registration with the same key and a positive version write one integer at `/ve/factory/version/robot/driver`. The most recent registration determines the module constructor and priority. Omitting the version leaves the shared version unchanged. Calling `version::reg` explicitly replaces the integer. `Factory::keys()` enumerates callable entries only.

`version::number(key)` reads the current integer and returns zero for missing or non-integer values. `version::check(key, minimum)` compares that value with the minimum. For a plugin specified by path alone, the check uses the library name without the directory, optional `lib` prefix or shared library suffix. An explicit `name` selects the version key. A failed check logs an error and leaves the plugin loaded. `plugin::Info::api_version` records the version at load time.

### 5. Embedding Inside a Host Process

When Vein runs inside a host framework (such as a GUI event loop or robotics runtime) rather than standalone `ve`:

```cpp
ve::entry::setup(argc, argv);
// Optional: install host-backed main loop via ve::loop::setMain(&hostLoop)
ve::entry::init();
int code = ve::entry::run();    // calls loop::main()->exec()
ve::entry::deinit();
```

`ve::entry::requestQuit(exit_code)` unblocks `run()` from any thread, after which the caller runs `deinit()` on the entry thread.
