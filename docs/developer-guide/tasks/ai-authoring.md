# AI 编写与人工审核

原语的 handler 和数据边界按 [AI 编写原语与人工审查](../primitives/ai-authoring.md)验证，再使用本页规则连接任务。

[任务编排](README.md) · [开发速查指南](../quick-reference.md) · [English](../../en/developer-guide/tasks/ai-authoring.md)

R2R 将任务编写、校验和执行分成可独立调用的阶段。AI 根据已安装原语的契约生成完整 Task，开发者结合执行预览核对业务顺序、数据来源、部署约束和实例复用，再提交审核过的内容。本章沿用速查指南的 `textlab` 工程，所有命令均在 SDK／Runtime 包根目录执行，CLI 通过 WebSocket 连接节点。

## 编写规则与字段归属

新任务显式声明 `graph_version: 2`，并为每个步骤设置作用域内唯一、稳定的 `step_id`。步骤在文件中的排列便于阅读，实际执行顺序由依赖决定：结果引用会建立数据依赖，`depends_on` 等待指定步骤成功，`waits` 则绑定原语声明的等待端口和具名信号。互不依赖的根步骤可以并行，因此审核时应同时查看输入引用和显式条件。

| 编写对象 | 实现与输入 | 审核重点 |
| --- | --- | --- |
| Task | `input` 提供启动输入，`steps` 描述业务图 | 输入值、图版本和并行根节点 |
| 普通原语步骤 | `action` 选择能力，`params` 填写参数 | 所选版本、参数契约和业务结果 |
| 服务调用步骤 | `service` 选择已声明的服务，`request` 提供本次请求 | 初始化配置、共享实例与本次请求的区别 |
| 普通子流程 | `steps` 封装内部图，`context` 传入命名值 | 子图边界、输入契约和公开返回 |
| 数据端口 | `inputs`、`outputs` 连接 Stream／Blob | 消息类型、传输方式和生产消费关系 |
| 业务返回 | `result_channels` 声明通道，子图用 `result` 映射返回值 | 公开名称、类型与下游引用 |

生成器优先使用 `${路径}` 引用完整值；需要默认值或显式类型时，使用 `{from: 路径, default: 值, type: 类型}`。已有 `$ref` 等兼容形式仍可读取，新任务采用这一组主写法，便于比较修改前后的业务含义。Task 的机器可读字段定义见 [Task Schema](../../../r2r/schemas/task-plan-v2.schema.json)，具体功能组合与生命周期见[步骤图](step-graphs.md)、[服务调用](services.md)和[组合服务](composed-services.md)。

仲裁入口通过 `arbiter: <名称>` 选择当前作用域 `arbitrators` 中声明的仲裁器。即使任务只有一个仲裁器，也要填写名称，这样审核者可以直接对应声明和调用；布尔值 `true`、`false` 会被校验拒绝。

## 编写前确认公开契约

生成前先把已安装原语的完整声明和公开行为说明交给 AI，确认下列边界，再填写 Task。作者只能修改 Task 时，应按现有仲裁器的行为声明输入和 slots；若选择其他已安装实现，则同步按该实现的契约调整映射。

| 确认项 | Task 中的对应关系 |
| --- | --- |
| 仲裁绑定与决定 | 在 `arbitrators.<名称>` 声明实现，以 `arbiter: <名称>` 选择入口，并核对原语使用的仲裁协议和意图名 |
| 公开输入 | 核对 `data_sources` 的名称、消息类型、方向和 `target`；`Prompt` 的文本位于 `data.text`，规范化后还可能自动出现默认的 `image_urls: []`、`images: []` |
| slots 来源与字段 | 核对仲裁器是按意图契约构造 slots，还是原样透传全部 `event.data`，并声明实际返回的字段、类型和必填项 |
| 服务调用 | 从服务的公开 `request_schema` 和行为说明确认请求字段及返回通道；初始化配置放在服务 `params`，本次业务数据放在步骤 `request` |

例如，已安装 Rule 的公开说明若要求“将 event data 复制到 slots”，文本消息即使只提交 `{"text": "  coffee  "}`，规范化后的 slots 也可能带有两个图片数组。此时在现有 Task 的意图入口声明全部接收字段，并仅将服务需要的文本映射到请求：

