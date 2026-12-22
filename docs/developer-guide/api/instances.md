# 原语配置、重启与状态查询

部署中的设备名称、采样率和模型加载选项需要随实例维护，因此 Python 与 C++ Native 托管原语用 `config_schema` 声明这些配置。图像、关节数据和提示词随每轮推理变化，则由 `request_schema` 声明并在调用时传入。

常驻服务实例持有配置和设备健康状态，也负责资源重启。对该服务的每次有限调用则由任务调度器记录成功、失败或超时。应用可通过 Daemon 的 WebSocket 或 Unix Socket 管理实例，并按需导入资源包、切换权重引用。见[对外接口](../system/interfaces.md)、[资源管理](resources.md)和[原语 spec](../primitives/primitive-spec.md)。

## 开发流程

原语作者遵循以下顺序即可接入。普通执行和提升为服务时使用同一个原语类。

1. 在 spec 中声明 `config_schema`，配置字段支持类型、默认值、枚举、必填项、嵌套对象和数组，使用与 `request_schema` 相同的受限 JSON Schema。
2. 按需实现 `configure(config)`，处理配置的业务校验和初始化选项。框架已完成结构校验，并将本轮配置存入 `self.config`。
3. 在 `setup()` 中申请设备独占锁、打开设备、加载模型，启动需要的采集线程。
4. 在 `serve(request, context)` 中处理一次请求并返回，持续采集使用独立线程或驱动回调。
5. 在 `teardown()` 中停止并等待采集线程退出，再关闭设备。方法需要兼容初始化失败时的部分状态。
6. 通过 `report_status(healthy=..., details=...)` 更新设备健康信息；采集线程也可调用该方法。

框架负责调用配置方法、维护配置版本、等待安全重启时机、发布就绪状态和释放生命周期锁。`configure()` 在原语的拥有者线程运行，不会在网络接收回调中运行。

```python
@r2r.primitive(
    name="R2R.Audio.Capture", version="1.0.0", author="R2R",
    spec={
        "summary": "音频采集", "args": [], "inputs": [], "outputs": [],
        "waits": [], "emits": [],
        "config_schema": {
            "type": "object", "additionalProperties": False,
            "properties": {
                "device_name": {"type": "string", "default": "usb:microphone-001"},
                "sample_rate": {"type": "integer", "enum": [16000, 48000], "default": 16000}
            }
        },
        "request_schema": {"type": "object", "properties": {}}
    }
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def configure(self, config):
        if not config["device_name"].strip():
            raise ValueError("device_name 不能为空")

    def setup(self):
        self.acquire_exclusive_device("audio/" + self.config["device_name"])
        # 在这里用驱动打开设备并启动采集。

    def serve(self, request, context):
        return {"device_name": self.config["device_name"]}

    def teardown(self):
        # 停止采集，等待线程退出，然后关闭设备。
        pass
```

在这个麦克风原语中，`configure()` 检查设备名，`setup()` 在打开设备前申请独占锁，`serve()` 返回当前设备标识，`teardown()` 负责停止采集并关闭设备。可运行的持续采集 Mock 使用模拟音频元数据演示发布事件、标记采集编号及退出线程。见 `r2r/examples/configurable_audio_service/`。

启用 `config_schema` 后，`config` 专用于初始化配置，普通 `args` 和 `request_schema.properties` 应使用其他业务字段名。Python SDK、C++ spec 校验、能力目录序列化和任务校验使用一致的配置结构，单个配置对象上限为 16 KiB。结构校验通过后，`configure()` 进一步检查设备名等配置值在业务上是否合法，`setup()` 则负责判断硬件能否打开。

## 任务中的配置与数据流

初始配置放在 `params.config`，原语的新代码从 `self.config` 读取这些可管理的配置值；原有 `params` 初始化参数继续保留。

```yaml
services:
  microphone:
    name: USB 麦克风
    primitive: R2R.Example.ConfigurableAudio
    params:
      config:
        device_name: usb:microphone-001
        sample_rate: 16000
        source: audio_segments

steps:
- step_id: microphone_status
  service: microphone
  request: {}
```

