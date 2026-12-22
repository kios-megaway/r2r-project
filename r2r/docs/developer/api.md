# 开发者接口

本文是 R2R 0.8.0 的公共 SDK 接入参考。Python 请求原语推荐使用 `R2RPrimitiveBase` 与 `serve(request, context)`，按需实现 `configure/setup/teardown`；持续采集和自定义流程保留 `execute()`，仲裁使用 `arbitrate()`。无状态函数可通过 `request_handler=True` 和显式 `request_schema` 复用请求与结果契约。六字段完整 spec 仍为必填。应用开发者通过以下客户端管理已有运行时。客户端复用现有 Daemon 命令，服务调用继续由任务中的 step 组织。

C++ Native 请求原语使用 `r2r::Primitive` 与 `serve(const Json&, InvocationContext&)`，同样支持共享服务、仲裁、取消和 `StepClient` 生命周期管理。通过 `r2r new primitive ... --lang cpp --service` 创建；完整映射见[Python 与 C++ 请求原语](native-handlers.md)。

## 安装与首次运行

从 R2R 仓库根目录执行，使用与项目要求匹配的 Python 环境：

```bash
python -m pip install ./python_sdk
# 二进制按项目构建说明生成。这里只启动已有构建：
build-e2e/bin/r2r_daemon examples/multi_task_runtime/config/node.yaml
```

另开终端运行：

```bash
python examples/developer_api/run_demo.py --socket /tmp/r2r_multitask.sock
python examples/developer_api/run_demo.py --socket /tmp/r2r_multitask.sock --task policy_service
```

示例使用 JSON mock 模型，包含普通调用和 service 调用，无需相机、麦克风、GPU 或模型框架。安装的 Python 包仅包含 SDK；Daemon、Worker、`r2r_py` 和模型依赖由运行时单独提供。SDK 管理客户端默认使用标准库连接本机 Unix Socket；传入 `url` 后使用可选 WebSocket 依赖连接远端节点，任务管理、状态查询和错误处理共用同一套客户端方法。

## 公共入口

| 客户端 | 方法 | 用途 |
|---|---|---|
| `CapabilityClient` | `primitives(warm=False)`、`describe(primitive_id)`、`export()`、`lock(plan)`、`nodes()`、`status()` | 查询原语契约、导出完整声明和生成版本锁定计划 |
| `TaskClient` | `list()`、`get(task_id)`、`validate(plan)`、`register(plan)`、`load(source)`、`reload()`、`remove(task_id)` | 管理任务定义 |
| `TaskClient` | `run(task_id, params=None, *, expected=None, debug=None, run_request_id=None)`、`lookup_run(run_request_id)` | 启动会话、按持久化启动身份查询原回执 |
| `SessionClient` | `list(limit=20)`、`get(session_id)`、`steps(session_id)`、`inspect(session_id)`、`snapshot(session_id)` | 查询运行状态、实例关系和带游标的执行快照 |
| `SessionClient` | `events(session_id, after=0, limit=100)`、`logs(session_id)`、`watch(session_id)`、`wait(session_id)` | 分页观测、读取调试日志和等待会话终态 |
| `SessionClient` | `debug(session_id)`、`pause(session_id)`、`resume(session_id)`、`step(session_id)`、`breakpoints(session_id, step_ids)` | 查询调试状态、暂停、继续、单步和设置断点 |
| `SessionClient` | `payload(session_id, cursor)`、`artifact(artifact_id)`、`stream_sample(session_id, step_id, port)` | 分段读取大事件、Blob 和按需采集输出流样本 |
| `SessionClient` | `capture_channels(session_id)`、`capture_start(...)`、`capture_list()`、`capture_status(capture_id)`、`capture_stop(capture_id)`、`capture_read(capture_id)`、`capture_data(capture_id)`、`capture_export(capture_id, destination=None)`、`capture_delete(capture_id)` | 枚举通道、持续有界抓取、读取和导出记录 |
| `SessionClient` | `send_event(session_id, source, data)`、`cancel(session_id, force=False)` | 动态输入和定向取消 |
| `SessionClient` | `device_actions()`、`query_device(activation_id)`、`reconcile_device(activation_id, receipt)` | 查看设备动作账本并提交真实控制器回执 |
| `ResourceClient` | `import_package(source)`、`list()`、`get(package_id)` | 安装、分页查询节点本地不可变资源包 |
| `StepClient` | `get()`、`children()`、`configure(config, expected=state)`、`bind_resource(field, package_id, expected=state)`、`restart(expected=state)`、`wait(operation_id)` | 查询实例关系、暂存配置及在空闲边界重启 Python/Native 常驻实例 |
| `DaemonClient` | `scheduler_status(offset=0, limit=64)`、`network_status()`、`resource_snapshot(...)`、`call(command, params)` | 查询缓存网络状态、按需采样运行资源和调用高级命令 |

表格列出公共方法及常用参数；连接参数、分页选项和并发控制参数可按下文及对应专题设置。所有客户端接收 `socket_path` 或 `url`、可选 `token` 和 `timeout`。传入 `url` 时使用 WebSocket，省略时保持本地 Socket 行为。`DaemonClient` 默认超时为 3 秒，`TaskClient` 和 `CapabilityClient` 为 60 秒，`ResourceClient` 为 300 秒；其余客户端沿用 3 秒默认值。长轮询中的单次请求仍受连接超时约束。

查询原语目录默认返回部分未解析条目，`describe()` 解析目标原语；`warm=True` 和 `export()` 会解析整个目录，可能加载较多依赖。

`device_actions()` 返回本节点动作账本，不是 USB 硬件发现服务。任务中的逻辑设备身份由部署约定；模型能否加载、设备能否打开由实际实例状态确认。

## 通过 WebSocket 接入

从源码安装时，在运行时源码根目录执行以下命令启用可选依赖。发行包已通过 `setup.sh` 安装 SDK 时，在包根目录执行 `./venv/bin/python -m pip install 'websockets>=12'` 即可补齐传输依赖，远端程序使用同一组管理客户端：

```bash
python3 -m pip install './python_sdk[websocket]'
```

