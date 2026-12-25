# Vein 发布前评估与改进清单（基于 `leo_service` / `leo_robot` 实战核查）

- **日期**：2026-12-25
- **评估对象**：`vein`（当前 v3.1.0，替代 `../VersatileEngine`）
- **对照项目**：`leo_service`（`leo_daemon` / `leo_web` / `leo_agent` / `leo_llm` / `leo-hmi` / `leo-pc` / `leo-ask`）、`leo_robot`（及对照确认零 VE 依赖的 `leo_robot_hardware` / `leo_robot_minimal`）
- **设计纪律**：坚持 Vein 的核心定位——**极少概念、三端同构、状态（`Data`/`Asset`）与指令（`Command`）分离的胶水层**；只修真消费者撞出来的缺陷与刚需原语，拒绝概念膨胀。

---

## 核心结论

1. **版本错位现状**：`vein`（v3.1.0）与 `../VersatileEngine` 最新 `HEAD` 的 C++ 核心几乎一致，但 **`leo_service`（锁在 `e89efe30`）和 `leo_robot`（拉 `dev`）实际仍停留在 VE v2.x**。正式落地不仅涉及 API 与协议升级，还暴露出 `vein` 自身一批必须在发布前修掉的生产级 Bug 与缺口。
2. **原生 JS / Python 价值判断**：**能够真实、大幅优化两个项目**——不是强套树抽象，而是能直接消灭 `leo-pc` 512 行手写 VE 服务端、`leo_service` 5 套碎片化 Python 客户端、`leo_agent` 200ms HTTP 轮询、`leo-hmi` 大量绕开旧 `veservice.js` 缺陷的胶水层，以及解决 `leo_robot` 离线 `python3 -B -S` 环境无法用 MessagePack 的痛点。
3. **发布前最值钱的投入**：不需要加新概念，重点是打磨 **RT 线程安全、语义一致性、安全基线、客户端单次超时与代际重连、AI 自描述协议小补强** 以及 **Python/CMake 打包质量**。

---

## 一、`vein` 发布前需要改进的缺陷清单

### 1.1 C++ Core & Service

