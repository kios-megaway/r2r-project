# Task 仲裁与动态子流程

Task 仲裁持续接收外部事件，并结合运行状态选择、切换或恢复子流程。无论仲裁逻辑由规则、状态机、LLM 还是 VLM 实现，都可在 Task 或分组头部声明仲裁绑定，再用普通原语、服务和步骤编排实际执行。

要查看这两部分如何配合，可以运行动态迎宾接待任务。`r2r/examples/reception_arbitration/` 包含规则仲裁器以及语音、VLA 和设备 Mock，源码中的完整分组还可供编辑器实现参考。见[动态迎宾接待](../../../r2r/examples/reception_arbitration/tasks.yaml)。

多轮模型仲裁的配置、能力查询、澄清和输出接口见[上下文对话仲裁](conversational-arbitration.md)，整体设计与验收目标见[上下文对话仲裁与能力集成](../../design/conversational-arbitration.md)。

以服务调用为意图入口时，可从[服务契约驱动的饮品仲裁](../../../r2r/examples/schema_driven_arbitration/README.md)开始：在原语中声明 `request_schema`，任务仅填写 `arbiter` 与 `service`，由编译器生成参数契约和请求绑定。该示例同时包含模型参数、外部对话、按钮点单与 `serve(request, context)` 的完整实现。

## 步骤图执行规则与迁移

新建任务使用 `graph_version: 2`，使普通任务、仲裁子流程、组合服务和仲裁准备图中的有限步骤遵循同一套依赖规则。结果引用自动建立数据就绪依赖，`depends_on` 和 `waits.start` 补充控制依赖。数组位置仅用于组织配置，因此不相互依赖的根步骤可以并行，步骤组也可和同层步骤或其他组并行。

```yaml
graph_version: 2
steps:
  - step_id: capture
    action: R2R.Mock.Reception.Text
    params: {text: '  hello  '}
  - step_id: normalize
    context:
      text: {from: steps.capture.result.text}
    steps:
      - step_id: trim
        action: R2R.Mock.Reception.Text
        params:
          text: {from: context.text}
    result:
      text: {from: steps.trim.result.text}
  - step_id: consume
    action: R2R.Mock.Reception.Text
    params:
      text: {from: steps.normalize.result.text}
```

示例由 `capture` 提供 Mock 文本输入，并在组激活前通过 `normalize.context` 绑定上层数据；组内步骤读取 `context.text` 处理后，再由 `result` 公开结果供外部读取。这段有限子图既可用于普通任务或组合服务，也可放入仲裁任务的 Intent 子流程。组嵌套最多 16 层，展开后的既有节点与命名长度限制继续生效。

同一对节点可同时保留数据连线与控制连线，其中传值引用本身建立数据依赖；多个前置条件默认按 AND 组合，需要 OR 时显式声明逻辑表达式。

分支选择后，未选中的路径及其后继标记为跳过，既不满足成功依赖，也不产生业务输出，因此对这些路径的数据引用不会被伪造为空值。需要等待已执行和已跳过路径共同汇合时，可引用 `step_id.__settled__`。

仲裁的 Intent 入口由意图激活，`on_intent` 组使用意图作为入口依赖；`depends_on/waits` 用于普通结构组。普通结构组可配置依赖、上下文、结果及结果分支。有限次数重复继续使用有限组规则；仲裁的事件等待循环继续使用 `repeat.until/wait_for`，两类循环各自遵循对应作用域的执行约束。

并行结构组共享父流程的切换与恢复边界。局部仲裁的切换只作用于对应子树，旁边的独立结构组继续运行；根仲裁可切换整个业务活动。新快照增加 `active` 列表，元素包含 `parent_instance_id` 与 `structural`，自定义仲裁器可据此识别并行活动；原有 `current/paused/queued` 保留。

**旧任务省略 `graph_version` 或使用 `1` 时保持原执行规则。** 旧仲裁中的结构组隐含列表屏障：组等待前段调用结束，后续步骤等待组结束。升级时应先把这些关系转为显式依赖，再设置 `graph_version: 2`。

Studio 的“当前作用域设置 → 任务设置”提供“升级并保留原顺序”。它将旧屏障转换为 `.__settled__` 依赖，保留已有 AND／OR 条件、数据引用和注释，并支持撤销。新建 Studio 任务和 CLI 普通任务默认生成图版本 2。

脚本可使用 `r2r.task_graph.migrate_task_graph(plan)`，它返回副本并保持重复迁移结果不变。C++ 对应 `r2r::collab::migrate_task_graph`。离线转换整个 YAML／JSON 文档：