```python
from r2r import TaskClient, SessionClient, DaemonClient

options = dict(url='ws://127.0.0.1:30928', timeout=60)
receipt = TaskClient(**options).run('registered_task_id')
session_id = receipt['session_id']  # 保存回执，重连后用该身份继续查询。
report = SessionClient(**options).wait(session_id, timeout=300)
print(report['summary']['status'])
print(DaemonClient(**options).scheduler_status())
```

启用接入鉴权时，通过 `token`、`R2R_LOCAL_TOKEN` 或令牌文件提供节点凭据。WebSocket 模式按 URL 查找自动令牌文件，不读取默认 Socket 对应的凭据。支持 `ws://` 和 `wss://`，由 `websockets>=12` 完成协议握手和 TLS 校验。每次调用独立建立连接，按 `request_id` 接收最终回执，忽略异步通知及其他请求的响应。命令失败保留 `DaemonError.code`、`details` 和 `retryable`，传输异常直接抛出，不自动重发操作。

`watch()` 和 `wait()` 仍通过带游标的查询实现观察；它们不是永久订阅连接。图像、掩码和其他持续业务数据使用 Stream，管理接口用于任务控制、事件提交和有界查询。完整示例见[可重入分割案例](../../examples/reentrant_segmentation/README.md)。

## 校验、注册与执行

```python
from r2r import TaskClient, SessionClient

connection = {"socket_path": "/tmp/r2r_multitask.sock"}
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)
plan = tasks.get("policy_once")["task"]["plan"]
validation = tasks.validate(plan)
if not validation["valid"]:
    raise ValueError(validation["issues"])

running = tasks.run("policy_once")
session_id = running["session_id"]
report = sessions.wait(session_id, timeout=30)
if report["summary"]["status"] == "COMPLETED":
    page = sessions.events(session_id)
    print(page["events"])
```

`validate()` 返回 `valid` 和 `issues`，命令执行成功并不表示计划合法。`wait()` 返回所有终态报告，失败通过 `summary.status == "FAILED"` 表达。超时抛出 `TimeoutError` 并保留原执行。

`register()` 省略 plan ID 时生成 UUID，不修改调用方对象。`load()`、`reload()`、`register()` 和 `remove()` 使用注册表 revision 检测竞争，可用 `expected=tasks.list()` 提交已读取的版本。任务启动后使用捕获的定义，后续编辑不改变正在执行的会话。

永久任务保存在节点配置的任务目录，然后 `reload()`；运行时注册不自动写回配置，重载可能覆盖未保存的内联任务。当前没有 `persist=True`、任务发布数据库或自动回滚 API。

## 会话生命周期

普通 DAG 会话的自然结束由编译时生成的有限步骤终止条件决定。有限任务的终止条件全部完成或按控制流跳过后，会话进入 `COMPLETED`，并收束其后台步骤。`background: true` 步骤不计入这些条件。

全部步骤均为 `background` 的常驻会话持续保持活动，直至显式取消、失败终止或运行时关闭。编译完成、计划派发、启动信号、资源就绪和单次推理请求完成各自表示不同阶段，均不结束该会话。`COMPILATION_COMPLETED` 表示编译完成；使用自动 `operations` 的任务通过 `goal_status.ready` 判断是否可以接收请求，请求终态通过带 `request_id` 的 `goal_status` 查询。

常驻会话应由应用保存 `session_id`，复用同一会话提交请求，并在使用结束后调用 `cancel`。`SessionClient.wait()` 用于等待会话终态，不用于等待常驻服务就绪。

## 动态输入与运行快照

对接待仲裁任务，先查询实际事件源再输入：

```python
snapshot = sessions.inspect(session_id)
print(snapshot["data_sources"])
print(snapshot["services"])
print(snapshot["arbitration"])

receipt = sessions.send_event(
    session_id,
    source="visitor_speech",
    data={"text": "先介绍公司，再来一杯咖啡"},
    event_id="speech_001",
    event_type="speech.final",
    correlation={"turn_id": "turn_1"},
)
print(receipt)  # accepted / duplicate / sequence
```

`inspect()` 返回活动仲裁会话的事件源契约、缓冲数量、服务绑定、队列数量及仲裁上下文快照。快照包含观测时间，表示最近一次调度循环的状态。普通任务和历史会话也可查询 `steps`；没有活动仲裁时 `arbitration` 为 null，数据源和服务映射为空。`live` 表示调度器还保留该活动会话，与具体设备是否已经释放是不同信息。

输入事件使用小型 JSON 对象，最多 60000 字节。图像、音频和大数组沿用 Blob/Stream 通道，在事件中传引用。省略 `event_id` 时 SDK 自动生成；需要手动重试时显式保存同一个 ID 及完整 envelope，包括显式时间戳。相同 ID 的不同数据会被拒绝。接纳只表示进入任务，不表示仲裁和物理动作已经完成。

## 分页与断线恢复

```python
cursor = 0
for page in sessions.watch(session_id, after=cursor, timeout=60):
    if page["gap"]:
        snapshot = sessions.get(session_id)
        # 对照快照重新同步 UI；本页不是完整历史。
    for event in page["events"]:
        print(event)
    cursor = page["next_cursor"]
    # 将 cursor 存入应用状态。重新连接时传给 after。
```

`watch()` 是有界分页轮询，每次返回事件页，没有另建订阅线程或持久消息代理。默认轮询间隔 0.25 秒。`events()` 的 `limit` 为 1—1000；返回 `events`、`after`、`next_cursor`、`has_more`、`gap`、`first_cursor` 和 `total`。

每条日志的 `journal_cursor` 是该会话本地日志的序号，和输入事件的 `sequence`、`event_id` 不同。调用方只需保存 `next_cursor`。内存保留最近 2000 条事件，开启持久化时，较老区间按需从 JSONL 回读；缺失或损坏区间返回 `gap=true`。历史 JSONL 通过流式读取分页，读取旧日志需要扫描文件，适合控制状态观测。单页按事件数量与约 2 MiB 载荷上限截断；超过 1 MiB 的单条记录返回 `payload_omitted=true` 及定位字段。完整事件可通过 `SessionClient.payload()` 分段读取。