将该片段放入现有任务后，常驻采集会在服务初始化完成后独立运行，`microphone_status` 只读取一次采集状态。任务中应保留接待、监听或其他持续运行的业务步骤，因为有限步骤全部结束时，服务也会随会话关闭。

音频只采集一次，再由任务数据源分发给消费者：

```mermaid
flowchart LR
    USB[USB 麦克风] --> CAP[常驻采集服务]
    CAP --> AUDIO[音频数据源 audio_segments]
    AUDIO --> ASR[ASR 服务调用]
    AUDIO --> REC[录音服务调用]
    ASR --> TEXT[文本数据源 visitor_speech]
    TEXT --> INTENT[意图仲裁]
```

采集服务通过 `emit_task_event(source, data, event_id=...)` 向任务数据源发布事件，多个消费者由此共享同一份采集结果。接待任务可将发布目标配置为已声明的 `audio_segments` 数据源，再通过 `on_event` 触发 ASR。

真实音频使用 Stream / Blob 传输，事件携带其引用以及设备标识、采样率、时间戳和采集编号。采集重启后应更换采集批次标识，以区分序号从 1 重新开始的新批次。

图中的数据连线和数据源由任务定义维护，实例配置中的 `source` 应指向本任务已声明的数据源。实际适配器可将发布目标声明为固定初始化参数，使运维配置专注于设备与采样选项。

## 管理 API

| 命令 | 参数 | 返回内容 |
| --- | --- | --- |
| `step_list` | `session_id` | 步骤 ID、原语、执行节点、后台标识、调度器最后观察状态；服务调用还包含 `service_id` |
| `step_get` | `session_id`、`step_id` | 运行实例状态、配置、配置契约、版本、重启进度和健康信息；实例已退出时返回日志快照 |
| `step_configure` | 上述定位字段、`request_id`、`instance_id`、`expected_revision`、`config` | 校验并保存待应用配置，返回 `STAGED` 和新版本 |
| `step_restart` | 上述定位字段、`request_id`、`instance_id`、`expected_revision`、`expected_generation` | 接受后返回 `PENDING`，通过 `step_get` 查询完成情况 |

顶层 WebSocket `request_id` 用于匹配一次传输的应答，`params.request_id` 则标识管理操作，供幂等去重使用。同一操作重复发送时应保留后者。SDK 默认生成 UUID，接入方也可自行生成并持久保存。

`step_list` 提供根据调度事件记录的运行状态，设备健康信息则由原语通过 `report_status()` 单独上报。需要查询运行实例时，使用 `step_get`，其返回的 `live: true` 表示本次查询获得了实例应答。

查询目标取决于管理对象：获取本次调用的结果使用服务调用 step ID，配置和重启后台实例使用 `service_id`，例如上面的 `microphone`。组合服务内部自动创建的常驻实例，也可通过 `step_list` 查找其运行 ID 和原语。

运行中的状态快照示例：

```json
{
  "session_id": "sess_dyn_example",
  "step_id": "microphone",
  "instance_id": "35bdae44f15645da88abf81b74edfefb",
  "mode": "service",
  "state": "READY",
  "generation": 1,
  "desired_revision": 2,
  "applied_revision": 1,
  "restart_required": true,
  "config": {"device_name": "usb:microphone-002", "sample_rate": 48000},
  "applied_config": {"device_name": "usb:microphone-001", "sample_rate": 16000},
  "health": {"healthy": true, "details": {"segments": 24}},
  "operation": null,
  "capabilities": {"configure": true, "restart": true}
}
```

`config` 是完整的待应用配置，`applied_config` 是当前资源使用的配置。由于 `step_configure` **替换整个配置对象**，遗漏字段将使用 schema 默认值，不会与原配置隐式合并。修改单个字段时，可先复制当前配置，再修改目标字段并提交完整对象。

