# R2R Python SDK

[English](README.md) · [简体中文](README.zh.md)

SDK 提供原语开发接口、契约、本地测试工具和 R2R 0.8.0 管理客户端，支持 Python 3.9–3.12。它不包含也不启动 Daemon 或 Worker。使用发行包可运行 `setup.sh` 安装配套环境；从仓库根目录安装源码可执行：

```bash
python -m pip install ./r2r/python_sdk
```

首次开发请阅读[速查指南](../../docs/developer-guide/quick-reference.md)和[应用接口](../../docs/developer-guide/api/README.md)。Python 与 C++ 常驻请求原语使用相同的 `StepClient` 配置、状态和空闲边界重启协议，见[请求原语](../docs/developer/native-handlers.md)。

## 本地管理凭据

管理客户端默认通过本地 Unix 套接字访问，使用 Python 标准库。默认启用管理认证。同一用户的客户端按 `socket_path` 在 `$XDG_CONFIG_HOME/r2r/` 或 `~/.config/r2r/` 查找令牌。凭据必须是当前用户拥有的普通文件，组用户和其他用户均不得访问。每次调用重新读取文件，Daemon 重启更换令牌后也会生效。

优先级从高到低为显式 `token` 参数、`R2R_LOCAL_TOKEN`、`R2R_LOCAL_TOKEN_FILE` 和自动推导的文件。`token=""` 表示明确不发送凭据。WebSocket 管理端默认监听 `127.0.0.1:30928`，远程客户端应显式提供凭据。

## 共享模型记忆

原语可以直接使用 Daemon 维护的历史，无需添加 Task YAML 配置：

```python
def serve(self, request, context):
    history = self.memory(shared='dialogue')
    reply = history.run(request['text'], self.complete,
                        request_id=context.invocation_id, cancelled=context.cancelled)
    return {'text': reply['content']}
```

`self.complete(messages)` 对接模型客户端，返回助手文本或消息。省略 `shared` 使用会话步骤的私有历史。跨任务历史显式使用 `MemoryClient().conversation(namespace, key)`。Python 与 C++ 共用持久化轮次、修订检查和写入回执。`run()` 遇到并发修改抛出 `MemoryConflict`；写入回执丢失时抛出 `MemoryCommitUnknown`，其 `retry()` 仅重试保留的写入，不重新调用模型或执行物理动作。

`snapshot/append/replace/clear/delete` 用于工具调用和历史压缩。存储与提示投影有容量限制。默认由本地 Daemon 管理，认证集群可通过 `R2R_MEMORY_NODE` 指定节点。未使用记忆的原语不会因此启动轮询或数据库。见[模型记忆](../../docs/developer-guide/primitives/memory.md)和[可运行示例](../examples/shared_llm_memory/README.md)。

## 原语开发

通常在 `R2RPrimitiveBase` 上实现 `serve(request, context)`，由基类处理单次调用和共享服务循环。实例配置使用 `config_schema` 和 `self.config`，请求使用 `request_schema`，命名输出使用 `result_channels`。声明必须包含 `summary`、`args`、`inputs`、`outputs`、`waits` 和 `emits`，无内容的列表也要显式给出。在 `setup()` 获取资源，在 `teardown()` 释放，并处理部分初始化的情况。

