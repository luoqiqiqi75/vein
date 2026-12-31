# 调用 ROS 2 服务

`ros.service.call` 需要已激活的 `ve.ros2.rclcpp` 后端（`rclcpp 28+` / ROS 2 Jazzy `GenericClient`）以及目标服务对应的类型支持库。

下面假设 Vein 已通过配置加载 `veros` 与 `veros2rclcpp` 插件（参考 [ros.json](ros2/rclcpp/ros.json)），且 ROS 2 图中存在类型为 `example_interfaces/srv/AddTwoInts` 的 `/add_two_ints` 服务。

- `type` 可省略：当服务已在 ROS 2 图中可见时自动推导；
- `request` 既可直接传结构化 JSON 对象，也可传 YAML 字符串（空请求服务可省略，默认 `"{}"`）。

## JavaScript

```js
import * as veservice from "@vein/core/veservice"

const client = await veservice.connect("ws://127.0.0.1:12100")
try {
  const data = await client.command("ros.service.call", {
    service: "/add_two_ints",
    request: { a: 10, b: 20 },
  })
  console.log(data.response.sum)
} finally {
  client.close()
}
```

## Python

```python
from veservice import VeClient

with VeClient("http://127.0.0.1:12000") as client:
    data = client.command("ros.service.call", {
        "service": "/add_two_ints",
        "request": {"a": 10, "b": 20},
    })
    print(data["response"]["sum"])
```

## 直接调用 HTTP 接口

```sh
curl http://127.0.0.1:12000/ve \
  -H "Content-Type: application/json" \
  -d '{
    "cmd": "ros.service.call",
    "params": {
      "service": "/add_two_ints",
      "request": {"a": 10, "b": 20}
    }
  }'
```

也支持显式指定 `type` 与 YAML 字符串形式（适合终端 REPL 或 CLI 调用）：

```sh
ros.service.call /add_two_ints "{a: 10, b: 20}" example_interfaces/srv/AddTwoInts
```

等待服务可用和等待响应的默认时限分别是 `5000` 和 `10000` 毫秒，可通过 `timeout_wait_ms` 与 `timeout_response_ms` 覆盖。最近一次成功调用的结果镜像在 `ve/ros/runtime/last_service_call`。
