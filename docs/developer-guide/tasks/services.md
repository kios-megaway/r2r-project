# 服务定义与调用

模型或设备需要复用同一实例时，可在 Task 的 `services` 中定义服务，再用不同的 `service` 步骤提交各自的请求。每次调用独立记录输入、结果和状态，下游通过 `steps.<id>.result.<通道>` 读取对应调用的结果。

## 同一原语的两种调用

下面的完整配置复用项目内的 `R2R.Example.ConfigurableModel`，运行环境可使用[多任务示例](../../../r2r/examples/multi_task_runtime/README.md)：

```yaml
tasks:
- id: model_once
  graph_version: 2
  steps:
  - step_id: predict
    action: R2R.Example.ConfigurableModel
    params:
      value: 3
- id: model_service
  graph_version: 2
  services:
    policy:
      primitive: R2R.Example.ConfigurableModel
  steps:
  - step_id: first
    service: policy
    request:
      value: 3
  - step_id: second
    service: policy
    depends_on: first
    request:
      value: 5
```

`model_once` 的 `predict` 步骤执行一次原语。`model_service` 则将同一原语声明为 `policy` 的常驻实现，让 `first` 和 `second` 共用实例，但分别提交请求并取得各自结果。模型路径等稳定选项写入服务定义的 `params`，本次推理的数据写入调用步骤的 `request`。

同一会话内，服务实例按任务和服务定义路径复用。同一 Task 若启动多个会话，各会话将分别创建所声明的实例，因此这些实例访问同一独占设备时，部署侧应结合实例配置与设备管理策略安排访问。

## 原语接口

Python 原语通过实现 `serve(request, context)` 提供服务能力，框架据此派生 `supports_service`。原有的 `resident: true` 字段继续描述原语的执行属性。

原语开发者声明 `request_schema` 和 `result_channels`，在处理函数中接收本次请求、返回业务字典；显式失败使用 `context.result()`，确认设备停止使用 `context.stopped(evidence=...)`。模型和设备的初始化、复用及释放按 `setup()`、`teardown()` 生命周期组织，详见[原语开发](../primitives/README.md)。

框架通过常驻循环和单实例串行队列管理请求，并维护请求身份、取消、超时和终态；原语则应在期限内返回，并在长时间操作中检查取消状态。关联 ID 负责对应请求与响应，多传感器的采样时间一致性仍由原语和硬件共同保证。

共享服务的流消息应携带本次 `context.session_id`、`request_id`、`invocation_id` 及请求内序号，使下游能够关联来自不同步骤或轮次的数据。handler 的普通返回字典是成功业务数据；请求失败使用 `context.result(success=False, ...)`，业务分类结果则按任务约定显式分支。示例与完整边界见 [AI 编写原语](../primitives/ai-authoring.md)。

## 输入与命名结果

```yaml
- step_id: ask
  service: dialogue
  request:
    text: ${steps.listen.result.text}
    visitor: {from: context.visitor_id, default: guest}
- step_id: consume
  action: R2R.Mock.Reception.Text
  params:
    text: ${steps.ask.result.answer}
```

该片段用于父图已定义 `dialogue`、`listen` 和访客上下文的情况。`${路径}` 读取对应的值，保留对象、数组、数字和布尔值的类型；需要缺省值或类型约束时使用 `{from: 路径, default: 值, type: 类型}`。引用前序结果时，框架据此建立依赖，并在本次调用开始时固定输入快照。原有 `from` 和 `$ref` 对象写法继续兼容。

常用路径如下。`data_sources` 与任务中的声明名称一致，直接取得消息的业务载荷。

| 写法 | 含义 |
| --- | --- |
| `${input.command}` | 启动任务时的输入 |
| `${context.intent.slots}` | 当前仲裁活动的槽位 |
| `${steps.listen.result.text}` | 同一流程内步骤的命名结果 |
| `${data_sources.camera}` | 数据源当前选中样本的完整业务载荷 |
| `${data_sources.speech.text}` | 数据源业务载荷中的 `text` 字段 |
| `${request.image}` | 组合服务内部读取本次请求 |
| `${event.data}` | 事件触发调用中当前事件的业务载荷 |

完整请求可以直接写成 `request: ${input.command}` 或 `request: ${steps.prepare.result}`，绑定结果仍须满足服务的对象型请求契约。业务载荷自身若有 `data` 字段，例如 `std_msgs/msg/String`，通过 `${data_sources.speech.data}` 读取该字段。需要框架时间戳等事件元数据时，兼容路径 `${sources.speech.timestamp_ms}` 仍可使用。

