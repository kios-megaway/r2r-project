# 组合服务与仲裁依赖子图

状态：首版组合运行时已实现，后续目标与执行边界以开发手册为准。日期：2026-11-11。

本文补充 [Task 仲裁与子流程设计](task-arbitration.md)，将服务和仲裁的实现范围从单个原语扩展到 step 子图。组合 service、仲裁输入子图、事件触发以及内部数据源已有首版实现。可执行语法与限制见 [组合服务与内部数据源](../developer-guide/system/composed-services-and-data.md)，本文保留总体目标与扩展要求。

## 1. 组合边界

一个服务可以由多个原语组成。例如，ASR 服务内部依次完成音频读取、预处理和模型推理，对外提供文本通道。一个仲裁绑定也可以先调用 ASR、相机、规则过滤或其他服务，再由具有 `arbitrate()` 的原语生成最终决定。仲裁仍按既有契约返回 Intent，由调度器管理业务子流程。

组合内部继续使用普通 action step、service 调用、结果通道和条件信号，复用 Task 已有的分支与重复语义。服务与仲裁描述子图的用途和边界，子图成员沿用原有执行方式。实现复用同一套子图编译、实例管理和调度逻辑，沿用现有 Worker。

| 对象 | 对外契约 | 内部实现 |
| --- | --- | --- |
| 原语服务 | `serve(request, context)` 与声明的结果通道 | 一个常驻原语实例 |
| 组合服务 | 相同的请求、结果通道和调用终态 | 一次请求对应一个 step 子图实例 |
| 原语仲裁 | `arbitrate(event, context)` 与标准决定 | 一个具备仲裁能力的常驻原语实例 |
| 组合仲裁 | 相同的事件、状态快照和标准决定 | 依赖子图完成后调用最终仲裁原语 |

外部调用者仍写 `service: asr`，引用 `steps.listen.result.text`。子图路径属于组合内部，调用者通过公开通道获取结果。组合本身无需额外的 Python 转发原语，也不占用一个持续等待子步骤的 Worker。

## 2. ASR 与 VLM 的数据关系

接待任务需要同时表达持续感知和单次处理。音频采集持续产生带编号的音频片段，ASR 对每个片段运行一次组合子图，将最终文本提交到共享事件来源。VLM 仲裁订阅最终文本事件，按该事件的时间和关联信息读取相机快照，完成一次判断。其他语言理解消费者订阅同一文本来源，复用已经完成的转录。

```mermaid
flowchart LR
    subgraph ASR[ASR 组合服务]
        A[音频读取 step] --> B[预处理 step]
        B --> C[ASR 模型调用 step]
    end
    M[持续音频采集原语] -. 音频片段事件 .-> A
    C -. 最终文本事件 .-> S[(共享语音事件来源)]
    S -. 同一来源的独立订阅 .-> L[其他语言理解服务]
    subgraph ARB[接待仲裁绑定]
        F[相机快照调用 step] --> V[VLM 仲裁原语]
        R[规则过滤 step] --> V
    end
    S -. 触发并冻结本次文本 .-> R
    S -. 按事件时间取图 .-> F
    V --> I{标准 Intent 决定}
    I -. 调度器激活与切换 .-> D[饮品 step 分组]
    I -. 调度器激活与切换 .-> T[参观 step 分组]
```

ASR 也可按普通请求调用：调用者提交音频引用，等待文本结果。两种方式使用同一个组合定义与相同的底层模型实例。事件触发负责决定何时调用子图，普通请求负责显式调用子图，两者均有独立的请求编号和结果作用域。

VLM 仲裁需要一次已有音频的转录时，可以直接调用 ASR 组合服务。处理已转录的语音事件时，则使用事件中的文本，避免为每次判断重新录音或重复转录。

## 3. 配置形态

`services.<id>.steps`、组合级 `result`、`on_event`、`publish`，以及 `arbitration.steps`、`arbitration.inputs` 已接入首版解析与调度。内部数据源进一步收敛为 `data_sources`，支持类型 schema、`producer` 和 `event`／`latest`／`snapshot` 消费，具体写法见开发手册。

### 3.1 组合服务

服务定义在 `primitive` 和 `steps` 两种实现中选择一种。单原语定义保持现有语法；组合定义通过 `result` 映射公开的命名通道，内部引用继续使用 `from`。

```yaml
event_sources:
  audio_ready:
    kind: event
    binding: lobby_audio.segment
    type: audio.segment.complete
  visitor_speech:
    kind: event
    binding: lobby_asr.final
    type: speech.final

services:
  audio:
    primitive: R2R.Example.Audio
  asr_model:
    primitive: R2R.Example.ASRModel
  camera:
    primitive: R2R.Example.Camera
  vlm:
    primitive: R2R.Example.MultimodalArbiter

  asr:
    on_event:
      trigger: audio_ready
      request:
        audio: {from: event.data.audio}
    steps:
      - step_id: read_audio
        service: audio
        request:
          operation: read_segment
          audio: {from: request.audio}
      - step_id: recognize
        service: asr_model
        request:
          audio: {from: steps.read_audio.result.audio}
    result:
      text: {from: steps.recognize.result.text}
    publish:
      source: visitor_speech
      type: speech.final

steps:
  - step_id: start_audio
    service: audio
    request: {operation: start_capture}
```