资源重启在 `instance_id` 标识的管理实例上执行，保留原进程和服务请求的去重记录。每次资源初始化成功后，`generation` 加一。要确认指定配置已经生效，还需检查待应用的 `desired_revision` 是否与已应用的 `applied_revision` 相等。

### Python 调用示例

```python
from r2r import StepClient

client = StepClient(
    session_id="sess_dyn_example", step_id="microphone",
    socket_path="/tmp/r2r_daemon.sock",
    # local_auth 开启时传入 token="..."
)
state = client.get()
config = dict(state["config"], device_name="usb:microphone-002")
staged = client.configure(config, expected=state)
accepted = client.restart(expected=staged["state"])
ready = client.wait(accepted["operation"]["request_id"], timeout=30)
print(ready["state"], ready["applied_config"], ready["health"])
```

`StepClient` 使用本机 Unix socket；远端前端直接使用既有 WebSocket 协议。`StepManagementError.response` 包含拒绝原因或未知结果信息。管理接口在 `local_auth` 开启时统一要求有效 token，包括读取配置的接口。

### WebSocket 请求示例

先查询状态：

```json
{"command":"step_get","request_id":"transport-1","params":{"session_id":"sess_dyn_example","step_id":"microphone"}}
```

使用返回的 `instance_id`、`desired_revision` 修改配置：

```json
{"command":"step_configure","request_id":"transport-2","params":{"session_id":"sess_dyn_example","step_id":"microphone","request_id":"change_microphone_001","instance_id":"35bdae44f15645da88abf81b74edfefb","expected_revision":1,"config":{"device_name":"usb:microphone-002","sample_rate":16000,"source":"audio_segments","transcript":"我想喝一杯咖啡"}}}
```

再用新配置版本和当前资源代次请求重启：

```json
{"command":"step_restart","request_id":"transport-3","params":{"session_id":"sess_dyn_example","step_id":"microphone","request_id":"restart_microphone_001","instance_id":"35bdae44f15645da88abf81b74edfefb","expected_revision":2,"expected_generation":1}}
```

外层 `success: true` 表示查询或操作受理成功，被拒绝的操作则返回 `success: false` 与结构化 `error`，并保留 `data.accepted` 和 `data.code`。重启的实际进度和结果需要继续查询 `state.operation.status`：`PENDING` 和 `RUNNING` 应分别显示为“等待执行”和“正在重启”，操作完成后再展示终态结果。

## 重启时序与异常处理

服务空闲时立即进入资源重启；服务正在执行请求时，重启保持 `PENDING`，等待该请求完成。流程如下：

```text
保存配置 → 重启待处理 → 当前调用完成 → 暂停新请求执行
         → teardown → 关闭实例资源 → 释放设备锁
         → configure → setup → READY → 恢复请求执行
```

重启时，调度器先撤销旧资源的就绪状态，再等待新资源报告 READY。切换瞬间已在途的请求会保留在有界入口中，待初始化成功后，按原有超时、取消和请求编号规则处理。已完成请求的去重记录在重启后继续保留，相同请求按已有记录处理。

| 情况 | 状态与处理 |
| --- | --- |
| schema 校验失败 | 返回 `INVALID_CONFIGURATION`，不改当前配置和设备 |
| 使用旧实例、旧版本或旧资源代次 | 返回 `STALE_INSTANCE`、`REVISION_CONFLICT` 或 `GENERATION_CONFLICT`，重新查询后决定下一步 |
| 重启处于待处理或执行中时继续改配置或发新重启 | 返回 `OPERATION_PENDING`，等待原操作完成 |
| 首次初始化或重启时打开设备失败 | 实例状态为 `FAILED`，重启操作为 `FAILED`；部分初始化会执行清理，管理接口保持可用，可重新配置并重启 |
| 旧采集线程退出或设备关闭失败 | 标记 `FAILED`，保留设备租约并拒绝再次打开；修复驱动或结束并回收原 Worker 后再启动 |
| 请求未获确认、网络超时 | 返回 `OUTCOME_UNKNOWN`，先查询状态；不会自动重新提交重启或设备动作 |
| 采集中设备断开 | 原语用 `report_status(healthy=False, details=...)` 更新健康信息；生命周期状态与设备健康分别展示 |
| 已结束的步骤或会话 | 查询返回 `live: false` 的日志快照；不会重放已结束动作 |