| 优先级 | 缺陷 / 缺口 | 位置 | 实际问题与建议改法 |
|---|---|---|---|
| **P0** | **`subscribe` 在发布线程同步拷贝 + JSON 序列化 + 发包**；`BinTcpServer` 更是 `Data -> JsonS -> Data -> VarS -> MsgPack` 二次编解码 | `cpp/src/service/node_commands.cpp:237-252`<br>`cpp/src/service/tcp_bin_server.cpp:67-70` | `leo_robot` 在 100–200Hz RT 控制环写状态，任何远端订阅都会把堆分配和网络发送拖进控制周期。**建议**：通知异步派发到连接 `EventLoop`，`BinTcpServer` 直接编码 `Var` 不绕 JSON。 |
| **P0** | **`BinTcpClient` 丢失异步回调与并发在途能力**（仅剩单锁单 `waitId` 阻塞 `call`） | `cpp/include/ve/service/bin_service.h:51-68`<br>`cpp/src/service/tcp_bin_client.cpp:19-28` | `leo_robot` 取消 SLAM 等路径需要非阻塞 `Loop*` 异步回调，不能卡死控制环/看门狗。**建议**：补回按 `id` 路由的多在途请求与异步 `Loop*` 回调，并提供 `Result` + `Var` 解包辅助。 |
| **P0** | **`Result::operator+` / `+=` 对错误码绝对值求和** | `cpp/include/ve/core/command.h:60-81` | `leo_robot` 多部位聚合广泛用 `total += r`，两个 `-103` 变成 `-206`，`-101 + -200 = -301` 直接撞成 `emergency_stop`。**建议**：保留首个非零错误码，绝不对错误码做算术加法。 |
| **P0** | **`JsonS::toData` 合并 JSON 时用 `Var::NONE` 覆写已有 `Var::callable` / `Var::ptr`** | `cpp/src/core/impl/json.cpp:448-452`<br>`cpp/src/core/data.cpp:674-678` | 先 `command::reg` 再导入 `instruction.json` 会静默抹掉命令处理器（`leo_robot` 为此专门写了顺序回归测试）。**建议**：JSON 对象中间节点无显式 `_value` 时不覆写非空目标值（或提供 `COPY_NON_NULL`）。 |
| **P0** | **失败命令无条件 `ctx->erase("data")` 抹除结构化错误负载**（且与 JS `Result.toJSON()` 不一致） | `cpp/src/service/node_commands.cpp:356-360` | `leo_daemon` / `leo-hmi` 被迫把失败塞进 `code: 0` + `ok: false`，或额外发二次查询拿 `exit_code`。**建议**：仅在 `out` 为空时省略 `data`，命令主动写入的错误详情应保留。 |
| **P0** | **7 个服务端里有 5 个忽略 `config/host` 硬编码 `"0.0.0.0"`** | `cpp/src/service/node_tcp_server.cpp:71`<br>`cpp/src/service/node_udp_server.cpp:57`<br>`cpp/src/service/tcp_bin_server.cpp:94`<br>`cpp/src/service/static_http_server.cpp:398`<br>`cpp/src/service/terminal_service.cpp:614` | 目前仅 `NodeHttpServer` 和 `NodeWsServer` 读 `config/host`，导致 `leo_robot` / `leo_slam` 无法真正限制只绑定 `127.0.0.1`。**建议**：所有服务端统一尊重 `config/host`。 |
| **P0** | **满盘 / 日志目录不可写导致 `entry::setup()` 直接 exit 2 退出** | `cpp/src/core/log.cpp:240-248`<br>`cpp/src/entry.cpp:320` | 嵌入式满盘时 `leo_daemon` 必须能启动以便 HMI 清理磁盘，目前被迫在 `launch.sh` 外挂 Python 探测。**建议**：`console` 开启时文件 sink 创建失败应降级为 console + stderr 告警并记录状态节点，而不是终止进程。 |
| **P0** | **空容器 `{}` / `[]` 与 `null` 混淆** | `cpp/src/core/impl/json.cpp:361-388`<br>`cpp/src/service/node_commands.cpp:119-121, 241-244` | 导入 `{}`/`[]` 变成 `NONE`，导出变 `null`；`children` 空列表返回 `null`；`subscribe` 删完最后子节点发 `data: null`。`leo_daemon` 与 `leo-pc` 在 5 处以上手工塞空 `DictV`/`ListV` 兜底。 |
| **P0** | **Web 安全基线缺失**：`WsServer` 无 `Host`/`Origin` 校验；`StaticServer` 无 URL 解码、无 `canonical` 防软链逃逸、整文件读进内存 | `cpp/src/transport/ws_server.h:158-202`<br>`cpp/src/service/static_http_server.cpp:90-103, 203-240` | 任意网页可连 `ws://127.0.0.1:12100` 触发跨站 WS 劫持 / DNS rebinding；软链可能逃出 `mount.root`。**建议**：补 `allowed_origins` 与回环 `Host`/`Origin` 校验，静态服务补 percent-decode、`canonical` 边界校验和流式发送。 |
| **P1** | **`Object::startTimer` + `connect` 两步调用存在竞态窗口** | `cpp/src/core/object.cpp:340-395` | 跨线程短周期或单次定时器可能在 `connect` 前触发并静默丢失。**建议**：补原子重载 `startTimer(ms, repeat, cb, loop)`（先连槽再入队）。 |
| **P1** | **`describe` 仅展开顶层 `$ref`，嵌套 `#/definitions/...` 悬空** | `cpp/src/core/command.cpp:228-244` | `leo_robot` 的 `res/move/instruction.json` 在 `properties`/`oneOf`/`items` 中大量引用 `#/definitions/...`，`describe` 输出无法直接供 Schema 校验器或 LLM/MCP 消费。**建议**：收集传递依赖并在返回体中附带 `"definitions"`。 |
| **P1** | **监听 Socket 缺 `FD_CLOEXEC`；`cmd::save` 非原子覆写** | `cpp/src/service/cmd_commands.cpp:223-227` | `leo_robot` `fork` 后被迫循环关 fd `3..1023` 防子进程占死 12210 端口；断电时直接覆写 JSON 易损文件（应采用 `tmp + fsync + rename`）。 |
| **P1** | **`ServerModule` 的 `port: 0` 临时端口逻辑损坏** | `cpp/src/module/server_module.cpp:43-51` | `0 % 100 == 0` 触发扫描 `0..99` 且未回写 OS 分配端口到 `runtime/port`，导致所有并发测试被迫用 Python 临时抢端口（TOCTOU 竞态）。 |
| **P1** | **高频路径性能 & 基础 API 卫生** | `cpp/include/ve/core/data.h:252-330`<br>`cpp/include/ve/core/log.h:33`<br>`cpp/include/ve/core/command.h:94`<br>`cpp/platform/posix/rescue.cpp:345`<br>`cpp/src/service/node_http_server.cpp`<br>`cpp/src/service/static_http_server.cpp:36-65` | ① `Data::update(path, val)` 双重寻径；② `Data::fromList` 逐项触发且不截断旧尾项；③ 公开枚举拼写错 `LogLevel::Waring`（应为 `Warning`）；④ `Result::operator<<` 多输出 `\n` 截断单行日志；⑤ `rescue.cpp` 硬编码 cwd `ve-crash.log` 且缺 `O_CLOEXEC`；⑥ `NodeHttpServer` 缺可选 CORS 头；⑦ `StaticServer` 缺 `.glb`/`.gltf`/`.urdf`/`.dae`/`.stl`/`.mjs` MIME。 |