可以返回业务字典或 `context.result(...)`。`Result` 与 `PrimitiveResult` 是同一类型的别名，可用 `Result.success(data=...)` 和 `Result.failure(message, data=...)` 构造结果。函数式原语需同时提供 `request_handler=True` 和显式 `request_schema` 才启用请求契约及服务生命周期，签名在声明时绑定。已有函数仅声明 `request_schema` 仍按原有方式执行。可重入计算阶段见[副本脚手架](../../docs/developer-guide/primitives/scaffolding.md#副本阶段脚手架)。

测试代码显式导入辅助工具，生产环境不会自动加载：

```python
from r2r.testing import invoke, PrimitiveTest
from my_primitive import Echo

assert invoke(Echo, {"text": "hello"})["data"]["text"] == "hello"
with PrimitiveTest(Echo) as service:
    assert service.call({"text": "one"})["success"]
    assert service.call({"text": "two"})["success"]
```

辅助工具验证实际契约并执行初始化和清理，但不启动 Daemon，也不提供传输或硬件。调度、流以及 Worker 级 `init` 和 `cleanup` 复用仍需单独集成测试。

连接已启动的多任务示例：

```python
from r2r import CapabilityClient, TaskClient, SessionClient, DaemonError

connection = {"socket_path": "/tmp/r2r_multitask.sock"}
capabilities = CapabilityClient(**connection)
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)

print(capabilities.primitives())  # 按需加载，不导入全部模型
plan = tasks.get("policy_once")["task"]["plan"]
validation = tasks.validate(plan)
if not validation["valid"]:
    raise ValueError(validation["issues"])
started = tasks.run("policy_once")
report = sessions.wait(started["session_id"], timeout=30)
print(report["summary"]["status"])
print(sessions.events(started["session_id"], limit=100))
```

开启认证时从部署凭据提供方取得 `token` 并传给客户端，不要写入任务文件或版本库。被拒绝时检查 `DaemonError.code`、`.details` 和 `.response`，`StepManagementError` 是兼容别名。

注册任务仅改变运行时状态。要持久化，请写入配置的任务目录并调用 `TaskClient.reload()`。执行、更新和取消不会自动重试。超时不等于物理动作停止，重新发起前应核对会话状态及控制器回执。`SessionClient.wait()` 返回终态报告，通过 `summary.status` 区分 `COMPLETED`、`FAILED` 和 `CANCELLED`。

`SessionClient.capture_channels()` 列出输出流，`capture_start/status/stop/read/data/list/export/delete` 管理有界多通道采集；`r2r.capture.align_records()` 对齐公共采集时钟，`capture_export()` 分段下载并校验 SHA-256。完整示例见[数据通道抓包](../docs/developer/channel-capture.md)。

## 能力快照与离线检查

原语仍维护现有六字段声明及身份元数据。可选的语义、执行保证和嵌套请求约束使用同一份 spec，不增加必填配置。

```bash
python -m r2r.contracts export --output developer-context.json
r2r_cli lint --contracts developer-context.json --tasks tasks.yaml --json
python -m r2r.contracts export --task reception --output plan.locked.json
# 已有离线 JSON 计划也可使用 --plan plan.json 与保存的快照。
```

导出器从 Daemon 收集完整契约和消息定义，锁文件由工具生成。能力快照不包含原语实现、模型或环境制品；内容摘要用于识别上下文。离线检查不导入原语代码。执行节点在调用前复核计划内声明的版本与契约。

`DaemonClient.network_status()` 查询缓存的跨网段链路指标、端点配置与文件吞吐；异步 WebSocket 客户端提供同名方法。CLI 使用 `r2r network status --json`。指标来源、有效期与部署方法见[跨网段协作与链路诊断](../docs/developer/networking.md)。

## ROS 2 请求与时间坐标接口

Python 原语使用 `self.ros_bridge(endpoint="default")`；C++ 原语包含 `<r2r/ros.hpp>` 后使用 `ctx.ros_bridge()`。`call_service()` / `send_goal()` 返回请求句柄，可查询状态、反馈、取消和结果。`RosProvider` 将原语处理函数暴露为 ROS Service/Action，业务处理在原语线程执行。

桥客户端还提供受管 `publisher()` / `subscriber()`、`clock()`、`lookup_transform()` 和按采集时间变换的 `transform_point()`。Python `r2r.ros_contracts` 提供 `QoS`、`Stamp`、`TimeAligner`；C++ 对应 `RosQoS`、`RosStamp`、`RosTimeAligner`。这些接口按需创建资源，普通原语继续使用现有执行路径。

配置、完整示例及兼容边界见 [ROS 桥接接口手册](../ros2/services-actions.md)。

## 对话仲裁与交互

图内对话仲裁通过显式 `arbitration_protocol: r2r.arbitration.v2` 启用。
`r2r.arbitration.intent/clarify/wait` 生成决定草案，调用层自动附加冻结的身份与修订号。

`SessionClient.arbitration_describe()` 和 `conversation_*()` 查询能力、补充输入并记录输出回执。部署配置与完整示例见[上下文对话仲裁](../../docs/developer-guide/tasks/conversational-arbitration.md)。

### HTTP 交互客户端

`InteractionClient` 连接部署定义的 `/v1/agents/<name>`，提供 `send()`、非阻塞 `status()` 和 `poll()`、SSE `events()` 迭代器、`receipt()` 和 `cancel()`，无需公开内部会话 ID。可选的 `python -m r2r.interaction_gateway --config ...` 进程负责路由并要求每个客户端携带独立凭据。Unix 套接字只用于本地管理。参见[交互端点](../../docs/developer-guide/tasks/interaction-endpoint.md)。

在 Task YAML 的 `arbitration.model` 中配置端点、模型、`api_key_env`、预算、流式输出和可选的图片根目录，兼容旧命名配置。实际密钥放在 Worker 环境中。网关可根据 `clients: [app]` 生成持久令牌；本机通过 `r2r_cli interaction token app --config /etc/r2r/interaction.json` 读取运行中或上次启动的凭据。

`R2R.Perception.CameraStream` 用 `r2r.msg` 编码并发布 `sensor_msgs/msg/CompressedImage`，`R2R.Perception.CameraObservation` 以有界队列订阅最新帧，仅保存请求的证据。预览和检测可使用 `r2r.camera.camera_topic()` 和 `r2r.msg`。相机发布端和原始 Image 转换需要 `camera` 扩展（OpenCV）；直接观察 JPEG/PNG 不需要。旧 `CameraSnapshot` 服务仍兼容。

### 仲裁器仍是普通原语

`r2r.Arbitrator` 保留基类接口，可声明端口、信号、配置和请求结果契约。像其他常驻原语一样在 `services.<name>` 绑定端口，再通过 `arbitration: {service: <name>, ...}` 启用仲裁。`event.data` 提供事件数据，`context` 提供运行状态。旧 `arbitration.inputs/steps` 仍可用，但会产生 `legacy-arbitration-preparation` 警告。`serve()` 业务结果与仲裁决定分开验证。流端口在动态激活之间保持连接，RPC/Blob 仍按次执行。

### 精简任务配置

标准模型仲裁只需配置 `arbitration.model`；使用 `arbitration.service` 时模型配置位置不变。`event_sources: {speech: {}}` 默认绑定同名事件。单根 v2 仲裁器可从任务的事件源推导路由；显式空列表、多仲裁器和 v1 保留显式路由。`on_intent: true` 默认使用 `step_id` 作为意图名。显式声明 `graph_version: 2`，通过 `model.stream: true` 启用流式文本。只添加 `setup()` 或 `monitor()` 的子类可继承模型仲裁，无需转发或强制调用 `super().setup()`。见[完整任务](../examples/reception_arbitration/compact.yaml)。

### 同级仲裁器

v2 允许任务或工作流在 `arbitrators` 下命名仲裁器，配置 `model` 或复用 `primitive`、`service` 绑定。意图分组通过 `arbiter: <名称>` 指定归属。同一作用域不要混用单个 `arbitration` 和复数形式。

每个仲裁器只能选择、更新和取消自己的意图。显式声明订阅，共享来源需使用不同的整数 `priority`（-1000 到 1000，默认 0），优先级高的先处理，仅在 `unhandled` 时继续传递。生命周期事件归属相应仲裁器。决定串行接纳，历史和任务数据仍共享。

使用 `sessions.arbitration_describe(session_id, scope_path="/task/arbitrators/reception")` 查询单个契约。`/task` 保留聚合契约及 `arbitrators` 路径映射。工作流路径为 `/task/steps/<step_id>`。见[同级示例](../examples/reception_arbitration/peers.yaml)。

### 仲裁器内部检测

重写 `monitor(sample, context)` 运行传感器规则或检测器，返回 `r2r.Detection("visitor", present, {"count": count})`、检测列表或元组，未知时返回 `None`。`arbitration.monitor` 配置输入、条件、采样、稳定性和冷却时间。运行时管理最新帧订阅、事件生成与清理，`arbitrate(event, context)` 契约不变。

`r2r.MonitorSample` 提供消息与源端及接收时间；`r2r.MonitorContext` 提供 `conditions`、`remaining_ms` 和 `cancelled()`。检测与仲裁可能并发，需有界 I/O 和协作取消。超时仅丢弃迟到结果，不强杀 Python 代码。`monitor_status()` 和步骤健康信息提供计数与新鲜度。未声明监测时不启动线程或订阅。

`R2R.Core.ConversationalArbiter` 可用独立 `monitor.model` 限频评估图像条件，主 `arbitration.model` 选择授权意图。外部应用继续使用文本、非阻塞状态和 SSE，无需提交检测结果或内部事件 ID。见[主动监测](../../docs/developer-guide/tasks/interaction-endpoint.md#仲裁器内的主动监测)。旧任务可继续用独立 `R2R.Perception.PresenceEvents`。将 `autostart_client` 设置为应用主体可在收到文本前自主运行，复用既有路由，不重放结果不确定的提交。

## 统一数据源与外部接口

任务的公开输入输出统一在 `data_sources` 声明：`external: input|output|duplex` 控制方向，`type` 使用已注册的标准消息类型。`kind: stream` 按数据源名连接原语端口，`delivery: latest|snapshot` 提供有效上下文采样；事件输入通过 `target: arbitration` 或 `target: arbitrators.<名称>` 自动连接仲裁器。公开仲裁输出使用 `type: r2r_msgs/msg/Json` 与 `target: arbitration`，承载公开文本增量、提交、撤销和输出回执。

`arbiter: <名称>` 自动将步骤声明为意图入口，默认意图名为 `step_id`；单仲裁器同样在 `arbitrators` 中命名并通过该名称引用。单个 action/service 可直接写在入口步骤中，多步流程使用已有的 `steps` 结构。`on_intent` 仍支持显式别名。服务和步骤共用现有的参数、端口、能力契约及设备授权。

SDK 提供 `InteractionClient.ports()/write()/read()`，HTTP 对应 `/ports`、`/inputs`、`/outputs`，同机管理接口为 `SessionClient.io()` / Daemon `session_io`。权限、标准消息封装、游标与缓存容量参见项目手册 `docs/developer-guide/tasks/interaction-endpoint.md`。示例使用 `examples/reception_arbitration/compact.yaml` 和 `peers.yaml`；较早示例继续用于兼容验证。

## 能力目录与 Harness

```python
from r2r import CapabilityClient, SessionClient
from r2r.harness import export_catalog, export_trace, evaluate_trace

catalog = export_catalog(CapabilityClient())
trace = export_trace(SessionClient(), session_id)  # 默认元数据，固定 journal 水位
assessment = evaluate_trace(trace, expected_status='COMPLETED')
```

`CapabilityClient.catalog()` 查询 `r2r.capability.v1` 统一契约，支持 `node_uid`、`session_id` 和 `scope_path`。`SessionClient.trace()` 支持 `after`、`limit`、`through`、`include_data`，单页最多 128 项；完整导出由 `export_trace()` 完成。运行中的快照、日志缺口和未确认停止会使 `complete` 保持 false。`include_data=True` 读取已有日志载荷，未录制的数据需单独采集。

命令行：`python -m r2r.harness capabilities`、`python -m r2r.harness trace SESSION --out trace.json`、`python -m r2r.harness evaluate trace.json`。全局 `--socket`、`--token` 放在子命令之前，`--out` 新建文件而不覆盖已有文件。离线评测只做证据断言，不连接模型或重放动作。

### 原生 Topic 发送反压

普通 Topic 默认使用 `drop` 策略，适合允许更新覆盖旧帧的实时数据流。需要发送队列
反压的发布端在首次发布前声明：

```python
self.advertise("robot/command", "block")
self.publish("robot/command", {"data": "start"}, "std_msgs/msg/String")
```

后续发布复用该策略，步骤结束时释放发布端。同一发布端重复声明相同策略是幂等的，
更换策略会报错。`block` 在发送队列拥塞时等待队列腾出空间；消费者仍需及时读取，
接收队列继续执行容量限制和溢出策略。发布成功表示本地提交完成，业务执行结果
通过应用回执或 Service/Action 确认。C++ 使用相同的 `ctx.advertise(topic, "block")`。

管理客户端支持 `url="ws://host:port"`。从源码安装时，在运行时源码根目录执行 `python3 -m pip install './python_sdk[websocket]'` 后，`TaskClient`、`SessionClient` 等客户端可直接连接远端节点，每个操作只发送一次。完整代码见 `examples/reentrant_segmentation/client.py`。
