# 组合服务与内部数据源

一个服务请求需要经过多个步骤时，可用组合服务封装内部图，并在边界公开输入与结果。同样的内部图也可用于仲裁，为最终判断准备输入。若多个内部步骤需要共享事件或快照，再通过数据源声明类型、生产者和消费规则，供各步骤按名称绑定。

完整 Mock 任务见 [组合迎宾接待配置](../../../r2r/examples/reception_arbitration/composed.yaml)，可以先用 Mock 验证调度和契约链路，再按相同接口为真实麦克风、模型和机器人控制器实现适配器。仲裁配置见[意图仲裁与动态子流程](arbitration.md)。

## 组合服务

服务以 `primitive` 绑定单个原语，或以 `steps` 定义内部图。下例选择 `steps`，因此 `listen` 调用 `asr` 时，`input.audio` 先绑定到本次调用的 `request.audio`，再传给 `recognize`。识别返回的 `text` 由 `result` 映射为公开结果，供下游通过 `steps.listen.result.text` 读取。示例中的音频接入、预处理和识别过程在 `composed.yaml` 中完整展开。

```yaml
services:
  asr:
    steps:
      - step_id: recognize
        action: R2R.Mock.Reception.ASR
        params:
          audio: ${request.audio}
    result:
      text: ${steps.recognize.result.text}

steps:
  - step_id: listen
    service: asr
    request:
      audio: ${input.audio}
```