```bash
PYTHONPATH=r2r/r2r_core/python_runtime python3 -m r2r.task_graph old_tasks.yaml --output upgraded_tasks.yaml
```

安装 SDK 后可省略 `PYTHONPATH`。YAML 命令需要 PyYAML，JSON 使用标准库。输出必须是新文件，源文件及已有输出文件均保留；命令会重新序列化 YAML，保留注释请使用 Studio。迁移负责顺序转换，迁移结果仍需通过正常计划校验与业务回归。

## 公开输入与 slots 契约

公开消息和意图 slots 分别遵循各自的契约。`r2r_msgs/msg/Prompt` 声明 `text`、`image_urls` 和 `images`，因此客户端只填写文本时，消息规范化仍可能自动补入两个空数组。仲裁器是否将这些字段传入 slots，要以已安装原语的公开说明为准。

若现有 Rule 的契约明确要求将全部 `event.data` 复制到 slots，而任务作者只能修改 Task，应在入口声明完整接收字段，再按服务请求契约映射业务参数。以下片段沿用速查指南已安装的 `textlab` 原语，其中 `main` 应绑定实际选用的 Rule；该 Rule 须返回 `normalize` 意图：

```yaml
graph_version: 2
data_sources:
  dialogue:
    type: r2r_msgs/msg/Prompt
    external: input
    target: arbitrators.main
services:
  normalizer:
    primitive: R2R.Acme.Normalize__acme
steps:
  - step_id: normalize
    arbiter: main
    slots:
      text: {type: string, required: true}
      image_urls: {type: array}
      images: {type: array}
    service: normalizer
    request:
      text: ${context.intent.slots.text}
```

把该片段合入已声明 `arbitrators.main` 的 Task。输入业务载荷 `{"text": "  coffee  "}` 规范化为 `{"text": "  coffee  ", "images": [], "image_urls": []}` 后，原样透传的 slots 可通过上述入口契约；服务只收到 `{"text": "  coffee  "}`，预期返回 `text: coffee`。`text` 是本例必填字段，两个图片数组按消息接收，不传给文本服务。若入口只声明 `text`，透传的图片字段会作为 unknown slot 被拒绝，框架不会静默丢弃这些字段。

也可以选择公开契约明确按意图字段构造 slots 的规则实现。实现仅返回 `{"text": ...}` 时，入口可只声明 `slots.text`；有权编写这种原语时，推荐继承 `r2r.Arbitrator`，其 v2 方法可写为：

```python
import r2r
from r2r.arbitration import intent, wait


class TextArbiter(r2r.Arbitrator):
    def arbitrate(self, event, context):
        if event.get("source") == "dialogue":
            text = event.get("data", {}).get("text", "")
            if text.strip():
                return intent("normalize", {"text": text})
        return wait()
```

该方法只选择已声明的 `text`，相同 Prompt 输入预期得到 `{"decision": {"kind": "intent", "intent": "normalize", "slots": {"text": "  coffee  "}}}`；空文本和生命周期事件返回等待。注册此类时仍需完整 spec，并声明 `arbitration_protocol: r2r.arbitration.v2`。Task 编写者可依据这一公开行为选择已安装实现。

## 原语接口

新建仲裁原语推荐继承 `r2r.Arbitrator` 并实现 `arbitrate(event, context)`，在完整 spec 中声明 v2 协议。框架根据方法覆盖发现 `supports_arbitration`，使用 `setup()` 初始化一次，连续调用仲裁方法，结束时执行 `teardown()`。

```python
import r2r
from r2r.arbitration import intent, wait


@r2r.primitive(
    name="R2R.Example.RuleArbiter", version="1.0.0", author="MyTeam",
    spec={"summary": "接待规则", "args": [], "inputs": [],
          "outputs": [], "waits": [], "emits": [],
          "arbitration_protocol": "r2r.arbitration.v2"},
)
class RuleArbiter(r2r.Arbitrator):
    def arbitrate(self, event, context):
        if event["type"] == "speech.final":
            text = event["data"]["text"]
            if "喝水" in text:
                return intent("drink", {"beverage": "water"})
        return wait()
```

仲裁输入包括记录事件编号、会话、接入顺序、类型、来源、时间戳和 `data` 的 `event`，以及包含冻结的 `base`、`current`、`paused`、`queued` 和 `allowed_intents` 的独立状态快照 `context`（v2 状态版本位于 `base.state_version`）。仲裁方法根据两者返回决定，由运行时校验后提交实际状态变化；直接修改快照不会改变执行状态。v2 返回的调度决定位于 `decision` 对象中，下表列出该对象的字段。