### 1.2 Python 端（`py/`）

| 优先级 | 缺陷 / 缺口 | 位置 | 说明 |
|---|---|---|---|
| **P0** | **跨线程推送直接 `loop.create_task` 而非 `call_soon_threadsafe`**；`_batch_state` 为模块全局变量 | `py/ve/sync.py:363-365`<br>`py/ve/data.py:134` | 后台/硬件线程改被订阅节点会直接崩溃或卡死；多协程/多线程 `with batch():` 互相踩脏（应改用 `contextvars.ContextVar`）。 |
| **P0** | **Python `SyncHub` 会把外部 `cmd` 请求转发给远端挂载节点** | `py/ve/sync.py:125-138` | JS 端专门做了 `runLocal()` 防止转发，Python 侧缺 `local_only` 隔离；同一进程兼任 `NodeClient` 和 `Server` 时有环路与越权风险。 |
| **P0** | **`client.command(name, list_arg)` 把数组包成 `{"args": ...}`**；`_data()` 拒绝 `code > 0` 且丢弃错误码 | `py/veservice/client.py:21-24, 232-234` | 导致 `leo.move.target` 等数组参数命令只能绕道 `batch([...])[0]`；无法接住 `Result::ACCEPTED`（`code == 1`），且异常缺少结构化 `code`（建议 `VeError(code, message)`）。 |
| **P1** | **FastAPI WS 未捕获非法 JSON**；并发 `ws.send_json` 无锁；`create_app` CORS 默认违规 | `py/ve/transport/fastapi.py:82-96, 264-270` | 畸形 JSON 直接断连；并发推事件与回包竞争 Starlette WS send；`allow_origins=["*"]` + `allow_credentials=True` 违反浏览器规范。 |
| **P1** | **缺单次请求 `timeout`；HTTP 模式无连接池且不可注入测试 transport** | `py/veservice/client.py:142-164`<br>`py/ve/rpc.py:601` | 每次 HTTP 请求 `to_thread(urllib.request.urlopen)` 重建 TCP 连接，高并发下不如 `httpx.AsyncClient`（或至少应允许注入 transport / keep-alive）。 |

### 1.3 JS / TS 端（`js/`）

| 优先级 | 缺陷 / 缺口 | 位置 | 说明 |
|---|---|---|---|
| **P0** | **缺单次请求 `timeoutMs` 与 `AbortSignal`**（`connect` / `send` / `call`） | `js/veservice.js:208-231`<br>`js/src/rpc.ts:632-643` | 目前通过改实例级 `this.timeoutMs` 实现，同连接并发 1s 点动 / 30s 运动 / 600s OTA 时会互相覆盖。 |
| **P1** | **`NodeClient` 连接生命周期竞态与重连偏弱** | `js/src/rpc.ts:284-347` | 无代际保护与并发 `connect` 去重；固定 1s 重连无指数退避/抖动；只有 `boolean` 状态缺少 `connecting/reconnecting/failed` 阶段回调；全链路无 WS ping/pong 心跳。 |
| **P1** | **多端点挂载默认共享并覆盖全局 `CommandRegistry` 与 `_setRemoteFallback`** | `js/src/rpc.ts:571-583` | `leo-hmi` 同时连 4–6 个 VE 服务，`search`/`save`/`leo.config.save` 会互相覆盖，应把多端点隔离作为一等默认用法。 |
| **P1** | **`@vein/core/node` 无法挂载到已有 `http.Server`**；`allowOrigin` 与 HTTP Asset 细节问题 | `js/src/transport/node.ts:139-203`<br>`js/src/rpc.ts:361-408` | 建议补充 `attachTo(server, { wsPath })` 以支持像 `leo-pc` 一样同端口托管静态页 + `/ve`；`allowOrigin` 需兼容反代 `https://` 且校验回环 `Host`；`NodeClient` 的 HTTP Asset helpers 缺 timeout / abort / 自定义 headers。 |
| **P2** | **三端一致性 & 兼容细节** | `js/src/sync.ts:154-167`<br>`js/veservice.js:218` | `op: "set"` 传数组时 C++ 拆成匿名子节点 `#0/#1`、JS/Py 存成 `LIST`；`unsubscribe` 不存在路径 JS 返回 `0` 而 C++/Py 返回 `-3`；`AbortSignal.any` 需 Chromium 116+（旧嵌入式 WebView 需注意）。 |

