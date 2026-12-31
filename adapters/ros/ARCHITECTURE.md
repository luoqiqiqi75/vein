# ve/ros Architecture

`adapters/ros` is the modular ROS integration layer for Vein. Modules are strictly isolated—each with its own `CMakeLists.txt`, `include/`, `src/`, `res/`, and `test/`—and communicate through Vein's reactive `Data` tree, `Command` factory, and `ve::factory::at("ros.backend")`.

## Module Layout

- **`ve.ros`** (`adapters/ros/base/`, library `Vein::veros`, priority `40`):
  - Pure C++ + Vein facade with **zero ROS/DDS dependencies** (`yaml-cpp` is linked strictly `PRIVATE` for `ve::schema::YamlS`). Builds on any platform where `yaml-cpp` is available.
  - Owns the canonical `/ve/ros/{config, runtime}` tree, backend selection via `ve::factory::at("ros.backend")`, and all `ros.*` commands with standard JSON Schema metadata embedded from `base/res/cmd.json`.
  - Public umbrella header: `<ve/ros.h>` (`ve/ros/{global,schema,types,backend}.h`).
- **`ve.ros2.rclcpp`** (`adapters/ros/ros2/rclcpp/`, library `Vein::veros2rclcpp`, priority `35`):
  - Primary ROS 2 backend built only when ROS 2 (`ament_cmake` + `rclcpp`) is present.
  - Adapts across ROS 2 distributions by capability detection (`rclcpp >= 3` enables `GenericSubscription` / `GenericPublisher` + C dynamic typesupport; `rclcpp >= 28` / Jazzy enables `GenericClient` + C++ dynamic typesupport) rather than duplicating code per distro.
  - Registers `"ros2.rclcpp"` (priority `20`) into `ve::factory::at("ros.backend")` in `init()` and unregisters in `deinit()`.
  - Public C++ bridge header `<ve/ros2/rclcpp.h>` exposes the active `rclcpp::Context`, `rclcpp::Node`, `rclcpp::Executor`, QoS conversion, and parameter conversion so native C++ ROS 2 modules can share the runtime without coupling to peer business modules.

### Extending with Additional Backends

Additional generation/transport backends drop in as independent modules with zero edits to `base/` or `ros2/rclcpp/`:

- `ve.ros2.cyclonedds` / `ve.ros2.fastdds` / `ve.ros2.zenoh` (`adapters/ros/ros2/<transport>/`) for edge devices that speak ROS 2 DDS/CDR without installing ROS 2.
- `ve.ros1.roscpp` (`adapters/ros/ros1/roscpp/`) for ROS 1 environments.

Each backend module registers a creator callable and metadata (`priority`, `display_name`, `transport`, `summary`) into `ve::factory::at("ros.backend")`. `ve.ros` selects `config/backend`, else `VE_ROS_BACKEND`, else the available backend with the lowest numeric `priority`.

## Data Tree (`/ve/ros`)

```text
/ve/ros
├── config/
│   ├── backend           string  ""      # explicit backend key; empty = auto by priority
│   ├── domain_id         int     -1      # >= 0 passed to backend InitOptions; < 0 inherits ROS_DOMAIN_ID
│   ├── node_name         string  ""      # empty = ve_ros_runtime_<pid>
│   └── node_namespace    string  "/ve"
└── runtime/
    ├── state             string          # created | init | ready | error | stopped
    ├── backend           string          # active backend key (e.g. "ros2.rclcpp")
    ├── domain_id         int             # effective domain id
    ├── node_full_name    string          # actual ROS node full name
    ├── last_error        string
    ├── env/              ROS environment variables
    ├── backends/         registered backends keyed by backend key
    ├── nodes/            discovered ROS graph nodes
    ├── topics/           discovered ROS topics
    ├── services/         discovered ROS services
    ├── params/           mirrored remote node parameters
    ├── subscriptions/    <name>/{name, topic, type, target_node, payload_format, messages_rx}
    ├── messages/         <name>/{topic, type, payload_format, size, value, yaml|data}
    ├── last_publish/
    ├── last_once/
    └── last_service_call/
```

Backends receive `(const Data* config_d, Data* runtime_d, std::string& error)` in `start()` and write exclusively under `runtime_d`.

## Dynamic Typesupport Boundaries (`ve.ros2.rclcpp`)

- **Topic pub/sub/once** exchanges serialized CDR buffers: C messages are allocated via `rosidl_generator_c`, inspected via `rosidl_typesupport_introspection_c`, and serialized with the matching C typesupport.
- **Service calls (`rclcpp::GenericClient`, rclcpp 28+)** exchange deserialized C++ request/response objects allocated from `rosidl_typesupport_introspection_cpp` (`size_of_`, `init_function`, `fini_function`). Never pass a C message directly to `GenericClient`.

## Command Instructions

`base/res/cmd.json` is embedded into `Vein::veros` as `ve/ros/cmd.json` and mounted on `command::factory()` at `"ros"` during `RosModule::init()`. `RosModule::deinit()` unregisters all `ros.*` commands and unmounts the `"ros"` Asset shard via `command::unregAll("ros")`.