```yaml
# 同一任务已声明 arbitrators.main、services.normalizer 和路由到 main 的 dialogue 输入。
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

预期该入口接纳 `{"text": "  coffee  ", "image_urls": [], "images": []}`，而服务只收到 `{"text": "  coffee  "}`。这三个 slots 对应公开消息字段，其中 `text` 必填，两个数组按输入接收。若改选公开契约明确按字段筛选的规则实现，只返回 `{"text": ...}` 时可仅声明 `slots.text`。显式 slots 仅接纳已声明字段。完整的[仲裁输入与 slots 示例](arbitration.md#公开输入与-slots-契约)说明了两种实现的区别。

## 生成完整草稿

先完成速查指南中的文本原语和节点启动，再把以下内容保存为 `projects/textlab/review-plan.json`。AI 生成时应同时获得原语目录及完整声明，填写这里的完整对象，包括任务输入、服务定义和步骤之间的关系。

```json
{
  "id": "review_text",
  "graph_version": 2,
  "input": {"text": "  coffee  "},
  "services": {
    "normalizer": {"primitive": "R2R.Acme.Normalize__acme"}
  },
  "steps": [
    {
      "step_id": "normalize",
      "service": "normalizer",
      "request": {"text": "${input.text}"}
    },
    {
      "step_id": "count",
      "action": "R2R.Acme.Count__acme",
      "params": {"text": "${steps.normalize.result.text}"}
    }
  ]
}
```

`normalize` 使用共享文本整理服务处理任务输入，`count` 再读取其字符串结果。后一条结果引用同时建立执行依赖，因此本例中两个步骤按先整理、后计数的顺序运行，预期业务结果为 `text: coffee` 和 `count: 6`。新增独立根步骤时，该步骤可以与文本处理并行。

## 严格校验与执行预览

节点已经启动时，通过在线校验读取当前加载的原语契约。以下命令执行校验并显示审核摘要：

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 validate --strict --review @projects/textlab/review-plan.json
```