### 1.4 CMake、构建与打包

- **`cmake/VeinConfig.cmake.in:7-16`**：把静态私链进 `libve` 的 `simdjson` 错写成 `find_dependency(simdjson REQUIRED)` + `INTERFACE_LINK_LIBRARIES`（公共头文件零引用 `simdjson`）；且未导出 `Vein::ve_program`（或 `VE_PROGRAM`）以及可选的 `Vein::veqt` / `Vein::veros`。
- **`cmake/ve_common.cmake:75, 108`**：`ve_embed_files()` 每次从 `_idx = 0` 写 `embed_0.cpp`，同一 target 调用两次会互相覆盖（迫使 `leo_robot` 建伪 `OBJECT` 库绕过）。
- **`cpp/program/CMakeLists.txt`**：`ve` 可执行文件缺可重定位 `INSTALL_RPATH`（`$ORIGIN/../lib;$ORIGIN/lib`），迫使所有下游发行包和单测注入 `LD_LIBRARY_PATH`。
- **纯 stdlib Python 客户端发行**：`leo_robot` 强约束 `python3 -B -S`（无 `site-packages`），建议安装规则可选安装 `py/veservice` 并在 CI 中加入 `python3 -B -S` 冒烟测试。
- **`YamlS` 与 ROS 适配器解耦**：`leo_robot` 强要求零 ROS/DDS 依赖，却不得不直接挖源码编译 `adapters/ros/src/base/yaml_schema.cpp`；若可无 ROS 单独启用或抽离，能彻底消除源码耦合。
- **工作区当前重构核对**：工作区正在将网络层从 `asio2` 迁移到 `libhv`（`cpp/src/transport/`）并将 `ve::AsioLoop` 替换为无外部依赖的 `ve::EventLoop` / `ve::PoolLoop`（`cpp/include/ve/core/loop.h`）；上述 `BinTcpServer` 二次编解码、5 个服务端硬编码 `0.0.0.0`、`BinTcpClient` 单锁同步、`WsServer` 缺 `Host`/`Origin` 校验及 `StaticServer` 软链/整文件读盘问题在新 `libhv` 实现中仍然存在，正好可在此轮重构中一并收口。

---

## 二、实际项目对 `vein` 还有哪些深层未满足需求

### 2.1 AI Agent 友好型自描述协议（来自生产级 `leo_agent`）
`leo_agent` 是直接用大模型调度多服务 VE 机群（`leo` + `leo_robot` + `leo_teleop`）的真实消费者，目前为了兜底 Vein 协议被迫写了大量启发式规则：
- **命令语义/安全注解（`annotations`）**：目前 `leo_agent` 靠硬编码后缀（`.status`/`.list`/`.get`）判断只读与确认弹窗，遇到 `leo.update.check` 就会误判。建议在 `instruction` 中标准化可选 `annotations: { readonly, destructive, idempotent }` + `category`（直接对齐 MCP `ToolAnnotations`）。
- **单次往返拉目录 + `batch` 容错**：`commands` 目前只返回 `{name, help}` 缺 `usage`，Agent 被迫再打一轮 `batch_describe`；而 `batch` 只要 1 条失败整包 40 条结果全清零。建议 `commands` 支持可选 `{ prefix?, detail?: "summary" | "full" }`（或 `describe` 支持 `names: [...]`），`batch` 支持局部失败隔离。
- **有界 `pull` 区分"截断"与 `null`**：`pull(depth=1)` 在边界把数组/容器序列化成 `null`，Agent 无法分辨空值还是未展开子树，被迫回退全量拉取再暴力按字符截断（切坏 JSON）。建议增加有界摘要导出（`max_nodes` / 截断占位标记）。
- **`search` 同时搜 key + value**：目前每次搜索并发打 `2 * N` 次 RPC 再手动拼路径去重，补一个 `target: "both"`（及可选 `full_path` / `with_value`）直接砍半 RPC 量。