引用只支持完整的 `${路径}` 值，不做字符串拼接，也不执行代码。`prefix ${input.name}` 保持原字符串；需要字面值 `${input.name}` 时写 `$${input.name}`。在 YAML 行内 `{...}` 或 `[...]` 中使用引用，应加引号，例如 `request: {text: '${input.text}'}`。简写在加载、编译时转换为既有绑定，传输协议及原语接口保持一致。

`result_channels` 是调用结果契约，Stream／Blob 的 `inputs`、`outputs` 是数据端口。多路相机和关节状态可以分成多个命名结果通道，推理步骤引用所需通道后汇合。完整并行采集配置见 [VLA 示例](../../../r2r/examples/vla_task/README.md)。

## 外部输入与内部触发

`request` 描述本次调用的数据。触发时机由 `on_event`、步骤依赖、信号条件或仲裁决策确定。仅在 `request` 中引用一个数据源，表示调用开始时读取该来源，后续新消息不会自动重跑该步骤。

下面的片段用于具有仲裁协调器的常驻任务；`Acme.Speech.CommandService` 表示开发者提供、接收 `r2r_msgs/msg/Prompt` 载荷的服务原语。

```yaml
data_sources:
  command:
    type: r2r_msgs/msg/Prompt
    external: input
services:
  asr:
    primitive: Acme.Speech.CommandService
    on_event:
      trigger: command
```

外部通过已授权的输入端口写入标准消息。框架校验类型、去重并接纳事件，`asr` 订阅 `command`，每条接纳的新事件触发一次有限调用。省略 `on_event.request` 时，整个当前事件载荷直接作为请求，等价于 `request: ${event.data}`。需要重命名字段时可显式写成：

```yaml
on_event:
  trigger: command
  request:
    prompt: ${event.data.text}
```

当前事件载荷固定为本条消息，不会因为另一条消息到达而被替换。原语经 `serve(request, context)` 收到普通对象，结果及失败记录到本次调用；外部输入返回的接纳回执和服务执行结果分别查询。需要将结果提供给外部时，再声明输出数据源并配置 `producer` 或服务的 `publish`，详见[组合服务与数据源](composed-services.md)。

内部流程调用同一个服务时，在 `steps` 中声明 `service` 与 `request`：

```yaml
steps:
  - step_id: prepare
    service: command_builder
    request:
      text: ${input.text}
  - step_id: run
    service: asr
    request: ${steps.prepare.result}
```

`prepare` 完成后，结果引用使 `run` 就绪。运行时绑定请求、按契约校验、提交服务队列，由常驻实例处理并返回结果。显式 `depends_on` 或 `waits.start` 可增加控制条件；仲裁器选中某个意图流程时，先激活该流程，再按同样规则执行其步骤。内部普通调用也可以使用设有 `on_event` 的服务，复用该服务实例和串行队列。

事件触发服务目前由仲裁 Task 的常驻协调器管理。普通有限 Task 支持内部服务调用，普通原语的外部流端口使用 `kind: stream`。

### 多来源触发与消息取值

`on_event.trigger` 可以是一个数据源名称，也可以是嵌套的 `and`、`or` 条件。每个逻辑节点只包含一个运算符，其值为非空数组。以下服务等待门铃和身份消息，两条消息到达顺序任意：

```yaml
services:
  greet:
    primitive: R2R.Example.Greet
    on_event:
      trigger:
        and: [doorbell, badge]
      request:
        pressed: ${data_sources.doorbell}
        visitor: ${data_sources.badge}
data_sources:
  doorbell: {type: std_msgs/msg/Bool}
  badge: {type: std_msgs/msg/String}
```

`or: [doorbell, badge]` 表示任一来源有新事件就调用一次，也可以将其嵌套在 `and` 内。`and` 每轮必须收到全部分支的新事件，等待期间，同一来源多次到达时保留最近接纳的消息。条件满足且调用入队后，该服务开始下一轮，各服务分别维护自己的触发状态。框架按来源和事件 ID 去重，重复事件不会推进下一轮；背压拒绝的事件也不会更新本轮状态，客户端可以重试同一事件。

各数据源的 `max_age_ms` 决定其消息是否仍可参与触发。条件满足并入队时，框架固定本次请求使用的消息，后续到达和缓存淘汰只影响之后的请求，已经入队的请求按服务的超时与取消规则管理。参与条件之外的来源仍使用自己的 `delivery` 策略。

