# 上下文对话仲裁

任务图内的仲裁器通过 `arbitrate(event, context)` 选择已配置的业务分组。启用 `r2r.arbitration.v2` 后，运行时把能力契约、当前和暂停的活动、未解决输入及近期对话交给仲裁器，供它决定澄清、等待、启动、更新或取消活动。上述接口用于运行中的任务，生成任务图的模型使用独立的规划入口。

## 配置模型与任务

仲裁器是普通原语的专门化，模型配置属于原语初始化参数。新任务显式使用 `primitive` 选择实现，并通过 `params.model` 传入模型配置；任务内使用 `arbitrators.<名称>` 命名绑定，步骤通过 `arbiter: <名称>` 绑定。`endpoint` 是兼容 chat completions 的完整接口地址，`api_key_env` 指向执行节点 Worker 可读取的环境变量，任务中只保存变量名。

如果需要自定义仲裁原语，继承 `r2r.Arbitrator`，并在 spec 的 `args` 中声明对象型 `model` 参数。SDK 的 `setup()` 从 `self.params["model"]` 初始化适配器，继承的 `arbitrate(event, context)` 负责模型调用、协议与文本流发布。复用通用能力时可直接继承默认实现，派生能力标记由框架生成。需要扩展行为时可覆盖仲裁或监测方法，并继续使用同一套原语生命周期与端口。

命名绑定与原语实现的关系如下，两种绑定形式按需选择：

```yaml
arbitrators:
  reception:
    primitive: R2R.Core.ConversationalArbiter@0.1.0
    params:
      model:
        endpoint: http://127.0.0.1:8000/v1/chat/completions
        model: robot-arbitrator
        api_key_env: ROBOT_MODEL_API_KEY
        stream: true
```

```yaml
services:
  brain:
    primitive: R2R.Core.ConversationalArbiter@0.1.0
    params:
      model:
        endpoint: http://127.0.0.1:8000/v1/chat/completions
        model: robot-arbitrator
        api_key_env: ROBOT_MODEL_API_KEY
arbitrators:
  reception:
    service: brain
```

两种绑定方式都以 `reception` 作为任务内仲裁名。其中第二种方式通过名为 `brain` 的服务引用 `primitive` 指定的实现。两种方式均由 R2R 托管会话内的实例、初始化和释放，因此步骤都写 `arbiter: reception`，公开输入则可用 `target: arbitrators.reception` 路由。

通用适配器使用 SDK 提供的标准提示词向模型说明 JSON 响应结构、参数和事件规则，其中 `decision` 是带 `kind` 的对象。模型返回的 JSON object 经 SDK 和运行时校验，每次仲裁预算内只发起一次模型请求。完整上下文超过预算时，适配器返回错误，再按任务的 `on_error` 处理。

任务配置维护端点、模型名、预算和可选的补充约束 `policy`，标准协议部分继续由 SDK 提供。实际 API key 从环境变量读取，校验会拒绝任务中的 `api_key` 字段。

任务继续使用已有的 `services`、`slots` 和设备绑定，`arbiter` 直接声明意图入口。下面的 `RobotAdapter` 表示部署中提供饮品能力的普通 service：

```yaml
id: conversational_reception
graph_version: 2
data_sources:
  visitor_speech:
    type: r2r_msgs/msg/Prompt
    external: input
    target: arbitrators.reception
  reply:
    type: r2r_msgs/msg/Json
    external: output
    target: arbitration
arbitrators:
  reception:
    primitive: R2R.Core.ConversationalArbiter@0.1.0
    params:
      model:
        endpoint: http://127.0.0.1:8000/v1/chat/completions
        model: robot-arbitrator
        api_key_env: ROBOT_MODEL_API_KEY
        stream: true
services:
  robot:
    primitive: R2R.Example.RobotAdapter@1.0.0
steps:
  - step_id: drink
    name: 饮品服务
    description: 为访客准备所选饮品
    arbiter: reception
    service: robot
    devices: [robot01.arm]
    request:
      beverage: ${context.intent.slots.beverage}
    slots:
      beverage:
        type: string
        enum: [water, coffee]
        required: true
        description: 访客选择的饮品
```