### 2.2 嵌入式 / 机器人生产运维韧性
- **多配置文件叠加**：`leo_daemon` 需分离只读安装配置与可写状态配置，因为 Vein 只认单个 `--config`，被迫外挂 Python 用 Linux 专属 `memfd_create` 合并再传 `/proc/self/fd/<fd>`。支持可重复的 `--config base.json --config override.json` 即可消灭这层包装。
- **启动日志早建与 `~` 展开**：`entry::setup` 在插件加载前就在 cwd 建 `./log/<ts>.txt`，模块重配 `~/.leo/.../log` 后会残留孤儿日志并割裂启动日志；`log/dir` 也不展开 `~`。
- **启动期绑口短暂重试 & 单端口复用**：嵌入式 Linux 早期拉起时网卡未就绪易绑口失败；C++ 端 HTTP (`12000`) / WS (`12100`) / Static (`12400`) 分散在 3 端口且 `StaticServer` 反代不转发 WS，在局域网/反代部署上体验明显弱于 JS/Py 的单端口服务。

### 2.3 C++ 高频实时发布、跨 Loop 原语与跨语言双向边界
- **`Object` 生命周期守护的 `Loop::post`**：`leo_daemon` 每次向 `ve::loop::main()` 投递回调都要手写 `std::shared_ptr<std::atomic<bool>> active_` 防止对象析构悬空；`Object::post(loop, fn)` 随 `~Object()` 自动失效会极干净。
- **可超时、防死锁的跨 Loop 同步执行**：`Command::run()` 忽略命令绑定的 `loop()`，`Pipeline::sync()` 在同线程或目标 loop 停止时死锁/挂起，`leo_daemon` 多处自写 `runCommand()` + `condition_variable` 封装。
- **C++ 批量静默发布 + 订阅端节流/合并**：JS/Py 已有 `batch()`，C++ 缺 RAII 批量静默+单次触发封装；`subscribe` 缺可选 `min_interval_ms` / 最新值合并，迫使 `leo_robot` 外层手写三缓冲和双连接节流桥。
- **C++ 反向调用 Py/JS Vein 服务**：C++ 无 HTTP/WS Client，Py/JS 无 BinTCP/NodeTCP Server；目前只通“JS/Py 调 C++”，若未来 C++ 进程要原生调 Python/JS Vein 服务（如 VLA/推理/仿真节点）会出现协议断层。

### 2.4 客户端等待原语与零端口测试闭环
- **事件驱动的 `waitFor(path, predicate, { timeoutMs, signal })`**：机器人运动、进程拉起、OTA 下载都是“命令返回 `sequence`/`pid`，完成态写在树上”，`leo_agent` 和 `leo-hmi` 到处是 50–200ms 轮询；在 JS/Py SDK 基于 `subscribe(..., { immediate: true })` 封装一个极薄的 `waitFor` 即可消除轮询。
- **基于 `SyncHub` 的内存测试传输**：`leo-hmi` 为单测和 mock 模式手写了 **1,992 行** `mockVeService.ts` 且语义已与真 VE 漂移。Vein 已有 `SyncHub` + `SocketAdapter`，补 ~30 行 `createMemorySocket(hub)`（JS）和等价内存 transport（Py）即可零端口 100% 真语义测试。

---

## 三、值得 `vein` 吸纳学习的实战设计 & 明确边界

### 3.1 值得吸纳进 `vein` 的 8 个精炼设计

