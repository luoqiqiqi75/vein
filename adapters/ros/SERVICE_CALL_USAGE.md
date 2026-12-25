# 调用 ROS 2 服务

`ros.service.call` 需要已启动的 rclcpp 后端、rclcpp 28+ 的 GenericClient 和对应的服务类型支持库。Fast DDS 后端不提供这个命令的实现。

下面假设 Vein 已加载 ROS 适配器，且能发现类型为 `example_interfaces/srv/AddTwoInts` 的 `/add_two_ints` 服务。

## JavaScript

```js
import * as veservice from "@vein/core/veservice"

const client = await veservice.connect("ws://127.0.0.1:12100")
try {
  const data = await client.command("ros.service.call", {
    service: "/add_two_ints",
    type: "example_interfaces/srv/AddTwoInts",
    request: "{a: 10, b: 20}",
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
        "type": "example_interfaces/srv/AddTwoInts",
        "request": "{a: 10, b: 20}",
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
      "type": "example_interfaces/srv/AddTwoInts",
      "request": "{a: 10, b: 20}"
    }
  }'
```

`request` 是字符串。`payload_format` 默认为 `yaml`，也可以传 `var`。等待服务可用和等待响应的默认时限分别是 5000 和 10000 毫秒，可用 `timeout_wait_ms` 和 `timeout_response_ms` 调整。

HTTP 返回完整响应，成功时结果在 `data.response` 中。两种语言的 `client.command` 直接返回 `data`，出错时抛出异常。需要查看响应码时可用 `client.send`。最近一次成功调用的结果会写到 `ve/ros/service_calls/last`。