超出当前日志末尾的游标返回 `INVALID_ARGUMENT`，不会自动回退并重放事件。`watch()` 在终态后排空当时已到达的尾部日志；会话终态不保证设备清理完成，迟到日志仍可用下一次 `events()` 获取。

Studio 可通过 WebSocket 调用同一个 `session_events` 命令，保存同一游标。已有 `task_log` 推送继续兼容，日志推送不承担可靠状态同步，断线恢复以会话快照和游标页为准。启用鉴权时，连接需先发送带有效令牌的命令才接收后续日志；各管理命令仍逐次鉴权。慢连接日志队列达到上限时跳过日志，防止无限积压。

CLI 复用同一入口：`session <id>` 查看报告，`session <id> inspect` 查询运行快照，`session <id> events [after] [limit]` 读取游标页。

## 配置和资源切换

```python
from r2r import ResourceClient, StepClient

resources = ResourceClient(**connection)
package = resources.import_package("/opt/r2r/uploads/policy")
step = StepClient(session_id, "vla", **connection)
state = step.get()
config = dict(state["config"])
config["weights"] = package["reference"]
config["device"] = "cpu"
# 一个完整配置可以同时提交多个资源字段和普通字段，统一校验、只重启一次。
staged = step.configure(config, expected=state)
operation = step.restart(expected=staged["state"])
applied = step.wait(operation["operation"]["operation_id"], timeout=120)
```

配置字段必须在 `config_schema` 中声明。`step_id` 定位实际常驻拥有者实例。Python 与 C++ Native 的托管常驻实例使用相同的 `StepClient` / `step_*` 管理协议，以及实例身份、配置修订号和 generation 检查。配置先暂存，显式重启等待当前调用收束，再按 `teardown → configure → setup` 应用新配置；初始化失败后保留管理入口供修复。有限步骤提供状态查询和初始化配置，运行中的业务调用继续按其既有执行与取消约定处理。具体能力通过 `StepClient.get()` 返回的 `capabilities` 判断。

资源导入读取 Daemon 所在机器的已有资源目录。跨机器先通过部署工具上传，不把客户端本地路径当成远端路径。资源包不可变并使用内容摘要身份，当前不自动分发或清理资源包。

## 错误、鉴权和取消

```python
from r2r import DaemonError

try:
    report = sessions.get(session_id)
except DaemonError as error:
    print(error.code, error.details)
    # error.retryable 是服务端提示，不触发 SDK 自动重试。
```

`StepManagementError` 与 `DaemonError` 指向同一种异常，原有捕获方式继续有效。操作失败使用统一 response envelope，校验结果、任务失败和网络异常分别处理。

启用 `local_auth` 时，新管理命令、会话查询、设备动作查询、原语目录和计划校验需要 `params.__token`。SDK 按显式 `token` 连接参数、`R2R_LOCAL_TOKEN`、`R2R_LOCAL_TOKEN_FILE`、当前用户与 Socket 对应的令牌文件这一顺序读取并注入。自动发现要求普通文件由当前用户持有，且组用户与其他用户均无访问权限。显式 `token=""` 可用于无凭据接入测试；Daemon 重启后，自动发现会在下一次请求读取更新的令牌。原有只读接口的接入方应同步提供令牌；`status` 和节点概要保持现有行为。安全策略按命令校验，不能把曾经提供过令牌理解为后续命令免鉴权。

任务启动、事件提交、配置、重启和取消均只发送一次。`cancel(session_id)` 为协作取消；再次取消可能升级强杀，`force=True` 显式强杀 Worker。取消应答或会话 CANCELLED 均不能替代硬件停止回执。设备核对仅提交真实控制器回执，不自动恢复或重放原动作。Job 会话使用已有 `job_stop`，避免被重启策略重新拉起。

取消跨节点有限任务后，`sessions.get(session_id)['summary']['stop_confirmation']` 会显示停止确认状态：`PENDING` 表示协调器正在查询参与节点，`CONFIRMED` 表示各节点均已关闭该会话的执行入口且原语调用已退出，`UNKNOWN` 表示有节点未在确认窗口内提供证据。`sessions.watch()` 会继续等待 `SESSION_STOP_CONFIRMATION` 事件；`sessions.wait()` 仍在会话进入 `CANCELLED` 后返回。停止确认只覆盖 R2R 调度的原语调用，硬件状态仍以控制器回执为准。

## 高级接口与演进

服务继续作为任务中的常驻定义，调用使用 service step；公开 SDK 不提供第二套任务外 `service.call()`。仲裁恢复继续依赖原语决策、已定义子流程和控制器回执，不提供绕过这些机制的任意恢复按钮。高级 Job、集群、文件传输和信号命令通过 `DaemonClient.call()` 或 CLI 使用。

公共协议沿用 `r2r.api.request.v1` / `r2r.api.response.v1`。旧命令兼容保留，新开发使用 `TaskClient.run(task_id)`；旧 `summary.task_name` 保存的是任务注册 ID。R2R 原创代码采用 Apache-2.0。源码及 SDK 发布检查使用 `python3 packaging/check_developer_release.py --strict`，完整原生分发另外核对依赖许可。

会话事件页的机器可读契约位于 [session-events-v1.schema.json](../../schemas/session-events-v1.schema.json)，字段指向 response 的 `data`，不包含外层 envelope。

## 组合步骤的递归查询

`StepClient.get()` 支持普通子流程、组合服务调用及已激活的意图活动，返回公开 `interface`、`kind`、`parent_step_id`、直接 `children` 和 `capabilities`。`StepClient.children()` 查询直接内部执行步骤，叶子返回空清单。意图活动使用完成／状态事件中的 `instance_id` 查询。组合状态沿用调度器与会话日志，不建立独立 Worker；组合体不支持实例配置或整体重启，修改命令明确返回 `UNSUPPORTED_OPERATION`，应进入内部管理实际常驻资源拥有者。接口定义复用 `request_schema`、`result_channels`，普通子流程将输入值放在 `context`，组合服务调用仍使用 `request`。