| # | 模式 / 原语 | 实战出处 | 吸纳形态与价值 |
|---|---|---|---|
| 1 | **瞬态事件发射 `Data::emit(payload)`** | `leo_robot/src/robot/*/*_controller.cpp`（4 个 Controller 统一的 `.../log` 空值触发模式） | 节点存值保持 `null`，仅发 `DATA_CHANGED` 携带瞬态结构化事件；`depth=0` 实时收到，`get`/`pull` 永不残留脏数据。5 行代码把实战黑魔法转正。 |
| 2 | **树级 `diff` / `mergePatch` / `subtract`** | `leo_daemon/src/util/config.cpp:45-88`（RFC 7396）<br>`leo_robot/src/util/config.cpp:15-117`（`removeStatic`） | 目录策略留给应用，纯 `Data` 树的差集、补丁合并与静态掩码剥离极小且高度复用，专门解决“升级保留新默认 + 只落盘用户增量配置”。 |
| 3 | **类型安全环境变量覆盖 `applyEnv(root, prefix)`** | `leo_robot/src/leo_module.cpp:73-154` | `PREFIX_A__B_C__D=val`（`__`→`/`，保留单个 `_`），按现有 `Var::Type` 校验强转，非法值告警并保留旧默认；~60 行纯函数，同时让 `/ve/entry` 支持 `VE_*` 覆盖。 |
| 4 | **代际防竞态的多端点连接生命周期** | `leo-hmi/.../VeConnection.ts:25-137`<br>`leo_agent/src/ve/fleet.py:22-89` | 单调 `generation` 计数防旧连接覆盖新连接、并发 `connect` 去重、5 阶段状态、指数退避、多端点隔离 `CommandRegistry`，沉淀进 `NodeClient`。 |
| 5 | **Web 传输安全与静态文件防线** | `leo-pc/src/staticServer.ts:43-58, 190-197, 302-350` | 回环 `Host`+`Origin` 校验、URL 解码 + `canonical` 根目录约束、流式发送、热切根目录时的 `previousRoots` 兜底。 |
| 6 | **命令 `annotations` 零胶水投影 LLM / MCP** | `leo_agent/src/catalog.py:97-147`<br>`leo_agent/src/skills/ve_skill.py:37-65` | 复用现有 `instruction` 约定，零新概念，让任何 Vein 进程天然安全对接大模型与 MCP 桥接器。 |
| 7 | **极轻量 C++ 顺手工具** | `leo_robot/src/util/plot.cpp`、`move_module.cpp` | 暴露 `JsonS::fromVar`/`toVar`（底层已有 `stringify(Var)`）、`command::loop(key)` / `command::exec(key, in, out)`、非 `Object` RAII 订阅句柄、`Result::toVar()`。 |
| 8 | **官方实践文档：“固定形状数值树 + `define` 枚举表”** | `leo_robot/doc/develop/controller_interface_contract.md:368-392`（`PublicationShape`） | 零代码成本，作为 Vein 高频实时控制/监控的推荐建模范式（配 `Asset` 存只读 `define`）。 |

### 3.2 明确**不要**吸纳进 `vein` 的边界

- **应用安装/状态目录规范、`.meta` 校验、OTA 分发、systemd 与 `/proc` 进程监管**（留给业务/运维层）。
- **用户系统 / RBAC / Token 鉴权**（如未来有边界需求，最多提供一个极简 `Session` 前置回调钩子，绝不内置用户库）。
- **高频时序采样 `Sampler`/CSV 持久化、PlotJuggler UDP、硬件 `Driver`/`Device`/`Controller`、运动任务队列与急停状态机**（领域逻辑，停留在应用层）。
- **大文件分片流式上传下载 / Range、LLM SSE 流式输出、30fps MJPG 视频帧 / 点云流、OAuth iframe**（独立数据面协议，不硬塞进 `Data` 树）。

---

## 四、原生 JS / Python 对实际项目的真实优化收益（按 ROI 排序）

1. **最高 ROI、最低风险（JS）：`@vein/core/node` 替换 `leo-pc` 512 行手写 VE 服务端**
   - 直接消灭 `app/leo-pc/src/ve/{nodeTree.ts, veProtocol.ts}` 及其与标准 VE 的协议偏差（如非标 `batch` 结构、缺 `reorder`/`search`/HTTP `/d`），同时移除测试里用 Node `vm` 加载浏览器 `veservice.js` 的 hack。
2. **极高 ROI（Python）：`vein/py` 收口碎片化客户端、消除轮询、打通无依赖 MsgPack**
   - **`leo_service`**：收口 `leo_agent` / `update_util.py` / `file_service.py` / `leo_llm/prepare_model.py` / 测试脚本里的 **5 套**独立 Python 客户端；`leo_agent` 切到 `msgpack://` / `tcp://` 长连接 + `ve.rpc.mount`，彻底干掉 200ms 运动后置条件轮询、5s 健康轮询和单次 `get_robot_state` 8+ HTTP 请求；`leo_agent` 和 `leo_llm` 均为 FastAPI，可用 `ve.transport.fastapi.attach_to(app)` 直接挂入统一可观测体系。
   - **`leo_robot`**：纯 stdlib `py/veservice/_msgpack.py` 直接满足 `python3 -B -S` 离线约束，高频遥操/压测/桥接脚本无需外部依赖即可直连 `msgpack://127.0.0.1:11010`；`ve.rpc.mount` 替代 30+ 测试中的重复等待器和多服务客户端管理；Python Vein 服务端可替代 `test/robot/slam_peer.cpp` 这类纯测试 C++ 桩。