| 返回类型 | 写法 | 作用 |
| --- | --- | --- |
| 选择意图 | `kind: intent`、`intent`、可选 `slots` | 进入已声明的子流程 |
| 更新请求 | `kind: update`、`slots`、可选 `target` | 更新当前或指定可见活动的槽位 |
| 取消活动 | `kind: cancel`、可选 `target`、`reason` | 取消当前或指定活动，等待执行收束 |
| 等待 | `kind: wait`、`reason: no_change` | 本轮不改变活动，继续等待输入 |
| 未处理 | `kind: unhandled`、可选 `reason` | 转交上层仲裁器，根层记录后继续等待 |

`target` 使用上下文提供的活动实例编号。重复选择同一 Intent 默认更新已有活动；允许独立新建时，分组声明 `allow_new_instance: true`，决定使用 `new_instance: true`。已派发的请求保持自己的数据快照，关闭更新窗口的修改会产生 `ARBITRATION_REJECTED`。

## Task 配置

下例将前面的 v2 规则原语命名为 `reception`，保留显式事件路由。新建模型仲裁任务优先采用[上下文对话仲裁的精简配置](conversational-arbitration.md#编排简写与默认行为)：显式选择仲裁 `primitive`，并通过 `params.model` 传入模型配置，单个根级 v2 仲裁器可省略重复的事件路由，入口以 `arbiter: reception` 选择命名绑定。

```yaml
graph_version: 2
arbitrators:
  reception:
    primitive: R2R.Example.RuleArbiter@1.0.0
    params: {}
    event_sources: [speech]
    timeout_ms: 5000
    on_error: hold

event_sources:
  speech:
    kind: event
    binding: lobby_asr.final
    type: speech.final

services:
  robot:
    primitive: R2R.Example.Robot

steps:
  - step_id: drink
    arbiter: reception
    slots:
      beverage: {type: string, enum: [water, coffee], required: true}
    transition: {mode: insert, after_success: resume, after_failure: hold}
    resume: {mode: after_step}
    steps:
      - step_id: deliver
        service: robot
        devices: [robot01.arm]
        request:
          beverage: {from: context.intent.slots.beverage}
```

`arbitrators.reception` 也可使用 `service: brain` 引用 `services` 中具备仲裁接口的常驻实例。引用时沿用服务的初始化参数和普通端口绑定。`services.brain` 支持与 step 相同的 `inputs/outputs/waits/emits/depends_on` 字段；新任务直接使用 `event/context`、普通端口和授权观察服务；旧 `arbitration.inputs/steps` 保留原有准备语义，并在计划校验中提示迁移，不再作为新任务的推荐配置。配置和接口分工见[仲裁是原语的可选能力](interaction-endpoint.md#仲裁是原语的可选能力)。同一实例的 `serve()` 和 `arbitrate()` 串行执行；耗时业务调用和实时仲裁宜采用不同服务绑定。

分组通过 `on_intent` 登记入口，等待事件激活。普通步骤和服务调用可放在同一分组。每次调用都有新的执行编号，结果引用 `steps.<step_id>.result.<channel>` 解析到当前分组实例与轮次。结构分组的完成结果可通过 `steps.<group_id>.result` 引用。

Task 可以声明 `entry: welcome`，在初始化步骤完成后进入指定 Intent。省略入口时等待外部事件。`finish_when: {intent: goodbye}` 在根级指定子流程成功完成后结束会话；未声明时保持接收事件，直到显式取消或达到会话时限。

## 动态事件接入

ASR 只需把最终转录提交到一个共享来源。各语言理解阶段复用该来源，通过仲裁上下文判断当前提问与意图。

| `kind` | `binding` 含义 | 接入方法 |
| --- | --- | --- |
| `event` | 部署使用的逻辑来源名 | `emit_task_event()` 或 Daemon `task_event` 命令 |
| `signal` | Task 内的 `step_id.port` | 从已登记原语的带编号信号封套转为事件 |
| `pubsub`／`stream` | 最终事件的精确 Pub/Sub topic | 适配器发布 JSON 事件封套，可用 `{session}` 展开会话编号 |

这里的 `stream` 接入的是流适配器输出的结构化事件。音频、图像和大数组继续通过既有 Stream／Blob 传输，事件中携带其引用。运行时不直接将二进制流解释为语音文本。

原语可在 ASR 的最终转录回调中提交：

```python
self.emit_task_event(
    "speech", {"text": transcript},
    event_id=utterance_id,
    event_type="speech.final",
    correlation={"turn_id": turn_id},
)
```

也可在 CLI 中执行 `task_event <session_id> speech @event.json`，或通过 Daemon IPC 提交 `task_event`：

```json
{
  "session_id": "sess_dyn_12345678",
  "source": "speech",
  "event": {
    "event_id": "asr-42",
    "type": "speech.final",
    "data": {"text": "先介绍公司，稍后选饮品"}
  }
}
```

事件必须包含稳定的 `event_id` 和对象类型的 `data`，并可附带 `correlation` 与 `timestamp_ms`。重传时保留原编号和内容，同一来源中编号与内容均相同的事件返回 `duplicate`，编号相同而内容冲突的事件则被拒绝。

接入队列满时返回 `event_backpressure`，来源适配器应保留事件并按业务策略处理。SDK 发布返回值表示本地发布结果，运行时的接收拒绝则记录在会话事件中。

仲裁器每次提交一个决定。多目标请求可选择已声明的复合子流程，也可先通过澄清获取下一步目标。

## 切换与恢复

| 配置 | 行为 |
| --- | --- |
| `transition.mode: insert` | 收束并暂停当前活动，执行新活动，默认成功后恢复父活动 |
| `transition.mode: replace` | 收束并取消当前活动，执行新活动 |
| `transition.mode: enqueue` | 保持当前活动，将请求加入有界队列 |
| `after_success: resume` | 优先返回暂停的父活动，再处理排队请求 |
| `after_success: wait` | 保留暂停关系，等待后续显式意图 |
| `after_failure: hold` | 保留失败状态，阻止继续派发业务动作 |

`resume.mode: after_step` 等当前步骤确认结束，在步骤边界切换。`checkpoint` 协作取消当前调用，保存进度，再用新编号恢复调用。`restart_step` 要求原语显式声明可重入，设备命令不允许自动重放。

使用检查点的原语在 spec 中声明：

```json
{"resumption": {"checkpoint_version": "1", "restartable": false}}
```

响应取消时返回受管检查点，恢复输入仍通过普通参数／请求绑定：

```python
if context.cancelled():
    return context.result(
        {"ready": False, "value": {}},
        success=False,
        checkpoint={"schema_version": "intro.v1", "next_section": section},
    )
```

```yaml
request:
  resume_from: {from: context.resume, default: null}
```

检查点位于结果封套，独立于 `result_channels`。运行时核对原语身份、版本和恢复契约；普通原语的远端恢复还固定原执行节点和 Daemon 实例，契约来自实际执行节点的能力目录。原节点重启、版本变化、停止未确认或检查点不兼容时保留失败／未知状态，不转移节点或自动重放。原语负责检查资源版本和业务进度是否兼容。并行步骤分别保存自己的检查点。设备停止由关联的 `stop_receipt` 和控制器回执确认；超时、检查点返回和 Worker 强杀分别记录对应的软件状态。

普通原语的检查点恢复使用 `params.resume_from: ${context.resume}`；原语服务调用使用上述 `request.resume_from`。`restart_step` 同样校验实际执行器与可重启声明。组合服务调用采用 `after_step`，内部检查点不自动合成为组合服务的整体检查点。

## 条件追问与层级仲裁

循环在显式分组内声明，每轮创建新的调用编号。继续条件成立时等待新事件，再根据新输入发起下一轮提问。

```yaml
- step_id: choose
  repeat:
    until: {from: steps.ask.result.ready}
    wait_for: speech
    max_iterations: 100
    timeout_ms: 120000
  steps:
    - step_id: ask
      service: dialogue
      request:
        slots: {from: context.intent.slots}
        turn_id: {from: context.turn_id}
```

每轮提示播放前记录 `turn_id` 并发布 `ACTIVITY_TURN_STARTED`，提示期间到达的回答先更新槽位，待提示结束后再以新轮次继续，已开始的请求不重复派发。新话语先经过仲裁，再根据更新后的槽位开始下一轮；携带过期 `correlation.turn_id` 的回答会被拒绝。

若回答期间切换到其他 Intent，原询问实例及其轮次随父活动保留，恢复时继续使用该实例自己的历史结果。

子分组可绑定自己的仲裁器。事件先交给活动路径上最内层订阅该来源的仲裁器，`unhandled` 再向父层传递。框架的取消命令独立于模型决策队列，可在模型推理期间取消任务。

## 同层多仲裁器

`graph_version: 2` 支持在任务或子流程中用 `arbitrators: {reception: {...}, guide: {...}}` 声明平级仲裁器。每个本层意图分组通过 `arbiter: reception` 或 `arbiter: guide` 指定归属；单个 `arbitration` 与 `arbitrators` 在同层互斥。仲裁器直接使用 v2 普通原语接口，绑定本层子流程。

模型只获得归属自己的意图及活动控制视图；越权选择、更新和取消会被接纳校验拒绝。不同事件来源按订阅路由，共享来源要求不同整数 `priority`（-1000..1000，默认 0），按值从高到低依次判断，只有 `unhandled` 继续传递。活动生命周期事件只通知所属仲裁器。内层作用域仍先于外层。

平级绑定共用本层活动调度、资源占用、对话及数据上下文。模型决策按顺序接纳，业务执行由 `insert/replace/enqueue` 与步骤依赖组织。完整配置、契约查询和 Studio 操作见[同一作用域的平级仲裁器](conversational-arbitration.md#同一作用域的平级仲裁器)。

## 组合服务与内部数据源

服务可以使用 `steps` 封装多个原语，仲裁绑定可用 `steps` 准备输入、用 `inputs` 交给最终 `arbitrate()`。`data_sources` 声明数据结构、事件消费、最新值或时间快照，内部通过 `sources.<name>` 绑定，便于编辑器折叠组合并减少主画布连线。

可执行配置与运行边界见 [组合服务与内部数据源](composed-services.md)，完整音频、ASR、相机和仲裁 Mock 链路见 [组合迎宾接待](../../../r2r/examples/reception_arbitration/composed.yaml)。

## 观测与运行边界

会话报告提供 `ARBITRATION_DECIDING`、`ARBITRATION_DECIDED`、`ARBITRATION_STALE_DECISION`、`ARBITRATION_ERROR`，以及 `ACTIVITY_WAITING`、`ACTIVITY_PAUSING`、`ACTIVITY_PAUSED`、`ACTIVITY_RESUMED` 和活动终态。执行结果还记录实际 activation 与检查点，便于将画布中的定义节点对应到每次执行。

本版使用单个本地 Daemon 协调，启动时要求协调器空闲。事件队列、暂停深度、排队活动与总激活次数均有上限，可通过 `arbitration_limits` 配置。任务取消及 Daemon 重启后不自动重放活动。Python 与 C++ Native 均支持 `arbitrate()`，可直接绑定仲裁原语，或引用声明了仲裁能力的常驻服务。C++ 签名为 `Json arbitrate(const Json& event, const Json& context)`，执行能力由插件实际导出的方法确定；具体接口见[Python 与 C++ 请求原语](../../../r2r/docs/developer/native-handlers.md)。

使用常驻服务时，Worker 池需要容纳所有常驻 owner，并为普通 Python step 留出执行位置。示例使用四个常驻 owner，测试配置六个 Worker。设备状态为 `UNKNOWN` 时继续保留占用，通过既有设备查询和核对流程处理。


## 统一数据源与外部接口

任务的公开输入输出统一在 `data_sources` 声明：`external: input|output|duplex` 控制方向，`type` 使用已注册的标准消息类型。`kind: stream` 按数据源名连接原语端口，`delivery: latest|snapshot` 提供有效上下文采样；事件输入通过 `target: arbitration` 或 `target: arbitrators.<名称>` 自动连接仲裁器。公开仲裁输出使用 `type: r2r_msgs/msg/Json` 与 `target: arbitration`，承载公开文本增量、提交、撤销和输出回执。

`arbiter: <名称>` 自动将步骤声明为意图入口，默认意图名为 `step_id`；单仲裁器同样在 `arbitrators` 中命名并通过该名称引用。单个 action/service 可直接写在入口步骤中，多步流程使用已有的 `steps` 结构。`on_intent` 仍支持显式别名。服务和步骤共用现有的参数、端口、能力契约及设备授权。

SDK 提供 `InteractionClient.ports()/write()/read()`，HTTP 对应 `/ports`、`/inputs`、`/outputs`，同机管理接口为 `SessionClient.io()` / Daemon `session_io`。权限、标准消息封装、游标与缓存容量参见项目手册 `docs/developer-guide/tasks/interaction-endpoint.md`。示例使用 `examples/reception_arbitration/compact.yaml` 和 `peers.yaml`；较早示例继续用于兼容验证。


## 跨节点执行与证据查询

仲裁活动的普通有限叶子支持现有 `target`、`requirements` 放置约束，协调器负责活动生命周期和依赖结果提交，执行节点负责具体原语。仲裁器本身、控制步骤和设备授权仍处于协调器边界。请求超时或取消后，先检查终态和 `stop_confirmation`，结果不明时由应用确认现场状态。

仲裁能力绑定与 Sidecar 能力目录共用 `r2r.capability.v1`，内容由原语 spec 推导；执行轨迹关联输入事件、决定、活动和子步骤。查询、分页导出及离线断言见 [Harness](../api/harness.md)。