## 在线调试

`TaskClient.run(debug=...)` 显式启用断点、暂停、单步和继续执行。状态快照、断线续读、持久化启动去重和数据采样的完整契约见[在线调试与执行追踪](debugging.md)。普通模式不启用调试采集。

多通道抓包使用 `SessionClient.capture_start/status/stop/read/data/list/export/delete`，包含同采集端时间轴、SHA-256 校验和分段导出，详见[数据通道抓包](channel-capture.md)。

原语完整契约、AI Coding 离线上下文、计划锁定、Worker 启动约束和 RPC 认证边界见 [原语契约与可信执行](contracts-and-trust.md)。`CapabilityClient.export()` 返回完整声明快照；`python -m r2r.contracts` 提供离线导出、锁定及兼容性审查。

## 运行资源监控

`DaemonClient.resource_snapshot(session_id="", step_id="", node_uid="", offset=0, limit=256)` 返回 `r2r.runtime.resources.v1` 快照，通过 Unix Socket 与 WebSocket 使用相同的 `resource_snapshot` 命令。采样按需进行，同一节点至少间隔 1 秒，SDK、CLI 与 Studio 共享缓存。步骤通过所属 Worker 关联进程资源，首次速率采样、无法归属的步骤及驱动未提供的指标返回 `null`。`r2r top`（别名 `htop`）使用同一入口，完整口径见[运行资源监控](resource-monitoring.md)。

## 调度画像

`DaemonClient.scheduler_status(offset=0, limit=64)` 返回 `r2r.scheduler.profiles.v1`，CLI 对应 `scheduler status --json`，WebSocket 使用 `scheduler_status` 命令。查询需要管理鉴权，分页返回原语、执行环境、契约、有效样本数、执行耗时预测及样本年龄，同时明确自动副本和状态同步的接入状态。当前画像用于有限 Worker 调用的竞价调整，完整配置与实现范围见[调度、副本与状态同步](scheduling-runtime.md)。

`scheduler_status` 的 `replica_pools` 还提供显式启用服务的成员、分片归属、快照版本和增量游标。`DaemonClient.scheduler_migrate(session_id=..., service_id=..., affinity_key=..., target_replica=...)` 对应 WebSocket 命令 `scheduler_migrate`，CLI 使用 `scheduler migrate <session> <service> <affinity_key> <target_replica>`。迁移要求分片与目标实例空闲，目标导入快照并确认后返回 `owner`、`version` 和 `epoch`。分片状态通过 `export_state(context)`／`import_state(state, context)` 交接，共享可合并状态增加 `export_delta(context)`／`merge_state(delta, context)`，完整声明、示例与一致性边界见上述运行时指南。

对声明了 `scheduling.stream.processing` 的连续服务，可调用 `DaemonClient.scheduler_route_stream(session_id=..., service_id=..., target_replica=...)` 将后续帧固定到 READY 副本的 `step_id`；将 `target_replica` 设为 `None` 可恢复池化。此命令与按 `affinity_key` 迁移状态分片的 `scheduler_migrate` 语义不同。返回的 generation 是路由申请代际；通过 `scheduler_status` 观察 `topology_committed` 与汇总成员的 `stream_drained_generation`，确认代际提交和旧在途帧结算。排空字段不表示下游已确认输出。

## 网络诊断

`DaemonClient.network_status()` 返回 `r2r.network.v1` 缓存快照，通过 Unix Socket 与 WebSocket 使用相同的 `network_status` 命令。Studio runtime bridge 对应 `network` 命令、空参数对象。字段与部署示例见[跨网段协作与链路诊断](networking.md)。


## ROS 2 请求与时间坐标接口

Python 原语使用 `self.ros_bridge(endpoint="default")`；C++ 原语包含 `<r2r/ros.hpp>` 后使用 `ctx.ros_bridge()`。`call_service()` / `send_goal()` 返回请求句柄，可查询状态、反馈、取消和结果。`RosProvider` 将原语处理函数暴露为 ROS Service/Action，业务处理在原语线程执行。

桥客户端还提供受管 `publisher()` / `subscriber()`、`clock()`、`lookup_transform()` 和按采集时间变换的 `transform_point()`。Python `r2r.ros_contracts` 提供 `QoS`、`Stamp`、`TimeAligner`；C++ 对应 `RosQoS`、`RosStamp`、`RosTimeAligner`。这些接口按需创建资源，普通原语继续使用现有执行路径。

配置、完整示例及兼容边界见 [ROS 桥接接口手册](../../ros2/services-actions.md)。


## 对话仲裁接口（当前源码）

`SessionClient` 提供以下命令的同名方法，沿用已有本地接入鉴权。v2 仲裁器继续使用 `arbitrate(event, context)`，调用层自动附加冻结的响应身份。

| 命令 | 参数 | 返回内容 |
| --- | --- | --- |
| `arbitration_describe` | `session_id, scope_path='/task', after='', limit=64, details=True` | 静态能力契约、整份契约摘要及 `total/next_after/complete` |
| `conversation_snapshot` | `session_id, scope_path='/task'` | 当前匿名会话身份、修订号、近期对话、待澄清草案和输出状态 |
| `conversation_events` | `session_id, after=0, limit=100` | 有界记录页、`next_cursor/first_cursor/last_cursor/truncated/has_more` |
| `conversation_reply` | `session_id, source, text, event_id, clarification_id?` | 外部输入接纳和幂等结果，迟到澄清回复可被拒绝 |
| `conversation_output_receipt` | `session_id, output_id, status` | 同一输出身份的状态，终态不可回退 |
| `conversation_reset` | `session_id, request_id, expected_input_revision` | 带版本前提的对话重置结果，保留执行及未知输出状态 |

能力查询 `limit` 为 1..128，对话记录查询 `limit` 为 1..256。`contract_sha256` 覆盖原始完整契约，分页元数据和页内容不构成另一份静态契约。身份冲突、非法游标和未知作用域返回明确错误。