3. **高 ROI（JS，需先补单次超时与退避重连）：压扁 `leo-hmi` 五层胶水 + 简化 `ik_tuner_web.py`**
   - 替换旧 `public/veservice.js` 立删 `<script>` 注入 hack、`VeTransport.ts` 中 75 行手写 `asyncCommand()` / `observeChecked()`、断线手工全量重拉与 50ms/200ms 轮询；配合 `ve.rpc.mount` + `@vein/core/react`（`useData` / `useChildren` 基于 `useSyncExternalStore` + `batch()` 合并），可逐步压扁 `Transport -> Adapter -> DTO -> Zustand Store -> StoreRuntimeBindings`。
   - `leo_robot/scripts/dev/ik_tuner/ik_tuner_web.py`（1,058 行，主要为了绕 CORS 代理与 2s 轮询）可直接退化为 `StaticServer` + 零构建 `veservice.js` 静态页。
4. **中等 ROI（全端）：只读大结构迁入 `Asset`（`VEBN`）**
   - `leo/description`、`leo/variant`、`leo/robot/define`、`leo/move/define`、`leo/knowledge/{essential,reference}` 迁至只读 `ve::Asset` + `/asset/*` 二进制分片（JS `useAsset` / Py `fetch_asset`），零信号锁开销、一次缓存。

---

## 五、发布后落地到 `leo_service` / `leo_robot` 的迁移核对清单

待 `vein` 改完发布并再次核实后，业务侧切入时重点防住以下破坏点：

- [ ] **P0 静默坑：`leo_daemon` 26 处前导 `/` 路径调用**（`node("/leo/...")`、`_n->find("/ve/...")`、`_n->atPath("/leo/...")`）必须全部改为 `ve::d(...)` 或 `cd(...)`（否则能编过但运行全错）。
- [ ] **跨仓协议同步切 v2.2**：`export`/`import` → `pull`/`push`、`node.changed` → `data.changed`、HTTP `/at/*` & `POST /cmd/*` → `/d`/`/data` & `POST /command/*`（涉及 `leo_daemon` 含 `file_service.py` / `update_util.py`、`leo_robot`、`leo_teleop`、`leo_slam`、`leo_agent`、`leo_llm`、`leo-hmi`、`leo-pc`）。
- [ ] **JS 点号路径迁移**：`leo-hmi` 中大量 `leo.robot.body.status` 需统一为斜杠路径 `leo/robot/body/status`（Vein `veservice.js` 已移除 `.`→`/` 隐式转换）。
- [ ] **Python `get()` 语义核对**：旧 `ve_client.get(path)` 拉子树 → Vein `veservice.pull(path)`（`get(path)` 现为单值读取），`leo_robot` 40+ 脚本需逐一核查。
- [ ] **C++ / CMake 机械升级**：`VersatileEngine` → `Vein`、`VersatileEngine::ve` → `Vein::ve`、`VE_BUILD_DDS` → `VE_BUILD_ROS`、`VE_BUILD_EXAMPLE` → `VE_BUILD_EXAMPLES`；`ve::Node` → `ve::Data`、`NodeRef`/`_n` → `DataRef`/`_d`、`ve::AsioLoop` → `ve::EventLoop`（`leo_daemon` 3 处、`leo_robot` 2 处）、`inputNode`/`outputNode` → `inputData`/`outputData`、`fromNode`/`toNode` → `fromData`/`toData`；`leo_robot` 的 `yaml_schema.cpp` 路径与 `YamlS::toData`。
- [ ] **推荐推进节奏**：先在 `vein` 完成一、二节 P0/P1 改进并发布 → 用 `leo-pc` 和 `leo_robot` Python 工具做首批原生 JS/Py Dogfood 样板 → 统一窗口切换全仓协议 v2.2 → 最后在 `leo-hmi` 与 `leo_agent` 渐进式拆胶水、去轮询、迁 `Asset`。