如果要将 `audio` 设为必填项，并允许调用者传入 `delay_ms`，可在 `asr` 的定义中添加 `request_schema`。字段语法见[调用输入契约](../primitives/primitive-spec.md#调用输入契约)。

```yaml
services:
  asr:
    request_schema:
      type: object
      required: [audio]
      additionalProperties: false
      properties:
        audio: {type: object, description: 待识别的音频片段}
        delay_ms: {type: integer, default: 0}
    steps:
      - step_id: recognize
        action: R2R.Mock.Reception.ASR
        params:
          audio: ${request.audio}
          delay_ms: ${request.delay_ms}
    result:
      text: ${steps.recognize.result.text}
```

声明契约后，计划校验先检查静态输入，随后在动态值完成绑定、内部步骤尚未启动时校验这些值，并把省略的 `delay_ms` 补为 `0`。既有组合省略 `request_schema` 时沿用原有输入规则。由于 Studio 优先显示已声明的公共字段，调整内部步骤名称时可以继续使用原有调用接口。

示例中的 `recognize` 直接绑定原语。当原语实现 `serve()` 并声明 `request_schema` 时，框架会在 Task 启动时为该节点初始化常驻实例，供后续请求复用。仅实现 `execute()` 的节点则在每次调用时执行。实例默认归内部节点所有，因此即使两个内部节点使用相同原语和初始化参数，也会分别管理实例。

当多个组合需要共用同一模型实例时，可在 `services.asr_model.primitive` 声明单原语服务，再让这些组合的内部步骤通过 `service: asr_model` 发起请求。请求虽然由同一实例处理，但每次组合调用仍独立保存自己的内部结果，调用方按各自的步骤 ID 读取公开通道。

内部步骤沿用现有执行和服务接口，用数据引用、`depends_on`、条件信号、`branches` 和有限分组重复组织依赖。组合也可调用其他组合服务，加载时会检查调用关系并拒绝递归环。

组合期限默认 30000 毫秒，可在定义中通过 `timeout_ms` 设置，或由调用方通过 `request_timeout_ms` 覆盖，取值范围为 1..3600000 毫秒，覆盖内部执行与服务排队。调用失败后，框架取消未完成的已派发子步骤并等待停止收束，迟到结果不会用于完成新调用。

如果内部步骤访问设备，应在实际操作设备的叶子上声明 `devices`，由该叶子申请授权。

组合图按 Task 的图版本执行。使用 `graph_version: 2` 时，普通步骤组可以多层嵌套，通过 `context` 接收组输入并以 `result` 公开输出，因此有限子图在组合与普通任务中的依赖规则一致。内部有限分组沿用 Task 的展开规则，条件无限循环和 Intent 仲裁则在 Task 层组织。每个组合定义最多包含 64 个直接成员，每个会话最多创建 4096 个组合实例，同时受既有展开和控制节点上限约束。见[步骤图规则与迁移](arbitration.md#步骤图执行规则与迁移)。

## 内部数据源组件

在 Task、组合服务或仲裁绑定中声明 `data_sources` 后，内部步骤可以引用 Task 级数据源，也可用局部同名定义覆盖外层来源。编辑器和内部步骤继续使用局部名称，运行时会把它解析成带作用域的来源 ID。

```yaml
arbitration:
  primitive: R2R.Example.ReceptionArbiter
  event_sources: [speech]
  data_sources:
    frame:
      type: camera.frame
      delivery: snapshot
      capacity: 32
      max_age_ms: 2000
      max_skew_ms: 300
      schema:
        type: object
        required: [image]
        properties:
          image: {type: object}
  inputs:
    text: ${event.data.text}
    image: ${data_sources.frame.image}
```

示例把相机的 `frame` 声明为快照来源，供仲裁在收到语音事件时读取匹配的图像。原语或适配器完成实际采集，音频、图像和数组等载荷可经 Stream／Blob 传输，事件的 `data` 携带引用和必要的元数据。来源默认以 `kind: event` 接入，并使用规范化后的来源 ID 作为 `binding`，也可接入已有的 signal、pubsub 和 stream 结构化事件。

数据源的 `type` 表示事件类型，`schema` 则约束 `data` 的结构。编辑器可用组件 schema 生成表单，运行时还会检查服务关联、作用域引用和依赖环。当前字段契约支持 `type`、`properties`、`required`、`items`、`enum` 和布尔值 `additionalProperties`，加载时遇到其他校验关键字会报错。见[数据源组件 schema](../../../r2r/schemas/task-data-source-v1.schema.json)。

发布事件时应提供稳定的 `event_id`，以便框架执行去重、身份冲突与新鲜度检查。单个事件封套上限为 60000 字节。

| `delivery` | 消费模型 | `sources.<name>` 的含义 |
| --- | --- | --- |
| `event` | 按到达顺序，分别投递给每个订阅消费者 | 当前触发事件属于该来源时，返回当前事件 |
| `latest` | 缓存时间戳最新的一个样本 | 调用开始时的最新样本，迟到旧样本不会覆盖它 |
| `snapshot` | 保留有界历史，按触发事件时间匹配 | 与事件时间最接近且满足 `max_skew_ms` 的样本 |

`event` 不会将其他来源的旧事件当成本次输入。需要保留其他来源的状态时，显式声明 `latest` 或 `snapshot`。`capacity` 默认 32，范围为 1..1024；`latest` 始终只保留一个样本。默认最大数据年龄为 60000 毫秒，可用 `max_age_ms` 调整；`snapshot` 默认最大时间差为 300 毫秒。

`${data_sources.frame}` 直接返回选中样本的业务载荷，`${data_sources.frame.image}` 读取业务字段。兼容写法 `from: sources.frame` 返回包含 `event_id`、`timestamp_ms`、`source`、`correlation` 和 `data` 的完整事件。调用开始时冻结已选样本，之后的新数据留给后续调用；无匹配数据时引用失败，需要降级时可在绑定中显式提供 `default`。跨设备匹配样本还应采用共同的时间基准。

当前数据源缓存和事件驱动组合由仲裁 Task 会话持有。普通有限 Task 可调用组合服务并传入 `request`；持续订阅、缓存和事件触发目前使用仲裁 Task 的管理路径。服务的模型实例按 Task 范围复用，来源样本与访客状态按会话隔离。

## 生产者与共享消费

普通步骤在激活时解析本次 `request`。如果要让服务在接纳每条新事件后执行一次有限请求，应在单原语服务或组合服务上配置 `on_event`。

当 `on_event.request` 只引用一个可触发事件的数据源时，编译器可以推断触发来源，例如 `on_event: {request: {present: '${data_sources.camera_control}'}}`。使用固定值、`${event.data}` 或多个数据源时，应显式填写 `trigger`。只填 `trigger` 时，服务直接接收当前事件的完整业务载荷。

下例以 `audio_segments` 触发 `asr`，从事件中取出音频并交给 `asr_model` 识别。`speech` 通过 `producer` 接收 `asr` 的结果，各语言理解阶段订阅 `speech` 即可复用识别文本。

```yaml
data_sources:
  audio_segments:
    type: audio.segment.complete
    delivery: event
    schema: {type: object, required: [audio]}
  speech:
    type: speech.final
    delivery: event
    schema:
      type: object
      required: [text]
      properties:
        text: {type: string}
    producer: {service: asr}

services:
  asr_model:
    primitive: R2R.Mock.Reception.ASR
  asr:
    on_event:
      trigger: audio_segments
      request:
        audio: ${event.data.audio}
    steps:
      - step_id: recognize
        service: asr_model
        request:
          audio: ${request.audio}
    result:
      text: ${steps.recognize.result.text}
```

要把识别结果发布到 `speech`，可以像示例一样在来源中配置 `producer.service`，也可以在对应的 `on_event` 服务定义中配置 `publish: {source: speech}`，任选其一。发布发生在事件触发的调用成功后，并保留来源时间戳，通过 `correlation.root_event_id` 和 `parent_event_id` 关联原始输入。若显式调用同一个服务，默认只把结果返回给调用方。

同一事件可分发给多个组合及订阅该来源的仲裁绑定，各组合串行处理自身输入，互不抢走消息；若多个组合引用同一叶子模型服务，则继续由该服务的既有队列串行处理模型请求。

事件触发组合最多同时运行 16 个，请求队列由 `arbitration_limits.pending_events` 限制；达到上限时明确返回背压，不静默丢弃已经接收的语音。

加载时，框架分别校验触发来源与结果发布关系，并拒绝未经约束的事件回路。需要多轮追问时，可沿用业务流程中的条件重复。

如果只暂停业务子流程，感知与仲裁会继续处理输入。如果取消整个会话，运行时会关闭接入并取消各组合请求。

## 仲裁依赖子图

仲裁绑定通过可选的 `steps` 准备输入，再由最终绑定的 `primitive` 或 `service` 执行仲裁。内部步骤完成后，框架将 `inputs` 指定的数据写入只读状态快照的 `context.inputs`，同时保留完整的原始事件身份。

```yaml
arbitration:
  service: vlm
  event_sources: [speech]
  timeout_ms: 3000
  on_error: hold
  steps:
    - step_id: prepare
      service: text_processor
      request:
        text: ${event.data.text}
  inputs:
    text: ${steps.prepare.result.text}
    image: ${data_sources.frame.image}
```

上述 `vlm`、`text_processor` 和 `frame` 由任务另行声明。最终原语仍实现 `arbitrate(event, context)`，通过 `context["inputs"]` 获取准备好的输入，返回标准 Intent 决定。`timeout_ms` 覆盖依赖子图及最终推理的整个尝试，状态版本过期时沿用既有拒绝和重新判断机制。依赖失败进入 `on_error`，不构造成功 Intent。

## 运行观测与跨节点执行

会话报告增加 `COMPOSITION_STARTED`、`COMPOSITION_WAITING`、`COMPOSITION_COMPLETED`、`COMPOSITION_FAILED`，关联组合调用与内部实例。事件触发失败记录 `COMPOSITION_EVENT_FAILED`，发布被拒绝记录 `COMPOSITION_EVENT_REJECTED`，内部叶子继续记录原有执行、设备授权和终态。

会话协调器负责管理组合依赖、结果投影、终态、控制步骤、仲裁及设备授权边界。内部有限原语可通过 `target` 或 `requirements` 部署到其他已认证的就绪节点。显式指定远端的原语服务拥有者也可以部署到对应节点，并继续使用常驻服务的就绪与请求通道。

跨节点执行 `race` 时，协调器收齐所有败方的停止确认后才放行下游。重新竞价则要求旧节点确认执行尚未开始并撤销许可，之后才能转移。仲裁活动中的普通原语可使用检查点恢复，恢复时仍绑定原执行节点、Daemon 实例及原语契约。

由于缓存、模型结果及分组状态归当前会话管理，Daemon 重启后需要重新建立这些状态。组合调用以 `after_step` 的步骤边界作为整体恢复依据，内部叶子的检查点单独管理。

## 内部实例与调用上下文

在设计内部原语契约时，将模型路径、资源选项等稳定值放入 `args`，可从 Task 的 `input` 或会话 `context` 取值。音频、图像和提示词等逐次输入由 `request_schema` 声明，调用时才从 `request`、`event` 或上游结果绑定。校验会拒绝在初始化参数中引用这些逐次值。同步输出通过 `result_channels` 声明，供组合映射为公开结果。

未声明 `request_schema` 的旧原语保持有限执行，也可显式注册为公开原语服务，但框架不会自动推测旧版 `args` 中各字段属于初始化配置还是调用输入。

内部常驻实例随会话启动和释放，因此取消单次请求时可以保留模型。超时从入队等待开始计算，结果不明时应按原请求查询，运行时不会自动重试。为让取消正确收束，原语仍需协作检查 `context.cancelled()`，设备操作还须提供真实停止凭证。

这些实例在所分配的节点运行，由会话协调器管理。单原语服务与内部常驻实例合计最多 32 个，组合定义也计入服务定义数量限制。由于 Python 常驻实例会占用 Worker，规划容量时要为它们以及并行的有限步骤一并预留进程。

业务字段通过 `request_schema` 声明，调用关联所需的只读身份则由框架通过 `context` 提供。

| 属性 | 含义 |
| --- | --- |
| `invocation_id` | 当前一次原语调用的身份，同一批的不同节点各不相同 |
| `parent_id` | 发起本次调用的组合调用身份；Task 直接调用时为空 |
| `batch_id` | 本次处理批次；同一组合调用及其嵌套调用沿用相同批次 |
| `invocation` | 上述三项的独立副本，修改副本不影响框架身份 |

普通 Task 顶层步骤共享会话批次，有限重复组的每一轮和每次公开组合调用则有独立批次。即使嵌套调用沿用同一批次，内部结果也仍按实际调用编号保存。通常连接命名通道即可传递结果，需要显式关联批次时可绑定 `invocation.batch_id`。

例如，相机和关节原语可以并行采样，通过 `serve(request, context)` 返回框架提供的 `context.batch_id` 和设备真实采样时间。VLA 原语收到三路图像与关节通道后，先用批次标识关联本次调用，再按设备时间戳检查数据新鲜度和最大时间偏差。

如果请求涉及图像等大载荷，可用已有的 Stream／Blob 链路传输数据，内部常驻节点在请求和结果中传对应引用。校验器会拒绝在提升后的节点直接配置 `inputs/outputs` 隧道，并提示改用请求引用，使隧道连接到实际执行原语。

在同一套事件接入机制中，单原语服务也可直接声明触发来源和发布目标，持续来源与事件管理仍由仲裁 Task 承载。

```yaml
services:
  asr:
    primitive: R2R.Mock.Reception.ASR
    on_event:
      trigger: prepared_audio
      request:
        audio: ${event.data.audio}
    publish: {source: visitor_speech}
```

也可在 `visitor_speech` 数据源中写 `producer: {service: asr}`，两种形式选择一种。Studio 修改服务的发布目标时会统一这两个声明位置，作为一次可撤销编辑；关闭事件触发会同时清除它的发布关联。

## 公开接口与管理能力

组合服务通过公开契约接收请求和返回结果，运行时可查询整体状态，再展开到实际处理请求的内部实例。契约和查询方式见[子流程与原语的统一接口](interfaces.md)。

在 Studio 中，折叠时可查看服务或仲裁入口，展开后可编辑内部步骤、结果通道和条件信号。数据源与接口的编辑入口见 [Studio 接入](../studio/README.md)。

## 跨节点动态子流程

组合服务与仲裁活动中的有限叶子使用普通步骤的 `target` 或 `requirements` 配置执行位置：

```yaml
graph_version: 2
services:
  understand:
    steps:
      - step_id: recognize
        action: R2R.Audio.Recognize
        target: robot_b
        params:
          audio: '${request.audio}'
      - step_id: classify
        action: R2R.Text.Classify
        depends_on: recognize
        params:
          text: '${steps.recognize.result.text}'
    result:
      intent: '${steps.classify.result.intent}'
steps:
  - step_id: understand
    service: understand
    request:
      audio: '${input.audio}'
```

示例中的节点 UUID、原语及请求字段应替换为实际部署声明。执行节点先登记计划、确认启动，再执行单次激活；协调器验证终态身份并提交结果后，才释放下游依赖。同一终态回执重传按内容去重，结果不明时保留故障状态，不自动重执行动作。动态终态使用有界控制消息，超过约 60 KiB 的结果按失败处理；大数据通过 Blob 或 Stream 引用传递。

请求取消与实际停止分别查询。取消会传播到远端激活，`stop_confirmation` 反映停止确认情况；超时、节点退出和通信异常均按已有会话与执行状态处理。设备动作的真实停止仍由设备控制回执证明。能力查询及运行轨迹导出见 [Harness](../api/harness.md)。