协议文件位于 [`schemas/arbitration-v2.schema.json`](../../schemas/arbitration-v2.schema.json)。配置、Python/C++ 示例和语音服务契约见[上下文对话仲裁](../../../docs/developer-guide/tasks/conversational-arbitration.md)。新增接口随本次源码提供，既有 0.7.5 ZIP 需要重新构建后才能使用。

## Memory 会话历史

`from r2r import MemoryClient, Memory, MemoryConflict, MemoryCommitUnknown` 提供 Daemon 统一持久化的 LLM 历史。托管 Python 原语使用 `self.memory(key='default', shared=None, **limits)`，C++ 使用 `ctx.memory(key, shared, limits)`，无需声明任务资源。默认 namespace 为 `session/<session_id>/step/<step_id>`，显式共享使用 `session/<session_id>/shared/<name>`。业务层也可自行指定跨任务 namespace。

`MemoryClient` 继承 `DaemonClient` 的 `socket_path/token/timeout`，默认超时 10 秒，自动读取托管环境中的 `R2R_DAEMON_SOCKET/R2R_LOCAL_TOKEN_FILE`，可选 `node` 指定唯一权威节点。部署端也可通过 `R2R_MEMORY_NODE` 统一指定目标。跨节点访问要求双方启用集群鉴权，失败时不回退本地写入。

| Python API | 返回或作用 |
| --- | --- |
| `conversation(namespace, key='default', **limits)` | 创建或打开并返回 `Memory` 句柄 |
| `list(namespace, offset=0, limit=100)` | `entries/has_more/next_offset`，上限 256 条 |
| `stats()` | 当前有效会话数、历史字节数与节点额度 |
| `gc()` | 清理到期记录，返回 `removed` |
| `Memory.open(**limits)`、`snapshot()` | 当前版本快照，已存在会话保持原 limits 和 TTL |
| `append(messages, expected=..., request_id=..., metadata=None)` | 原子追加一轮，返回提交收据 |
| `replace(messages, expected=..., request_id=..., metadata=None)` | 原子替换为一个摘要或导入轮次 |
| `clear(expected=..., request_id=...)` | 清空历史，保留世代及收据 |
| `delete(expected=...)` | 删除历史及收据，返回 `deleted/memory_id` |
| `Memory.messages(snapshot, max_bytes=131072, system=None)` | 最近完整轮次的标准消息数组，UTF-8 JSON 字节预算 |
| `run(content, complete, request_id=None, system=None, max_context_bytes=131072, cancelled=None)` | Python 便捷调用，执行一次模型回调后原子保存用户消息与 assistant 回复 |

SDK 经既有 Unix Socket 命令 `memory` 访问；WebSocket 与 CLI 使用相同参数。公共参数为 `action`、按需指定的 `namespace/key/node` 和鉴权 `__token`。读写历史时必须提供 namespace/key。具体操作字段如下：

| `action` | 附加参数 |
| --- | --- |
| `open` | `ttl_seconds=86400`、`max_turns=128`、`max_bytes=1048576` |
| `read` | 无 |
| `append/replace` | `memory_id`、`expected_revision`、`request_id`、`messages`、可选对象 `metadata` |
| `clear` | `memory_id`、`expected_revision`、`request_id` |
| `delete` | `memory_id`、`expected_revision` |
| `list` | `namespace`、`offset=0`、`limit=100` |
| `stats/gc` | 无 |

namespace/key/request_id 各为 1 至 256 UTF-8 字节，不含 NUL 或制表、换行分隔符。单次请求最多 2 MiB，一轮包含 1 至 256 条消息，metadata 最多 16 KiB。创建参数范围为 TTL 1 至 31536000 秒、max_turns 1 至 1024、max_bytes 1024 至 2097152。节点限制为 1024 个会话和 256 MiB 历史，每个会话保存最多 4096 条修改收据。容量耗尽不自动丢弃原历史。

快照使用 `schema_version=r2r.memory.v1`，含 `memory_id/revision/turns/bytes/max_turns/max_bytes/updated_at_ms/expires_at_ms`。`turns[]` 含 `messages/metadata/request_id/created_at_ms`。消息角色为 `system/developer/user/assistant/tool`，content 为文本、多模态 parts 数组或 assistant 的 null，支持工具调用关联字段。提交收据含 `memory_id/revision/duplicate/turn_count/bytes/expires_at_ms`。

写操作同时验证世代和 revision。相同修改 ID 和相同参数返回原收据，不重复写入；相同 ID 携带不同参数返回 `MEMORY_IDENTITY_CONFLICT`。其他错误码包括 `INVALID_ARGUMENT`、`MEMORY_CONFLICT`、`MEMORY_NOT_FOUND`、`MEMORY_EXPIRED`、`MEMORY_LIMIT`、`MEMORY_STORAGE`、`MEMORY_UNAVAILABLE`、`UNAUTHORIZED`。`run()` 将过时快照转换为 `MemoryConflict`；写响应丢失时保留原始修改并抛出 `MemoryCommitUnknown`，其 `retry()` 只重提该修改，不再次调用模型。

TTL 按创建或成功的新历史修改刷新，读取与重复提交不刷新。删除、到期清理及重建会改变世代，旧快照不能写入。Memory 不保存模型凭据，不自动执行模型请求、摘要、设备动作或仲裁授权。完整数据流、C++ 示例及部署管理见 [LLM 会话 Memory](../../../docs/developer-guide/primitives/memory.md)。

## Standard perception and autonomous arbitration

`R2R.Perception.CameraStream@0.1.0` publishes ordinary
`sensor_msgs/msg/CompressedImage` messages using existing R2RM/CDR transport.
`header.stamp` is the source time and `header.frame_id` is the optical coordinate
frame, not a per-image sequence. Previews, detectors and observation services use
the same message; camera sources do not create arbitration evidence identifiers.

`R2R.Perception.CameraObservation@0.1.0` subscribes to CompressedImage, or Image
when configured, using a bounded latest-frame queue. Only `snapshot` requests
persist evidence and allocate sample identity/checksums. Raw RGB/BGR/mono/RGBA/BGRA
conversion uses optional OpenCV on the observation node. Compressed JPEG/PNG does
not require OpenCV there. Camera and observer nodes exchange image bytes over
pub/sub; only the observer and model adapter share `image_root`.

