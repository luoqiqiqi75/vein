# Vein

Reactive data and commands for C++, Python and JavaScript.

A service can publish an ordered, observable **Data** tree, mount read-only **Asset** trees and register **Command** handlers. Each language runs its own implementation.

The [examples guide](examples/README.md) covers local execution in C++, Python, Node.js and the browser, plus standalone clients, RPC and servers. Try the [browser counters](examples/README.md#try-the-browser-clients-together) to see how subscriptions work across tabs.

## Try a service

Start either server from the repository root. Both examples use port 12199 and work with the Python and JavaScript clients.

### Node.js

```sh
npm ci --prefix js
npm run build --prefix js
node examples/server.mjs
```

### Python

```sh
python -m pip install "./py[server]"
python examples/server.py
```

### Use ordinary values

Use `veservice` to read data, call commands or receive callbacks in your own code. It opens a connection without creating a local Vein tree or discovering commands.

```python
from veservice import VeClient

with VeClient("http://127.0.0.1:12199") as client:
    print(client.get("system/status"))                   # running
    print(client.command("job.compute", {"x": 21}))     # {'result': 42}
```

In a browser, copy [veservice.js](js/veservice.js) next to your page. The file works on its own. If the page is served from a different origin, add that origin to the [Node server options](js/README.md#nodejs-server).

```html
<script src="veservice.js"></script>
<script type="module">
  const client = await veservice.connect("ws://127.0.0.1:12199/ws")
  try {
    console.log(await client.get("system/status"))
  } finally {
    client.close()
  }
</script>
```

### Use the native runtime on both sides

In a second terminal, run `node examples/client.mjs` with Node.js 22.4+ after building the JS package. For `python examples/client.py`, install `python -m pip install "./py[ws]"` if you skipped the Python server installation.

```js
import ve from "./js/dist/index.js"

const link = await ve.rpc.connect("ws://127.0.0.1:12199/ws")
try {
  await link.subscribe("system/tick", { depth: 0 })
  const tick = ve.d("system/tick")
  const changed = tick.once()
  const result = await ve.cmd.run("system.advance")
  if (!result.isSuccess()) throw new Error(result.message)
  console.log("tick", (await changed).value)
} finally {
  await ve.rpc.unmount()
}
```

`ve.rpc` uses `veservice` for transport. It discovers remote commands, writes snapshots and events into local nodes, and can fetch binary assets into the local mount table. Select paths with `pull` or `subscribe`. Connecting alone does not copy the remote root. See the [Python](py/README.md) and [JavaScript](js/README.md) guides.

## C++17

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DVE_INSTALL=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix ./install
```

Link the target `Vein::ve` with `add_subdirectory` or `find_package(Vein CONFIG REQUIRED)`. Headers use `<ve/...>`.

```cpp
#include <ve/core/command.h>

int main() {
    ve::d("system/tick")->set(0);
    ve::command::reg("system.advance", [] {
        auto* tick = ve::d("system/tick");
        tick->set(tick->getInt() + 1);
        return ve::Result::ok();
    });
    return ve::command::create("system.advance").run().result().code();
}
```

C++ also provides `ve::Pipeline`, loop scheduling and `ve::Var` storage for pointers and callables. These are local execution features. The wire protocol carries serializable values, command metadata and results.

The C++ source dependencies are bundled. HTTPS upstreams in the hosting service use system OpenSSL when available. Set `VE_ENABLE_SSL=ON` to require it or `OFF` to omit it.

## Optional C++ adapters

The core builds without either adapter. Enable the ones you need when configuring CMake.

| Source | CMake option | In-tree target | Requirements |
| --- | --- | --- | --- |
| [Qt](adapters/qt) | `-DVE_BUILD_QT=ON` | `Vein::veqt`, `Vein::veqtqml` | Qt Core (`ve.qt`, optional Gui). `ve.qt.qml` adds Qt Qml; `ve.qt.browser` adds Qt Quick and WebView. |
| [ROS](adapters/ros/ARCHITECTURE.md) | `-DVE_BUILD_ROS=ON` | `Vein::veros`, `Vein::veros2rclcpp` | `ve.ros` requires yaml-cpp (private, zero ROS deps); `ve.ros2.rclcpp` adds ROS 2 `rclcpp` + `ament_cmake`. |

For an installed SDK, use `find_package(Vein CONFIG REQUIRED COMPONENTS veqt)`
(or `veqtqml` for QML, `veros` / `veros2rclcpp` for ROS) and link the matching `Vein::*` target. Set `CMAKE_PREFIX_PATH`
to include the Vein installation and the matching adapter SDK. `veqt` provides Qt Core;
`veqtqml` adds Qt Qml; `veros` is backend-neutral (`yaml-cpp` stays private) and `veros2rclcpp` provides the ROS 2 `rclcpp` bridge. Applications using only `Vein::ve`
can load the package without either adapter SDK.

The [`ve.qt.browser` module](adapters/qt/browser) pairs `ve.qt` and `ve.qt.qml` with Qt WebView as a decoupled shell plugin. The [ROS service examples](adapters/ros/SERVICE_CALL_USAGE.md) show JavaScript, Python and plain HTTP calls.

## Tests

[spec/data_conformance.json](spec/data_conformance.json) defines shared Data, Asset and Command behavior as sequences of operations and expected results. Both the [JS runner](js/test/conformance.test.mjs) and [Python runner](py/tests/test_ve_conformance.py) replay them. For example, reading a missing path must leave the child count unchanged, while setting the path creates the missing nodes. C++ has separate core and runtime tests.

For the JS integration tests in both client/server directions, select the Python interpreter with the `PYTHON` environment variable if it is not named `python`.

```sh
python -m pip install "./py[test]"
python -m pytest py/tests
npm test --prefix js
```

## License

[MIT](LICENSE). See [third-party notices](THIRD_PARTY.md) for bundled components.