示例中的音频原语负责异步采集和片段缓存，`start_capture` 返回就绪状态后持续发布片段事件，`read_segment` 按引用读取该片段。设备接入者实现这些业务操作，框架负责组合请求、编号和调度。音频大数据通过既有 Stream／Blob 机制传输。

`on_event` 是组合服务的可选触发绑定。每个消费者分别接收来源事件，避免多个消费者竞争取走同一条消息。框架先登记订阅，再执行采集启动步骤；启动失败时按明确的初始化错误终止，防止遗漏最初输入。服务也可省略该绑定，仅接受普通 service step 请求。

`publish` 将事件触发调用成功后的公开通道映射为一个派生事件的 `data`。框架生成派生事件编号，保留来源事件、时间与 correlation 的关联。普通显式调用默认只返回结果，避免同时发布事件导致重复触发。业务失败、取消或部分结果不会被发布为最终转录；部分转录需要独立的通道与事件类型。

外部调用组合服务的写法与原语服务相同：

```yaml
- step_id: listen
  service: asr
  request:
    audio: {from: steps.record.result.audio}

- step_id: understand
  service: intent
  request:
    text: {from: steps.listen.result.text}
```

`record` 和 `intent` 是调用方另行定义的步骤与服务。可视化编辑器按公开通道生成端口，组合内部的 step ID 对调用方不可见。

### 3.2 组合仲裁

仲裁绑定保留原有的 `primitive` 或 `service` 作为最终决策者，可选增加 `steps` 组织数据依赖。依赖子图完成后，框架绑定 `inputs` 并通过 `context.inputs` 交给 `arbitrate(event, context)`。原始事件保持完整，便于事件身份校验和后续追踪。

```yaml
arbitration:
  service: vlm
  event_sources: [visitor_speech]
  timeout_ms: 3000
  on_error: hold
  steps:
    - step_id: capture
      service: camera
      request:
        operation: snapshot
        timestamp_ms: {from: event.timestamp_ms}
        max_skew_ms: 300
    - step_id: filter
      action: R2R.Example.SpeechFilter
      params:
        text: {from: event.data.text}
  inputs:
    text: {from: steps.filter.result.text}
    image: {from: steps.capture.result.image}
```

相机原语负责按其契约返回符合时间范围的缓存帧或明确失败。`timestamp_ms`、`max_skew_ms` 是本示例相机请求的业务字段。采集跨设备时须使用共同的时间基准或已校准的时钟偏移，不能直接比较不同设备的本地时钟。

最终原语继续实现以下接口，输入由框架注入，不需要转发用的 `serve()`：

```python
def arbitrate(self, event, context):
    text = context["inputs"]["text"]
    image = context["inputs"]["image"]
    return self.model.decide(
        text=text,
        image=image,
        allowed_intents=context["allowed_intents"],
    )
```

`inputs` 由声明的绑定完整生成，原语按需使用；内部 `steps` 结果只属于本次仲裁调用。`timeout_ms` 约束从开始处理该事件到提交决定的整个仲裁尝试，覆盖依赖子图、服务排队和最终推理，各子调用继承剩余期限。业务上的未命中仍由最终原语返回 `unhandled`，依赖失败按 `on_error` 处理。

## 4. 数据与逻辑依赖

组合子图沿用显式 `depends_on`、通道引用隐含的数据依赖和既有条件信号。编译器在组合边界内解析引用、校验通道并推导拓扑顺序。例如相机取帧与文本过滤可以并行，最终 VLM 调用等待两者成功。分支和重复采用已有 Task 语义，不将运行时循环误判为静态依赖环。

组合服务的输入根为 `request`，组合仲裁的输入根为本次 `event` 和只读 `context`，内部结果根为 `steps`。各次请求分别持有这些根，禁止通过内部结果路径读取其他请求。需要共享的数据通过显式服务调用、事件或数据通道传入，模型实例复用本身不共享访客状态。

调用图中的递归引用、静态步骤依赖环和事件发布回路分别校验。`asr → vlm → asr` 的递归服务调用应在加载时拒绝。事件回路若用于重复交互，必须通过已有显式循环或受限触发规则表达，并具备退出条件、次数或时间上限。首轮实现拒绝未经约束的事件回路。

## 5. 调用身份与并发

组合只创建一次请求的子图实例，底层原语服务按 Task 既有生命周期初始化。多个组合或业务流程引用同一个 `asr_model` 时，复用该服务绑定的模型实例；声明不同的绑定表示独立实例，不能仅因原语名称相同就合并具有不同参数或资源的模型。