The standalone Python SDK includes the same `r2r.msg` codec and built-in message
definitions as the Worker runtime. No ROS installation is needed to use them.
Legacy camera-frame helpers remain compatibility adapters rather than the
producer's default wire format.

### Ordinary primitive capabilities on arbitrators

`r2r.Arbitrator` inherits `R2RPrimitiveBase`. Custom parameters, `config_schema`,
lifecycle hooks, resource management, typed pub/sub, Stream ports, signals and
custom `serve()` remain available. Declare the instance under Task `services`
using ordinary `inputs`, `outputs`, `waits`, `emits`, and `depends_on` bindings,
then reference it with `arbitration.service`. The same service-binding compiler
is used for Python/C++ and non-arbitrated tasks.

`services.<name>.inputs` wires ordinary primitive ports. New tasks read trigger
payloads from `event.data`, use the runtime-maintained `context`, and configure
authorized observations for on-demand evidence. Legacy `arbitration.inputs` and
`arbitration.steps` retain their preparation behavior; `validate_plan` emits
`legacy-arbitration-preparation` warnings without rewriting the task. Port mappings retain object, positional-array and `{port, var}`
array forms. Arbitrated Stream bindings are session-stable so a resident owner
can communicate with later dynamic activations without restarting. New stream
consumers receive live data, not automatic history replay. RPC/Blob keeps its
existing execution/dependency semantics, rather than becoming a resident stream.