使条件最终满足的到达事件提供 `${event.data}`、结果发布时间戳和关联信息。若使用 `or` 组合来源，每个分支只提供实际满足条件的 `delivery: event` 数据，因此不同分支依赖不同字段时，可用带 `default` 的对象引用补齐缺失值。

在 `on_event.request` 的具名参数中，`${data_sources.名称}` 对只含一个原始类型 `data` 字段的标准消息自动提取该字段，例如 `Bool`、`String`；结构化消息仍保留完整业务载荷。该简写在任务编译时按声明类型展开。完整请求 `request: ${data_sources.名称}` 仍传递完整对象，普通步骤请求和其他引用位置保持各自的消息语义。显式 `.data` 仍可使用。

任务配置统一使用 `on_event.trigger`。旧 `on_event.source` 字段会在校验时给出迁移提示。数据源声明 `data_sources` 和结果发布 `publish.source` 的字段名保持各自含义。

## 组合服务

服务除了绑定单个原语，也可通过内部 `steps` 图组合实现，外部调用方式保持一致。内部直接原语叶子满足服务能力与对象型请求契约时，可提升为受管理的服务实例；部署时应将这些内部实例与公开服务一起计入实际运行容量。

组合服务通过 `request_schema` 接受输入，通过 `result` 映射公开结果，用 `result_channels` 声明输出类型和必填。父图通过公开接口调用内部采集、推理或后处理能力，详见[组合服务与数据源](composed-services.md)和[递归接口](interfaces.md)。

## 信号判断与阶段控制

步骤完成信号、原语业务信号与调用结果分别使用：服务调用按结果契约返回 `result`，模型判断则按接口实际发出 `match`、`no_match`、`uncertain` 等信号。需要汇总多路已有信号时，可使用 `R2R.Control.SignalGate` 配置 `and/or/not`、有效期和稳定窗口，再向下游输出实际的 `passed/rejected/unknown` 状态。

普通有限步骤组可用有界 `repeat` 展开；`observe` 连续判断已有信号，`interrupt.when` 连接阶段中断条件。观察器本身不触发模型推理。动态追问使用仲裁子流程的 `repeat.until` 和事件等待，具体规则见[动态仲裁](arbitration.md)，两者的循环语义和边界应分别处理。

这些机制由 Task 调度器和现有 Worker 执行。将共享模型的服务定义放在重复组之外，可让各轮调用复用同一服务拥有者。完整阶段判断、中断和停止确认见[共享 VLM 示例](../../../r2r/examples/shared_vlm_task/README.md)。

## 超时、取消与设备

服务调用的请求期限使用 `request_timeout_ms`，与服务初始化及 Task 仲裁的期限分别配置。纯计算取消可以按声明使用返回确认；设备动作需要当前授权关联的真实完成或停止回执。

`devices` 填部署登记的逻辑设备 ID，用于同一 Daemon 内的授权和冲突处理。调用组合服务时在实际访问设备的内部叶子配置权限，外层不重复声明。未知动作保持占用，确认原始授权及回执后再释放；物理停止通过设备控制器回执确认，会话取消与 Worker 强杀分别记录软件终止状态。设备实例配置、状态与重启见[实例管理](../api/instances.md)。

Task 服务与 Operation 的请求协议有复用，但它们的协调入口不同；一个计划在 `services` 与 `operations` 中选择一种协调入口。已有项目的适配方式见[扩展编排接口](../system/workflows.md)。

## 仲裁入口与请求契约

图版本 2 的仲裁步骤可直接声明 `arbiter: reception`、`service: drinks` 和 `step_id: order_drink`。当该入口同时省略 `slots` 与 `request`，R2R 从服务原语或组合服务的对象型 `request_schema` 生成完整的仲裁参数契约，并将参数对象绑定为本次服务请求。原语在 `serve(request, context)` 中直接读取业务字段，默认值和约束由框架处理。显式参数或请求映射继续沿用原有语义。

[饮品仲裁示例](../../../r2r/examples/schema_driven_arbitration/README.md) 同时演示对话触发与外部事件触发。两条路径复用同一常驻服务队列，外部按钮经 `on_event.request` 映射后直接调用服务。Python 与 C++ Native 常驻请求原语在处理函数调用前拒绝非法请求，并继续接收后续请求；处理函数内部的业务异常沿用既有故障策略。失败事件和会话记录保留原始请求校验信息。