每次调用关联 Task 会话、组合调用、父调用、来源事件、内部步骤及轮次，内部叶子执行仍使用新的执行编号。多个消费者复用同一个输入事件，分别拥有自己的处理结果和取消状态。派生事件携带可追溯的根事件身份，重复投递不得重复创建已经接受的组合实例。

默认串行访问同一个常驻原语实例，复用现有服务排队。组合请求等待叶子服务时由调度器保留状态，释放调度执行资源。事件输入、取消命令和设备回执接收必须保持可用，不能依赖一个长期阻塞的协调步骤轮流处理。后续并发能力由原语明确声明，并要求 request context 隔离，不能默认重入同一模型对象。

事件驱动组合与当前业务子流程是两个独立的运行范围。业务子流程暂停时，感知与仲裁继续工作；Task 取消时，统一停止本会话订阅、组合请求和采集所有者。共享叶子服务的其他有效调用保持自己的生命周期。

## 6. 快照、超时与异常

处理一次事件时冻结该事件、输入通道版本、相机帧身份和调度状态版本。后续数据只能触发新的处理或显式更新，不能覆盖已经派发给 VLM 的输入。状态变化后，沿用已有过期决定拒绝和重新判断机制。重新判断可以复用仍有效的观察快照，需要重新取数时则生成新的尝试编号并记录关联。

| 情况 | 处理要求 |
| --- | --- |
| 音频丢失或读取失败 | 组合失败，记录失败叶子与来源事件，不产生成功转录 |
| 相机没有符合要求的帧 | 明确依赖失败，或执行显式配置的降级分支 |
| 模型排队超过期限 | 返回超时并取消未派发步骤，迟到结果不提交 |
| VLM 推理时流程状态变化 | 按状态版本拒绝旧决定，重新判断仍有效事件 |
| 用户切换业务流程 | 感知订阅继续运行，旧业务请求按既有停止和恢复语义收束 |
| 子步骤取消后仍在运行 | 跟踪叶子终态，迟到结果只用于收束，不完成新请求 |
| 组合内部操作设备 | 在实际叶子步骤申请设备授权，停止回执和 UNKNOWN 占用规则保持有效 |
| 事件输入持续过快 | 在组合实例与叶子服务队列设置上限，按来源策略背压、合并或丢弃并记录 |

语音最终文本默认按事件保留顺序，不能用图像的“只保留最新帧”策略覆盖未处理话语。系统可以为画面刷新采用合并策略，但一次仲裁使用的帧一旦选定就保持不可变。重试默认仅适用于明确声明可重复执行的读取与推理操作，设备动作沿用原有幂等和停止边界。

## 7. 可视化映射

主任务画布将 ASR 显示为一个具有音频输入、文本输出的服务节点，将接待仲裁显示为具有语音与视觉依赖的仲裁头部。展开服务或仲裁后，编辑器展示内部原有 step 图。界面通过服务名称、通道名和输入绑定配置共享依赖，按需显示跨图数据连线。

编辑器使用同一套通道连线、信号条件、分支和循环控件。仲裁的最终原语带有仲裁能力标识；保存时仍保留完整的依赖子图与终端绑定。布局折叠不会改变执行语义，多个来源的连接必须能在依赖视图中追溯。

## 8. 实现与验收

实现先补齐通用子图调用与结果投影，再将服务请求和仲裁依赖接入同一执行器，最后加入事件触发与共享发布。静态展开只能复用结构，运行时仍须为每次调用建立独立实例、结果和取消范围。解析器、编译器与 SDK 的能力声明应同步更新，运行手册只在对应实现及测试完成后加入可执行语法。

验收扩展现有迎宾接待用例，至少覆盖以下场景：

| 场景 | 必须验证的结果 |
| --- | --- |
| 音频读取、预处理、ASR 推理组成服务 | 普通 step 获得公开文本通道，内部步骤按依赖执行 |
| 一个转录供多个消费者使用 | 一次采集和转录，多个订阅者各收到事件且结果隔离 |
| ASR 与相机共同驱动 VLM 仲裁 | VLM 仅收到同一事件关联、满足时间要求的输入 |
| 两个音频事件交错、模型迟到 | 文本、图像、请求编号和对话轮次均不串用 |
| 介绍期间提出饮品请求 | ASR 和视觉依赖保持运行，原有暂停、递送、恢复语义成立 |
| 感知子图中的普通与 service step 混用 | 相同的结果绑定、条件信号和错误传播生效 |
| 两个组合引用同一模型服务 | 模型初始化一次，请求分别编号并按能力串行或排队 |
| 条件分支与重复读取 | 复用既有分支和循环语义，未满足条件时不派发 VLM |
| 依赖缺失、超时、取消与设备 UNKNOWN | 错误定位到叶子，迟到结果隔离，设备占用按证据收束 |
| 递归调用、静态依赖环和事件回路 | 加载时明确拒绝无法执行或没有约束的定义 |
| 事件洪峰与繁忙叶子服务 | 达到上限时策略明确，取消及控制请求仍可处理 |
| 可视化折叠、展开及源码往返 | 外部通道稳定，内部依赖与最终仲裁绑定完整保留 |