需要供 AI 或开发工具消费完整结构时，加入 `--json`：

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 --json validate --strict --review @projects/textlab/review-plan.json
```

`data.valid` 表示校验结论，`data.issues` 包含规则代码、步骤 ID、字段与 JSON Pointer。例如参数引用错误可定位为 `/steps/1/params/text`，类型冲突还会给出 `expected_type` 和 `actual_type`，供工具定点修正。YAML 文件采用相同的任务规则，加载器会保留加引号的字符串，并在发现重复键时报告行列位置。

`--strict` 要求图版本 2、稳定步骤 ID 和完整原语契约，并将普通原语的未知参数视为错误。基础校验也会拒绝未知任务字段、未知角色、非法期限以及已知的结果通道或类型冲突。兼容检查继续支持旧图版本和文件目录发现，其契约覆盖程度记录在 `coverage` 中。

| 返回字段 | 含义与使用方式 |
| --- | --- |
| `coverage.contracts_complete` | 当前涉及的原语是否都有完整契约 |
| `coverage.missing_contracts` | 需要预热目录或补充快照的原语引用 |
| `coverage.dynamic_bindings` | 需要在激活时继续检查的动态绑定路径 |
| `review.steps` | 作者文件中的步骤、输入、数据依赖、公开结果契约与服务定义 |
| `review.execution_steps` | 经过编排展开的步骤，供核对分组和内部服务调用 |
| `review.steps[].model_binding` | 原语适配型号、任务型号、有效交集与目标选择条件；展开服务的实际约束见 `review.execution_steps` |
| `review.plan_digest` | 当前完整任务内容的摘要 |
| `review.contracts_digest` | 审核时涉及的完整原语契约摘要 |

动态绑定会在运行时解析后继续校验。审核中的 `role`、`requirements` 和 `target` 表达部署约束，实际节点分配发生在调度阶段；常驻服务的排队、期限和实例归属则结合服务定义一起核对。

### 离线校验（可选）

已按[速查指南第 6 章](../quick-reference.md#6-执行任务并检查结果)导出完整的 `projects/textlab/contracts.json` 后，可以在离线环境使用同一套严格规则。任务文件可采用 YAML 或 JSON，单个 Task 和包含 `tasks` 列表的文件均由任务注册表加载。

```bash
./bin/r2r_cli lint --config projects/textlab/config/node.yaml --tasks projects/textlab/review-plan.json --contracts projects/textlab/contracts.json --strict --review --json
```

每个任务的结果位于 `tasks.<任务ID>`。修改原语声明后重新导出快照，使生成上下文、离线校验和节点实际声明保持一致。

## 人工审核与业务验收

审核应沿着任务输入到最终结果的路径进行。先确认每个输入的来源和类型，再核对结果引用与成功依赖，随后检查信号触发、服务复用及失败处理。对组合服务，还应查看内部节点是否使用常驻实例、哪些调用共享队列，以及公开返回是否足以表达业务结果。

| 审核对象 | 本例中的判断 | 扩展任务时的检查 |
| --- | --- | --- |
| 业务输入 | 文本来自 `input.text` | 数据源取值与事件触发分别表达 |
| 顺序与并行 | `count` 等待 `normalize` 的结果 | 新根节点是否允许并行，额外顺序是否已声明 |
| 类型与公开结果 | `text: string` 传给字符串参数，计数返回整数 | 子图通过公开结果通道向父图返回 |
| 实例关系 | `normalizer` 是明确命名的服务 | 初始化次数、独立实例与共享请求队列 |
| 部署与期限 | 使用当前工程的可用能力 | 节点、设备、CPU、期限与取消策略 |

静态检查通过后，在 Mock 或隔离环境运行任务，并依据业务要求检查输出、调用次数、分支选择和失败行为。用例中的验收条件应由需求确定，例如本例检查 `count == 6`；模型生成的解释可辅助阅读，执行结果由会话事件和报告核对。

## Sidecar 生成与审核命令（可选）

需要通过内置 AI Sidecar 生成任务时，安装其客户端依赖，并选择一个可访问的模型服务。模型服务与原语 Worker 使用各自的环境，以下依赖安装在包内客户端环境中。

```bash
./venv/bin/python -m pip install -r llm_agent/requirements.txt
```

下例沿用本机 `textlab` 节点的令牌文件。使用其他工程时，将 `--token-file` 改为该节点对应的管理令牌文件。`draft` 请求模型生成完整计划，经过严格校验后保存待审核包并显示摘要：

```bash
./venv/bin/python llm_agent/plan_review_cli.py --url ws://127.0.0.1:30928 --token-file "$HOME/.config/r2r/token__tmp_r2r_textlab_sock" draft "使用已安装的文本整理服务去除 coffee 两端空白，然后统计字符数" --model local-vlm --model-url http://127.0.0.1:8000/v1 --output projects/textlab/review.json
```

`review.json` 包含完整计划、校验结果和契约预览；该文件采用独占创建，已有同名审核包会保留。后续轮次使用新的文件名，便于核对各次草稿。

```bash
./venv/bin/python llm_agent/plan_review_cli.py inspect projects/textlab/review.json
```

完成审核后，从输出中复制 `Review:` 后的完整 `sha256:...` 值，替换下面的 `APPROVED_DIGEST`：

```bash
./venv/bin/python llm_agent/plan_review_cli.py --url ws://127.0.0.1:30928 --token-file "$HOME/.config/r2r/token__tmp_r2r_textlab_sock" execute projects/textlab/review.json --approve APPROVED_DIGEST
```

执行前，客户端重新校验计划与契约摘要，daemon 在派发入口再次核对，并为执行计划锁定所审核的原语版本和契约。修改任务或原语声明后，应生成新的审核包。发生响应丢失或 `UNKNOWN` 时，先依据原 `context_id` 查询会话状态，再决定后续处理；同一 Agent 对象会阻止重复派发同一审核包，跨进程的操作仍由调用方管理。

Python 集成使用 `AgentLoopConfig(execution_mode="review")` 和 `approve_and_execute(bundle, approved_digest=...)`。默认模式返回 `REVIEW_REQUIRED`，完整审核包位于 `outcome.review_bundle`。已经完成业务授权的自动执行场景可显式配置 `execution_mode="auto"`，其任务仍执行严格校验。Sidecar 的代码接口见[模块说明](../../../r2r/llm_agent/README.md)。

## 外部工具接入

外部 AI、编辑器和业务系统通过相同的 WebSocket 管理信封接入。先以 `validate_plan` 获取结构定义，再提交完整草稿及严格校验选项。以下为请求中的 `command` 与 `params`，传输时仍需带上管理令牌和独立的 `request_id`。

```json
{"command": "validate_plan", "params": {"schema_only": true}}
```

```json
{
  "command": "validate_plan",
  "params": {"plan": {"graph_version": 2, "steps": []}, "strict": true, "review": true}
}
```

第二段展示协议字段位置，实际调用时将 `plan` 替换为本章的完整任务。人工确认预览后，提交原计划，并将校验返回的两个摘要作为 `expected_review`：

```json
{
  "command": "inject_plan",
  "params": {
    "plan": {"graph_version": 2, "steps": []},
    "expected_review": {"plan_digest": "REVIEWED_PLAN_DIGEST", "contracts_digest": "REVIEWED_CONTRACTS_DIGEST"}
  }
}
```

摘要变化时，接口返回 `REVIEW_CHANGED`，调用方重新获取预览并完成审核。完整的令牌、请求关联与会话查询示例见[WebSocket 接入](../quick-reference.md#73-websocket供浏览器与跨主机客户端使用可选)。

后续评估 AI 编写效果时，分别记录首次静态通过、首次隔离执行通过、业务验收通过和人工直接批准四项结果，并固定模型版本、提示词、能力快照及验收规则。这样可以区分生成错误、环境问题和需求理解差异，持续调整模板与校验反馈。