`configure()` 和 `setup()` 出错时，可能已有部分资源被创建，因此 `teardown()` 应使用 `getattr()` 等方式检查并清理这些资源。原语必须等待自己创建的采集线程退出，框架才能释放生命周期租约。框架不会把配置保存到旧版本 YAML，也不会在初始化失败后自动回滚并重试硬件打开。

状态取值包括 `INITIALIZING`、`READY`、`RUNNING`、`RESTARTING`、`STOPPING`、`STOPPED`、`COMPLETED`、`CANCELLED` 和 `FAILED`。运行端失联时，查询返回日志快照；当前状态证据不足时标记为 `UNKNOWN`。

设备健康判断应结合实时应答、健康信息及其更新时间。各时间字段反映不同的观察维度：`updated_at_ms` 是生命周期最后变化时间，健康信息可带自己的更新时间，`observed_at_ms` 则是本次快照生成时间。

## 适用范围与设备独占

实例管理接口覆盖 Python 的托管请求原语（`setup/serve/teardown` 或 `setup/handle/teardown`）与 C++ Native 的 `configure/setup/serve/teardown` 实现。两种实现共用 `step_get/step_configure/step_bind_resource/step_restart`、实例身份、配置修订号和 generation 检查。常驻实例支持暂存配置，并在当前请求结束后的空闲边界重启资源；有限步骤支持初始化配置和运行状态查询，运行中的配置修改和动作重放会被明确拒绝。旧式自行覆盖 `execute()` 的原语继续使用原来的执行约定，其运行观察状态可从日志查询。

本文示例采用 Python 写法。C++ 的方法签名、生命周期与本地测试见[Python 与 C++ 请求原语](../../../r2r/docs/developer/native-handlers.md)。管理客户端根据状态中的 `capabilities` 判断具体实例可执行的操作。

`acquire_exclusive_device()` 是整个设备生命周期的锁，与单次动作使用的 `devices` 授权不同。它依赖 Linux 文件锁，在同一节点、同一系统用户下协调使用该接口的不同 R2R Worker 和任务。设备 ID 要使用硬件的稳定标识，同一物理设备的不同别名必须由适配器统一映射。它不约束其他系统用户、不同容器锁目录中的进程或未遵循该协议的外部程序，也不代替机械臂控制器的 fencing 和停止确认。

首次打开设备失败时，只要配置结构合法，声明了 `config_schema` 的常驻服务会保留管理入口，允许修正配置后重启。设备释放失败时，框架保留租约并禁止在原实例上再次打开。

配置修改作用于当前会话的实例，并在资源重启后保留。重新提交任务或重启 Daemon 时，初始配置仍来自任务定义；需要跨会话保留的配置应由部署系统保存，并在创建会话时注入。

管理请求的去重记录最多保留 256 个标识。达到上限后，接口拒绝新的管理修改，请求状态查询继续可用。

## Studio 接入重点

前端可以在服务定义的配置面板中按 `config_schema` 生成控件。类型、枚举、默认值和字段说明来自原语契约；USB 名称的硬件枚举需要由实际设备适配器提供，当前 mock 的示例值不表示设备发现能力。

运行视图先使用 `step_list` 获取运行对象，再对需要展开详情的实例调用 `step_get`。服务定义的配置面板展示待应用配置、当前配置和“保存配置”“重启应用”动作，服务调用节点则展示本次调用状态，并提供跳转到后台服务实例的入口。设备健康字段与生命周期状态分别呈现。

重启处理中应禁用重复提交，遇到版本冲突时提示重新载入。网络超时应显示“结果待确认”并继续查询，同时明确区分日志快照与运行实例。

会话取消后，实例仍可能处于清理阶段，前端应继续查询到实际退出，再提示设备释放。普通有限调用保持现有的任务启动、取消和重新提交入口。