`visitor_speech` 接收 Prompt 文本，例如业务载荷 `{"text": "我想喝咖啡"}`。消息规范化后可能自动带有 `image_urls: []` 和 `images: []`，但此入口的 slots 只声明必填的 `beverage`，模型应从文本提取 `{"beverage": "coffee"}`，服务收到的请求为 `{"beverage": "coffee"}`。信息不足时先澄清，再提交满足枚举的饮品值。

使用公开契约要求原样透传 `event.data` 的第三方 Rule 时，Task 的 slots 应接收其实际输出，再按服务契约绑定请求。文本服务可参考[透传文本的完整字段声明](arbitration.md#公开输入与-slots-契约)；饮品入口则选择公开契约明确支持饮品提取的实现。

### 编排简写与默认行为

任务作者主要维护数据源、业务入口、参数契约及实际服务绑定。R2R 汇总运行时状态、候选能力和对话上下文，内置仲裁原语提供模型调用与协议提示词，任务直接使用这些能力。

| 配置 | 简写或默认行为 |
| --- | --- |
| `data_sources.<名称>.external` | 声明公开读写方向，内部与外部共用消息类型和数据源名称 |
| `data_sources.<名称>.target` | 自动连接根仲裁器或指定命名仲裁器 |
| `arbiter: <名称>` | 自动声明意图入口，默认意图名为 `step_id` |
| 入口直接填写 `action/service` | 单次调用省去嵌套 `steps`；多步子流程仍使用 `steps` |
| 服务意图同时省略 `slots/request` | 图版本 2 从服务的对象型 `request_schema` 取得完整参数契约，将参数对象直接绑定为本次请求 |
| 省略根仲裁器的 `event_sources` | 仅有一个根级 v2 仲裁器时，订阅 Task 已声明且 `delivery: event` 的来源；不会自动创建来源或订阅 latest/snapshot 数据 |
| `on_intent: true` | 以分组 `step_id` 作为唯一意图名；多个别名仍使用列表 |
| 省略仲裁超时与错误策略 | `timeout_ms: 5000`、`on_error: hold` |
| 省略分组切换与恢复策略 | `transition: {mode: insert, after_success: resume, after_failure: hold}`、`resume: {mode: after_step}` |
| 省略模型预算 | 请求超时 2000 ms、上下文上限 131072 字节、响应上限 65536 字节、输出 token 上限 1024 |

`graph_version: 2` 保持显式，以免改变旧任务的执行顺序语义。命名仲裁器通过数据源 `target` 路由；局部仲裁及已有任务继续支持显式事件订阅；`event_sources: []` 表示不订阅外部事件，不会触发推导。`stream` 默认关闭，需要异步文本输出时显式设为 `true`。较慢的模型可按部署情况同时增加模型与仲裁超时。

新任务直接读取 `event.data`，使用运行时 `context`、`context.sources`、普通原语端口及授权的 `observations` 获取证据。`arbitration.inputs` 和 `arbitration.steps` 保留兼容，但计划校验会返回 `legacy-arbitration-preparation` 警告。这些字段具有准备执行、缓存和超时语义，运行时不会自动删除或改写旧任务。普通 `services.<name>.inputs` 仍是标准端口接线，不属于上述兼容字段。

可直接修改并测试的精简示例见 [compact.yaml](../../../r2r/examples/reception_arbitration/compact.yaml)。该示例使用模型端点占位和 Mock 服务，不会控制真实设备。

Studio 可直接导入该配置。画布、意图选项和事件复选框展示推导后的结果，导出时保留原始简写；调整事件选择后才写入显式订阅列表。新任务的仲裁面板只展示事件、判断器和意图去向，旧任务已有的准备图仍可展开编辑。重命名使用默认意图名的入口 ID 时，Studio 保留原有公开意图名，外部调用继续使用该名称。

### 服务契约驱动的参数绑定

直接调用服务的意图入口可以只写 `step_id`、`arbiter` 和 `service`。服务原语的 `request_schema`，或组合服务的公开 `request_schema`，同时承担仲裁参数说明与服务请求校验的职责：

```yaml
graph_version: 2
# 同一任务还需声明 arbitrators.reception 和 services.drinks。
steps:
- step_id: order_drink
  arbiter: reception
  service: drinks
```

当入口同时省略 `slots` 和 `request` 时，编译器保留完整请求 Schema，包括必填字段、默认值、范围、嵌套约束、可选字段及 `additionalProperties`，向模型提供该参数契约。仲裁结果经运行时校验、补齐默认值后，整体作为 `serve(request, context)` 的 `request`。参数推导与绑定生成在任务编译阶段完成，普通非仲裁任务沿用原执行路径。

显式配置 `slots` 或 `request` 会保留原有映射语义，不与自动推导混用。需要改名、常量或跨多个步骤转换时，使用显式写法；未声明对象型请求契约的服务继续按已有规则配置。完整的仲裁原语、服务实现、外部事件入口及对照配置见[服务契约驱动的饮品仲裁](../../../r2r/examples/schema_driven_arbitration/README.md)。Studio 提供只读的自动参数预览与模型参数编辑，查看或导出不会补写重复字段。

“来点喝的”可以生成待澄清草案和问题，回答“咖啡”后再形成具有完整 slots 的 Intent。业务分组中的请求绑定继续由调度器处理。能力作者只维护原有接口和业务说明。

slots 支持 `type/required/enum`，以及可选的 `description/default/schema`。`schema` 使用现有请求契约支持的 JSON Schema 子集，例如数值范围、对象属性、数组元素和长度。简写与 `schema` 中重复声明的字段必须一致，默认值在加载时验证，并在新活动接纳时填充。slots、分组 `request_schema`、原语初始化参数和通信端口分别保留自己的作用域。

v2 会话在编译时将原语引用解析为精确版本。直接绑定时，模型配置位于 `arbitration.params.model` 或 `arbitrators.<名称>.params.model`；通过 `service: brain` 引用已有服务时，模型配置位于 `services.brain.params.model`，引用处不再填写 params。原有顶层 `arbitration.model` 和命名绑定中的同层 model 仅作为兼容简写，编译器将其归一化为原语参数，不再作为推荐入口。同一实例只配置一份模型参数。模型配置可选择内联参数或兼容的 `params.profile` 部署文件，两种来源互斥；新任务推荐直接填写内联参数。需要选择竞标 profile 时，显式使用 `requirements.profile`。v1 保留已有 profile 行为。

## 同一作用域的平级仲裁器

需要多个仲裁器共同组织一个业务作用域时，使用 `arbitrators` 命名映射；每个意图入口用 `arbiter` 选择本层的仲裁器。原有的单仲裁器 `arbitration` 写法继续可用，同一作用域只选择其中一种。

```yaml
graph_version: 2
event_sources:
  speech: {}
  guide_request: {}
arbitrators:
  reception:
    primitive: R2R.Core.ConversationalArbiter@0.1.0
    params:
      model:
        endpoint: https://model.example/v1/chat/completions
        model: receptionist
        api_key_env: ROBOT_MODEL_API_KEY
    event_sources: [speech]
  guide:
    primitive: R2R.Core.ConversationalArbiter@0.1.0
    params:
      model:
        endpoint: https://model.example/v1/chat/completions
        model: guide
        api_key_env: ROBOT_MODEL_API_KEY
    event_sources: [guide_request]
services:
  robot:
    primitive: R2R.Example.ReceptionActivity@0.1.0
steps:
  - step_id: drink
    arbiter: reception
    on_intent: true
    slots:
      beverage: {type: string, enum: [water, coffee], required: true}
    steps:
      - step_id: confirm
        service: robot
        request:
          operation: ask_drink
          slots: ${context.intent.slots}
  - step_id: introduce
    arbiter: guide
    on_intent: true
    steps:
      - step_id: explain
        service: robot
        request: {operation: introduce}
```

`reception` 的意图集合为 `drink`，`guide` 的意图集合为 `introduce`。两者直接绑定本层子流程，业务定义路径保持为 `/task/steps/drink` 和 `/task/steps/introduce`。任务根和普通子流程作用域均可声明，每层支持 1–16 个具备 v2 协议的命名仲裁器。图版本 2 可在子流程中独立配置仲裁器。声明 `arbitrators` 的作用域完成初始化后持续等待事件，直到被取消、替换或会话结束；若需执行后立即返回的有限步骤组，应使用普通分组。每个仲裁器也可使用普通的 `primitive` 或 `service` 绑定，并保留端口、主动监测、取证和文本输出能力。

### 事件与执行规则

- **不同来源**：按各自的 `event_sources` 路由。多仲裁器通过显式列表订阅外部事件，省略列表时外部订阅为空；内部监测和活动生命周期事件仍按各自规则产生。
- **相同来源**：订阅同一来源的仲裁器必须设置互不相同的 `priority`，范围为 -1000..1000，默认 0。数值高者先处理，只有返回 `unhandled` 才交给同层的下一个，随后才向外层传递。`wait`、澄清或意图决定均停止传递；错误按对应绑定的 `on_error` 处理，不自动转交。
- **生命周期**：活动完成、失败等事件交给该活动所属的仲裁器，不向所有平级仲裁器广播。
- **共享调度**：平级仲裁器共用本层的活动、资源和切换规则。模型决策按顺序接纳，业务执行由 `insert/replace/enqueue` 及图依赖控制。

例如两者都订阅 `speech` 时，可以给 `guide` 设置 `priority: 10`、给 `reception` 设置 `priority: 0`。`guide` 对其职责之外的话语返回 `unhandled`，再由 `reception` 判断。嵌套作用域先按内层优先规则路由，同层再按 `priority` 排序。

### 契约与编辑

模型收到的 `contract.intents`、`allowed_intents` 和活动控制视图按 `arbiter` 归属过滤。接纳校验检查意图与活动归属，越权更新或取消同级仲裁器活动的请求会被拒绝。会话对话历史和任务数据源属于共享上下文；安全租户应在独立的部署与访问控制层隔离。

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 arbitration describe <session_id> /task/arbitrators/reception
./bin/r2r_cli --url ws://127.0.0.1:30928 arbitration describe <session_id> /task/arbitrators/guide
```

`SessionClient.arbitration_describe(session_id, scope_path=...)` 使用相同路径。`/task` 保留汇总契约，`arbitrators` 字段列出命名仲裁器的契约路径；嵌套配置则在所属分组路径下增加 `/arbitrators/<name>`。错误记录包含仲裁器名和契约路径，方便定位。

Studio 分别显示两个仲裁节点及各自连线，可通过“所属仲裁器”调整入口归属。在图版本 2 的单仲裁任务中点击“添加仲裁”，原绑定迁移为 `arbitrators.main`，原意图自动归属 `main`，原有推导订阅保存为显式列表。新增绑定默认不订阅外部事件，按需要选择来源；重命名会同步本层归属引用，删除仍被子流程引用的仲裁器会提示先重新分配。

完整示例见 [peers.yaml](../../../r2r/examples/reception_arbitration/peers.yaml)。

## 能力契约与上下文

运行时根据作用域的所有候选 Intent 生成 `r2r.arbitration.contract.v1`，包含业务说明、slots schema、结果契约、切换和恢复规则、精确原语引用、公开接口及设备依赖。作用域路径采用 `/task/steps/<step_id>`，保持源定义的身份。

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 arbitration describe <session_id>
./bin/r2r_cli --url ws://127.0.0.1:30928 arbitration describe <session_id> /task/steps/reception
```

对应 Python 接口位于 `SessionClient`：

```python
from r2r import SessionClient

sessions = SessionClient(socket_path="/path/to/daemon.sock")
page = sessions.arbitration_describe(session_id, scope_path="/task", limit=64)
while page["next_after"] is not None:
    page = sessions.arbitration_describe(
        session_id, scope_path="/task", after=page["next_after"], limit=64
    )
```

`total` 表示意图总数，`next_after` 为后续游标；分页应在 `next_after` 为 `null` 时停止。`complete` 仅表示本次响应一次性包含整份带明细的契约，分页的最后一页也可能为 `false`。`contract_sha256` 标识整份静态契约。`details=False` 省略绑定明细，适合先查询完整候选索引。执行中的模型适配器使用完整上下文；上下文超预算会明确报错。

可用性视图将相关服务实例、设备占用和未知部署依赖映射为 `AVAILABLE/WAITING/BLOCKED/UNKNOWN`。接纳时重新检查相关可用性摘要，实际派发继续通过现有设备授权机制。设备忙且当前作用域内的活动均与该资源无关时，新请求保持依赖等待，状态变化后重新仲裁。有当前活动时，`enqueue` 请求进入有界队列，`insert/replace` 请求按照声明的切换边界等待或停止当前活动，之后再申请设备。`BLOCKED` 状态仍保持依赖等待；未确认的物理停止不会被活动切换绕过。

## 自定义 Python 和 C++ 仲裁器

自定义规则或模型适配器显式声明 `arbitration_protocol: r2r.arbitration.v2`，推荐继承 `r2r.Arbitrator` 并实现仲裁方法。调用层自动复制本次冻结的 base。以下方法对应前文的 `visitor_speech` Prompt 输入和 `drink.slots.beverage`，仅识别两个固定文本；需要自由表达理解时使用模型仲裁器。

```python
import r2r
from r2r.arbitration import clarify, intent, wait


class DrinkArbiter(r2r.Arbitrator):
    def arbitrate(self, event, context):
        if event.get("source") != "visitor_speech":
            return wait()
        text = event.get("data", {}).get("text", "").strip()
        beverage = {"喝水": "water", "咖啡": "coffee"}.get(text)
        if beverage is None:
            return clarify("drink", {}, "喝水还是咖啡？",
                           ["beverage"], [event["event_id"]])
        return intent("drink", {"beverage": beverage})
```

输入 `{"text": "咖啡"}` 时，预期 slots 为 `{"beverage": "coffee"}`；输入 `{"text": "来点喝的"}` 时先追问。此实现从文本生成声明过的饮品字段，图片默认数组保留在输入消息中。

```cpp
#include <r2r/primitive.hpp>

r2r::Json arbitrate(const r2r::Json& event,
                    const r2r::Json& context) override {
    if (event.value("source", "") != "visitor_speech") {
        return r2r::arbitration::wait();
    }
    const auto text = event.at("data").value("text", "");
    if (text != "喝水" && text != "咖啡") {
        return r2r::arbitration::clarify(
            "drink", r2r::Json::object(), "喝水还是咖啡？",
            {"beverage"}, {event.at("event_id")});
    }
    return r2r::arbitration::intent(
        "drink", {{"beverage", text == "咖啡" ? "coffee" : "water"}});
}
```

`wait()` 在当前作用域消费决定；`wait("dependency")` 保留待满足的需求。`unhandled` 继续向父作用域转交。每轮最多提交一个调度决定，澄清问题与调度变更互斥。运行时校验目标、slots、证据身份、更新窗口、切换状态和资源占用。

v1 仲裁器继续返回原有的 `intent/update/cancel/unhandled` 对象。SDK、Native Worker 和调度器根据原语声明选择协议。Native v2 原语使用本次 SDK 编译，导出描述符自动携带 v2 能力位；Worker 在加载时检查该能力。Daemon 的 `status.runtime_features` 提供支持协议列表。

## 对话、文本输入与输出回执

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 conversation snapshot <session_id>
./bin/r2r_cli --url ws://127.0.0.1:30928 conversation events <session_id> 0
./bin/r2r_cli --url ws://127.0.0.1:30928 conversation watch <session_id>
./bin/r2r_cli --url ws://127.0.0.1:30928 conversation reply <session_id> visitor_speech utterance_001 "来点喝的"
```

```python
snapshot = sessions.conversation_snapshot(session_id)
page = sessions.conversation_events(session_id, after=0, limit=100)
sessions.conversation_reply(
    session_id, "visitor_speech", "咖啡", event_id="utterance_002",
    clarification_id=snapshot["pending"]["clarification_id"],
)
```

`event_id` 支持相同内容的幂等重试。`clarification_id` 可选，传入后会校验草案是否仍有效。新输入、业务状态变化或相关实例变化使过期决定失效，原始输入保留用于重判。依赖准备图的结果按事件和作用域缓存，重判复用同一次准备结果。

对话记录采用有界内存账本，保留未解决输入、澄清草案、近期对话和输出状态。默认保留最多 256 条记录、8 MiB 记录内容、64 个未解决输入和 256 个输出身份。会话最多接纳 65536 个决定身份和 4096 个重置身份，达到容量边界时返回明确错误或背压。分页的 `first_cursor/truncated` 表达保留范围。澄清使用五分钟单调时钟预算，超时生成运行时反馈。

当前会话使用 `anonymous_session` 身份，控制权对应已有的可信 Daemon 接入权限。对话查询随活动会话保留，会话被移除后通过已有任务日志查询执行事件。多人身份映射、细粒度参与者权限及持久对话恢复属于后续交付范围。

文本客户端使用输出的 `output_id` 提交回执：

```python
sessions.conversation_output_receipt(session_id, output_id, "COMPLETED")
sessions.conversation_reset(
    session_id, request_id="reset_001",
    expected_input_revision=snapshot["input_revision"],
)
```

输出支持 `PENDING/ACCEPTED/STARTED/COMPLETED/CANCELLED/FAILED/UNKNOWN`。终态保持固定。UNKNOWN 表示接纳结果待核实，运行时保留原输出身份，由部署侧查询原请求与执行回执完成核查。重置清理对话上下文及待澄清需求，执行活动和未确认输出继续保留各自状态。

## 绑定语音服务

在 v2 仲裁绑定中配置输出 service：

```yaml
arbitrators:
  reception:
    primitive: R2R.Core.ConversationalArbiter@0.1.0
    params:
      model:
        endpoint: http://127.0.0.1:8000/v1/chat/completions
        model: robot-arbitrator
        api_key_env: ROBOT_MODEL_API_KEY
        stream: true
    event_sources: [visitor_speech]
    interaction:
      service: speech_output
      timeout_ms: 5000
```

`speech_output` 接收标准 service 请求，字段为 `output_id/conversation_id/decision_id/text/kind`，终端结果使用同一个 `output_id`，并返回 `status: COMPLETED/CANCELLED/FAILED/UNKNOWN`。服务收到取消后，通过已有 InvocationContext 停止播报并返回确认回执。

新的文本输入可取消等待投递的问题，并请求停止正在执行的播报。业务活动继续遵循自己的取消、停止确认和恢复规则。提交后输出回执待确认时保留 UNKNOWN，部署侧通过原输出身份核查实际播报结果。

`inform` 使用受控模板。当前接纳规则支持 `accepted/waiting`，以及带运行时生命周期证据的 `completed/stopped`。开始、依赖受阻和澄清过期的专用反馈需要相应运行时证据，其中澄清过期由账本生成。

## 运行与验证

普通任务沿用原有执行路径。对话账本、模型调用、依赖可用性检查和语音输出队列按 v2 会话启用。

协议结构见 [arbitration-v2.schema.json](../../../r2r/schemas/arbitration-v2.schema.json)，设计和后续范围见[上下文对话仲裁与能力集成](../../design/conversational-arbitration.md)。端到端测试使用真实 Daemon/Worker 和确定性模型 HTTP 服务，覆盖 Python 与 Native 协议、补参、过期决定和语音取消。真实模型的业务理解质量按独立场景集验收。

## 真实模型验证

`r2r/tests/real_model_arbitration/` 提供独立的真实模型验证工具，使用真实 Daemon 和 Worker 执行 Mock 机器人任务。通过参数指定模型、接口和本地凭据文件，测试记录每次输入、完整能力上下文、模型原始响应、运行时接纳结果、Mock 执行与停止回执，并生成逐场景报告。

语义场景与故障注入分开统计。测试任务覆盖澄清、改口、检查点恢复、排队、取消、会话结束、能力分页、输入去重和预算约束。生成的报告与模型响应应放在本地忽略目录，凭据不写入任务、报告或代码。

同一时刻存在用户输入与活动生命周期事件时，v2 运行时优先处理用户输入，已失效的生命周期快照在其后重判。模型以当前 `event` 为本次处理对象，`input_events` 提供上下文，不应在生命周期事件中抢先执行另一个尚待处理的用户请求。

## 外部交互与主动观察

外部应用可使用[稳定交互入口](interaction-endpoint.md)，通过 HTTP 提交文本、非阻塞地查询状态并订阅 SSE，内部会话与澄清编号由网关管理。通用仲裁器支持受控观察请求与多模态图片引用。语音文本流为暂定输出，完整响应接纳后提交，新输入或错误使旧输出撤销。


### 仲裁器内的主动监测

Python v2 仲裁原语可继承 `r2r.Arbitrator`，在同一原语中实现 `monitor(sample, context)` 和 `arbitrate(event, context)`。任务用 `arbitration.monitor` 绑定标准相机或传感器主题，R2R 自动完成订阅、节流、新鲜度检查、稳定窗口、冷却和清理。检测结果通过内部事件进入原有仲裁流程，外部应用仍只提交文本、查询状态与订阅 SSE。接口、并发约束和 YAML 示例见[仲裁器内的主动监测](interaction-endpoint.md#仲裁器内的主动监测)。


## 统一数据源与外部接口

任务的公开输入输出统一在 `data_sources` 声明：`external: input|output|duplex` 控制方向，`type` 使用已注册的标准消息类型。`kind: stream` 按数据源名连接原语端口，`delivery: latest|snapshot` 提供有效上下文采样；事件输入通过 `target: arbitration` 或 `target: arbitrators.<名称>` 自动连接仲裁器。公开仲裁输出使用 `type: r2r_msgs/msg/Json` 与 `target: arbitration`，承载公开文本增量、提交、撤销和输出回执。

`arbiter: <名称>` 自动将步骤声明为意图入口，默认意图名为 `step_id`；单仲裁器同样在 `arbitrators` 中命名并通过该名称引用。单个 action/service 可直接写在入口步骤中，多步流程使用已有的 `steps` 结构。`on_intent` 仍支持显式别名。服务和步骤共用现有的参数、端口、能力契约及设备授权。

SDK 提供 `InteractionClient.ports()/write()/read()`，HTTP 对应 `/ports`、`/inputs`、`/outputs`，同机管理接口为 `SessionClient.io()` / Daemon `session_io`。权限、标准消息封装、游标与缓存容量参见项目手册 `docs/developer-guide/tasks/interaction-endpoint.md`。示例使用 `examples/reception_arbitration/compact.yaml` 和 `peers.yaml`；较早示例继续用于兼容验证。