`serve()` follows `request_schema` and `result_channels`; `arbitrate()` follows
its separate decision protocol. Overriding `serve()` does not require forwarding
business operations to the arbitrator base class. If it replaces the default
`monitor.status` handler, monitor status remains accessible through
`monitor_status()` and step lifecycle health. See the
[shared binding example](../../../docs/developer-guide/tasks/interaction-endpoint.md#仲裁是原语的可选能力).

### Compact arbitration authoring

Use `arbitration.model` for endpoint/model settings, including when a custom
model-capable primitive is bound through `arbitration.service`. The compiler
passes settings to the service owner; duplicate `params.model/profile` settings
are rejected. A shared service must have one consistent model configuration.

`event_sources: {speech: {}}` defaults to `kind: event, binding: speech`.
A single root v2 arbitrator may omit its `event_sources` to subscribe to the
Task's declared event-delivery sources. Explicit `[]`, multiple arbiters, local
scopes and v1 keep explicit routing; latest/snapshot sources are not inferred.
`on_intent: true` expands to `[step_id]`; alias lists remain supported.
Keep `graph_version: 2` explicit. Standard model arbitration needs no custom
primitive, preparation graph, or per-task protocol prompt.

The defaults are a 5000 ms arbitration timeout, `on_error: hold`, insert/resume/hold
transition and `resume.mode: after_step`. Model requests default to 2000 ms;
streaming remains opt-in. An `r2r.Arbitrator` subclass that overrides `setup()`
can use inherited model arbitration without calling `super().setup()`; the model
adapter is initialized lazily and reused.

### Named peer arbitrators

Graph version 2 accepts `arbitrators: {reception: {...}, guide: {...}}` at task or
workflow scope. Each intent entry declares `arbiter: reception` or `arbiter: guide`.
Bindings support the same model, primitive, resident service, observation,
interaction and monitor configuration as the single-arbitrator form. All named
bindings require v2 arbitration primitives; each scope allows 1..16 bindings.
`arbitration` and `arbitrators` are mutually exclusive in one scope.
Local-only bindings do not require a dummy root arbitrator in graph version 2.
Named-arbitrator scopes stay active after initialization until cancelled, replaced
or their session ends; use ordinary groups for finite work that returns immediately.

Subscriptions are explicit. For a shared event source, configure distinct integer
`priority` values in -1000..1000 (default 0). Greater values run first; only
`unhandled` advances to the next peer, then outer scopes. Inner scopes retain
precedence. Lifecycle events go to the owning peer. Peers share ordinary scope
transitions and resource accounting with sequential decision admission.

`arbitration_describe(..., scope_path="/task/arbitrators/<name>")` returns the
peer's filtered contract; `/task` returns the aggregate with `arbitrators` mapping
names to contract paths. Nested paths append `/arbitrators/<name>` to the workflow
path. Business paths stay unchanged. Model contexts filter `contract.intents`,
`allowed_intents` and controlled activity views; sibling intent selection, update
and cancellation are rejected. Conversation history and task data remain shared.
Peer `ARBITRATION_ERROR` records include `arbiter` and `scope_path` alongside the
physical `scope`. No SDK method or custom primitive signature changes are needed.

### Integrated arbitrator monitoring

Python v2 arbitrators may subclass `r2r.Arbitrator` and implement
`monitor(sample, context)` alongside `arbitrate(event, context)`. The SDK infers
these capabilities; no extra detector primitive, detector event schema or manual
subscription lifecycle is required. Task YAML binds standard typed topics and
named conditions in `arbitration.monitor`. The runtime starts subscriptions after
`setup()` and closes the monitor before `teardown()`.

| Internal interface | Contract |
| --- | --- |
| `monitor(sample, context)` | Return a `r2r.Detection`, list/tuple of detections, or `None` for unknown. Runs serially on one bounded monitor worker, independently of arbitration requests. |
| `MonitorSample` | `input`, typed `message`, `observed_at_ms`, `received_at_ms`, `message_type`, `coordinate_frame`. |
| `MonitorContext` | Read-only-by-convention `conditions` copy, `remaining_ms`, and cooperative `cancelled()`. |
| `Detection(key, present, data={})` | Configured condition name, strict boolean presence, JSON object up to 8192 encoded bytes. Unknown is not absence. |
| `monitor_status()` | Non-blocking local snapshot of monitor state, counters, pending inputs and condition freshness. Also available through `serve({"operation":"monitor.status"}, context)` and step lifecycle health. |
| `arbitrate(event, context)` | Existing v2 decision protocol. Receives admitted monitor arrival/departure events and user/lifecycle events, with the same Task capabilities and safety checks. |

`arbitration.monitor` requires 1–8 `inputs` and 1–16 `conditions`.
Each input has an exact `topic` (`{session}` is supported), standard `type`,
`max_age_ms` (default 2000) and `max_bytes` (default 1048576). Timing defaults are
`interval_ms: 200`, `timeout_ms: 1000`, `stable_ms: 500`, `release_ms: 1500`,
`cooldown_ms: 30000`, with `emit_departure: false`. Each input keeps only its latest
pending message; subscription queues and payloads are bounded. Timestamps reject
stale and out-of-order samples. Untimestamped messages use receipt time and cannot
establish pre-arrival freshness; cross-node sources require clock synchronization.

Arrival is emitted after stable presence; another arrival requires confirmed
absence and the cooldown. Missing/unknown/error results do not indicate departure.
The generated monitor source is owned by the runtime and cannot be submitted
through the Daemon's public `task_event` command. Publication uses the existing
pub/sub admission path: a successful local publish is not an end-to-end receipt.
Deployment-level transport authorization still applies.

`timeout_ms` is a cooperative execution budget: expired results are discarded.
Custom blocking libraries must observe `context.cancelled()` and set their own
I/O timeouts. A monitor that fails to stop within the cleanup grace period causes
cleanup failure and prevents safe Worker reuse. `monitor()` and `arbitrate()` may
run concurrently; shared mutable detector/model state must be protected by the
primitive, or kept in separate instances.

`R2R.Core.ConversationalArbiter` supplies model-backed monitoring when a separate
`monitor.model` is configured. It evaluates the latest image at the throttled
monitor frequency; `arbitration.model` remains the action arbitration model.
Custom monitors may instead use a local detector or ordinary rules. This managed
monitor hook is currently Python-only; existing C++ v2 arbitration is unchanged.

The external `InteractionClient` interface remains text-oriented: `send`,
non-blocking `status`/`poll`, SSE `events`, `receipt`, and `cancel`. Camera streams
are internal typed inputs, not image uploads to `/messages`. The complete YAML,
data flow and monitoring example are in the
[interaction endpoint guide](../../../docs/developer-guide/tasks/interaction-endpoint.md#仲裁器内的主动监测).

`R2R.Perception.PresenceEvents@0.1.0` remains a compatibility adapter for existing
tasks that already publish ordinary Detections2D or Bool results. New tasks can
keep detection inside the arbitrator without an extra event-producing primitive.

An interaction agent can set `autostart_client` to a configured principal to start
its Task at gateway startup without fabricating a user message. Existing durable
routes are followed, not launched twice. Uncertain or terminal routes are not
silently replayed. Alternatively deploy the Task with an existing boot Job;
choose one startup owner for each Task.


## 统一数据源与外部接口

任务的公开输入输出统一在 `data_sources` 声明：`external: input|output|duplex` 控制方向，`type` 使用已注册的标准消息类型。`kind: stream` 按数据源名连接原语端口，`delivery: latest|snapshot` 提供有效上下文采样；事件输入通过 `target: arbitration` 或 `target: arbitrators.<名称>` 自动连接仲裁器。公开仲裁输出使用 `type: r2r_msgs/msg/Json` 与 `target: arbitration`，承载公开文本增量、提交、撤销和输出回执。

`arbiter: <名称>` 自动将步骤声明为意图入口，默认意图名为 `step_id`；单仲裁器同样在 `arbitrators` 中命名并通过该名称引用。单个 action/service 可直接写在入口步骤中，多步流程使用已有的 `steps` 结构。`on_intent` 仍支持显式别名。服务和步骤共用现有的参数、端口、能力契约及设备授权。

SDK 提供 `InteractionClient.ports()/write()/read()`，HTTP 对应 `/ports`、`/inputs`、`/outputs`，同机管理接口为 `SessionClient.io()` / Daemon `session_io`。权限、标准消息封装、游标与缓存容量参见项目手册 `docs/developer-guide/tasks/interaction-endpoint.md`。示例使用 `examples/reception_arbitration/compact.yaml` 和 `peers.yaml`；较早示例继续用于兼容验证。

## Task request bindings

Task YAML accepts whole-value references such as `${input.command}`,
`${steps.prepare.result}`, and `${context.intent.slots}`. A call can use
`request: ${input.command}` to pass an entire object. `${data_sources.camera}`
selects the source's business payload; `${data_sources.camera.image}` selects
its `image` field. A payload field named `data` remains accessible as
`${data_sources.name.data}`. Legacy `{from: path}` and `{$ref: path}` bindings,
including `sources.name.data`, remain supported. Defaults and type constraints
use the object form. Quote expressions in YAML flow collections. `$${path}`
produces literal `${path}` in bound values; embedded string interpolation is
not performed.

Request mappings select data when a call activates. Internal calls activate
through graph dependencies, signals, or an arbitrated activity. External event
calls use `services.name.on_event.trigger`, or infer it when the request references
exactly one event data source. `trigger` accepts a source ID or nested nonempty
`and`/`or` arrays. A matched round is consumed only after admission; queued calls
retain their contributing samples. Removed `on_event.source` fields are rejected.
Omitted `on_event.request`
passes the current event payload, equivalent to `${event.data}`. Both paths
reuse the same managed service and its serial request queue. Event-driven
services currently run under the arbitration coordinator. Ordinary primitive
stream ports also support external IO without an arbiter.

Named arguments inside `on_event.request` may omit `.data` for declared standard
messages containing a single primitive `data` field, such as Bool and String.
The compiler expands these scalar references. Structured messages and
whole-request source references retain the full payload object.

The loader/compiler lowers the new syntax to existing bindings. Primitive
`serve(request, context)` implementations still receive the resolved business
object and need no syntax-specific handling.

## Schema-driven service intents

For `graph_version: 2`, a direct service intent can consist of `step_id`,
`arbiter`, and `service`. When both `slots` and `request` are absent, the compiler
uses the primitive service's or composed service's object `request_schema` as
the complete intent argument contract and binds the argument object as the
service request. It retains defaults, optional fields, nested constraints, and
`additionalProperties`. An explicit `slots` or `request` preserves the existing
mapping behavior. This inference is compile-time only and does not rewrite the
authored task.

Model settings belong to the arbiter primitive's `params.model`; a binding that
references a service stores them on `services.<id>.params.model`. Studio previews
the inferred contract and edits that actual owner. See the runnable
[drink-order example](../../examples/schema_driven_arbitration/README.md) for
primitive implementations, external event calls, and integration tests.

Python and C++ Native resident handlers reject request-contract violations before
entering user code and keep the owner available for later calls. Handler faults
retain their existing failure semantics. Failed service calls retain the terminal
receipt's diagnostic message in step errors.

## 原语与任务脚手架

原语源码模板通过 `r2r new primitive --kind auto|execute|handler|stream|arbiter|model-arbiter|replica-stage` 选择，公共请求、配置和返回通过 `--request-schema/--config-schema/--result-channels` 声明，支持 JSON 和 `@FILE`。Python 仲裁可追加 `--monitor`。`--service` 提供模型加载与清理骨架，`--resident/--operation` 保持原有入口。

任务使用 `r2r new task --template dag|service|composed-service|arbitration`，支持具名仲裁器、组合服务、外部数据源、端口绑定和控制依赖。已有完整任务通过 `--from FILE` 复制。未显式映射的服务意图沿用公共请求契约推导。详细命令见 [原语类型与脚手架](../../../docs/developer-guide/primitives/scaffolding.md)。


## Harness：统一能力目录与会话轨迹

这两个只读命令使用现有 Daemon 请求封装及鉴权机制，WebSocket 和 Unix Socket 均可调用。

| 命令 | 参数 | 返回 |
| --- | --- | --- |
| `capability_catalog` | 可选 `node_uid`、`session_id`、`scope_path`、字符串 `after`、`limit`（1～128） | 节点目录 `r2r.capability.catalog.v1`，或指定会话的既有仲裁契约 |
| `session_trace` | 必填 `session_id`；可选整数 `after`、`through`、`limit`（1～128）、布尔 `include_data` | `r2r.harness.trace.v1`，含 `summary` 和 journal 分页 `page` |

能力条目为 `r2r.capability.v1`，从声明 spec 生成 `primitive_reference` 和 `contract_sha256`。安装目录只表明已安装声明（availability 为 UNKNOWN），实时执行准入仍由运行时决定。`page_sha256` 是本页摘要。远端目录通过已认证集群 RPC 查询，节点需就绪；会话作用域按被查询节点的会话处理。

轨迹默认输出元数据；`include_data: true` 显式读取已有日志载荷，凭据字段执行脱敏。首屏 `page.through` 是后续分页应固定的日志水位；`page.next_cursor`、`page.has_more` 和已有 journal gap 标记用于判断分页与日志连续性。动态事件的 `execution_binding` 关联 trace、调用和父调用身份，仲裁活动还关联输入事件与决定。

Python SDK：`CapabilityClient.catalog()`、`SessionClient.trace()`；全量分页见 `r2r.harness.export_catalog()`、`export_trace()`。导出区分 `complete` 与 `payload_complete`：完整日志要求会话终态及明确停止状态，载荷完整性另行标识。`replayable: false` 表明观察证据不会自动重放外部副作用。

Daemon CLI：`r2r_cli harness capabilities '{"limit":64}'`、`r2r_cli harness trace '{"session_id":"sess_example"}'`。两者只查一页。Python CLI `python -m r2r.harness trace SESSION --out trace.json` 拉全页，新建文件保存；`evaluate` 子命令或 `evaluate_trace()` 只验证证据摘要、完整性、终态及动作约束，不调用模型或执行原语。

Studio Runtime Bridge 的只读入口为 `capabilities` 和 `trace`，它们对应上述两个命令，凭据由 Bridge 服务端维护。

## 分布式执行确认

跨节点动态步骤使用激活编号和 Daemon 实例身份确认启动、停止与终态。`cancel()` 的接纳与 `summary.stop_confirmation` 分别表示取消请求和停止证据；`CONFIRMED` 表示已确认，`PENDING` 表示等待，`UNKNOWN` 表示无法证明停止。未知结果不会触发换节点重放。

有限原语支持 `race: true` 和 `re_auction: true`。竞速先收齐败方停止确认，再发布胜者并放行依赖；全部失败或停止不明会阻止下游。重新竞价仅允许业务动作开始前转移执行权，已注册旧节点必须明确确认许可撤销且尚未开始；撤销应答不明时禁止替代执行。重新竞价步骤相关通道使用跨节点传输，普通固定步骤的共享内存路径保持原有选择。

仲裁的普通原语叶子支持远端检查点与可重启恢复，实际执行节点返回 `execution_contract`，运行时固定节点、Daemon 实例和原语契约后以新激活恢复。执行器重启、契约变化或停止不明时拒绝恢复。组合服务整体仍采用 `after_step`。

轨迹的 `execution_binding.activation_id`、`executor_incarnation` 区分执行尝试，显式载荷查询还能读取 `execution_contract`。`ASSIGNMENT_CHANGED` 记录执行权转移及旧许可撤销证据。当前会话状态在内存中维护，重启使用新实例隔离旧消息，不提供跨协调器进程重启的业务会话续跑。

### 原生 Topic 发送拥塞策略

Python 原语的 `self.advertise(topic, congestion_control="drop")` 与 C++ 原语的
`ctx.advertise(topic, congestion_control="drop")` 在首次发布前选择发送策略。
`drop` 是实时流的默认策略；发送队列拥塞时允许丢弃。`block` 对该发布端施加反压，
等待发送队列腾出空间。策略在发布端存续期间固定，步骤结束时释放；重复声明同一策略
是幂等的，声明不同策略会报错。后续 `publish()` 和 `publish_raw()` 复用该发布端。
双向通道的两个发布端分别声明。

接收端继续使用有界队列和已有溢出策略。传输层可靠发送、接收队列容量及应用回执
是三个独立层次；`publish()` 的本地成功返回不代表接收端或业务执行完成。
接口示例见 [原生原语开发](native-handlers.md)。
