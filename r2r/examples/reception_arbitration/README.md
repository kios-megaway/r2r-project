# 动态迎宾接待仲裁示例

本例在一个 Task 中组织迎宾开门、询问来意、饮品递送、公司介绍和展厅参观，由仲裁器根据运行时事件选择意图，再由运行时管理切换、追问、取消和恢复。完整流程使用模型与设备 Mock，精简入口则连接配置的模型服务，并用 Mock 业务服务记录饮品选择。

## 精简模型仲裁入口

[compact.yaml](compact.yaml) 是新建模型仲裁任务的精简入口：一个文本事件源、一个模型配置、一个 Mock 服务和一个饮品意图。修改模型端点、模型名和环境变量名，在 Worker 环境注入凭据，并安装本目录的 `R2R.Example.ReceptionActivity@0.1.0` 与标准 `R2R.Core.ConversationalArbiter` 后启动任务。外部客户端向 `speech` 提交文本，例如“我想喝咖啡”；缺少饮品信息时由模型通过标准协议追问。示例仅确认选择，不控制真实设备。

事件类型和同名绑定、单个根级 v2 仲裁器的事件订阅、切换策略及预算使用默认值。示例在 `arbitrators.reception` 中声明仲裁器，饮品入口通过 `arbiter: reception` 选择该绑定，并以 `step_id` 作为意图名。原始输入和运行时上下文直接提供给模型，不另配 `arbitration.inputs/steps`。如需多个仲裁器或不同的事件来源绑定，显式填写路由。配置字段及默认值见[上下文对话仲裁](../../../docs/developer-guide/tasks/conversational-arbitration.md)。

新的单服务任务可参考[服务契约驱动的饮品仲裁](../schema_driven_arbitration/README.md)：业务原语只维护 `request_schema`，仲裁入口省略重复的 `slots/request`。示例包含自定义仲裁原语、`params.model`、服务 `serve()` 实现及外部事件点单，并提供精简与显式配置对照。

### 公开输入、意图 slots 与服务请求

`compact.yaml` 的公开输入是 `speech`，类型为 `r2r_msgs/msg/Prompt`。客户端提交的业务载荷只需包含文本，例如 `{"text": "我想喝咖啡"}`；消息规范化后可能自动出现默认的 `image_urls: []` 和 `images: []`。模型从文本提取饮品值，`drink` 入口只接收必填的 `beverage: string`，枚举为 `water`、`coffee`。预期决定中的 slots 为 `{"beverage": "coffee"}`，实际 Mock 请求为：

```json
{"operation": "ask_drink", "slots": {"beverage": "coffee"}}
```

请求显式绑定 `context.intent.slots.beverage`，预期返回 `ready: true` 和 `value.beverage: coffee`。模型尚不能确定饮品时先追问，形成满足契约的 slots 后再调用服务。

若任务改用已安装的第三方 Rule，先核对其公开行为。契约要求将全部 `event.data` 复制到 slots 时，只能编写 Task 的作者应显式接收规范化后的字段；例如文本整理入口应声明：

```yaml
slots:
  text: {type: string, required: true}
  image_urls: {type: array}
  images: {type: array}
request:
  text: ${context.intent.slots.text}
```

这段用于接收 Prompt 并调用文本服务，完整命名绑定见[仲裁输入与 slots 契约](../../../docs/developer-guide/tasks/arbitration.md#公开输入与-slots-契约)。保留本例饮品入口时，应选择公开契约明确支持饮品提取的实现。

## 两个平级仲裁器

[peers.yaml](peers.yaml) 在同一任务作用域声明 `arbitrators.reception` 和 `arbitrators.guide`。`speech` 输入由接待仲裁器处理并选择 `drink`；`guide_request` 由导览仲裁器处理并选择 `introduce`。两个入口用 `arbiter` 明确归属，直接共用本层 `robot` Mock 服务，业务图不增加包装层。

与 `compact.yaml` 相同，运行前需修改模型端点、模型名和环境变量名，向 Worker 注入凭据并安装标准仲裁器及示例 Mock 服务。这是模型调用示例，模型地址是占位值；业务服务不控制真实设备。

两个仲裁器若改为订阅同一来源，需设置不同 `priority`（例如 guide 为 10，reception 为 0），先由高优先级处理，仅 `unhandled` 继续传递。每个仲裁器只接纳自己的意图；同层共享活动切换和设备资源，不是同时执行两个模型决策。

Studio 可导入并分别显示两个仲裁器和业务连线，流程属性的“所属仲裁器”用于重新分配。在已有图版本 2 单仲裁器任务中，“添加仲裁”会保留原模型和事件订阅，并自动迁移原有意图归属。契约可通过 `./bin/r2r_cli --url ws://127.0.0.1:30928 arbitration describe <session_id> /task/arbitrators/reception` 查询。

## 完整流程与兼容用例

[diagram.yaml](diagram.yaml) 展示完整 Mock 接待流程，Studio 可通过 `/?example=reception` 打开。
[composed.yaml](composed.yaml) 使用相同服务流程，额外保留测试日志参数及运行限制。
[tasks.yaml](tasks.yaml) 保留较早的通用 operation Mock 用例，用于原有协议的回归验证。
这些完整用例包含旧式仲裁准备图，用于检查组合、采样和兼容行为；新任务优先从精简入口扩展。

Studio 支持直接导入 `compact.yaml`，从 `data_sources.speech.target` 显示订阅关系，从 `arbiter` 和 `step_id` 显示 `drink` 意图。单次服务调用直接作为意图入口。外部客户端通过 `ports()/write()/read()` 按名称访问授权数据源。

以下章节介绍完整 Mock 流程。

## 服务如何实现

服务定义与调用分开：服务管理内部原语的常驻实例，每次请求运行独立的有限处理图。
所有新 Mock 原语位于 [primitives](primitives)，声明明确的命名输出，实现 `serve(request, context)`，
也能通过 `execute()` 单次调用。服务流程不再依靠一个通用 `operation` 原语假装多种能力。

| 对外服务 | 实际内部流程 | 返回 |
| --- | --- | --- |
| `asr` | 音频接入 → 单声道 16kHz 预处理 → ASR | `text` |
| `camera` | 相机原语采集三路图像 | 前方、双腕图像和 `sample_id` |
| `dialogue` | 对话生成 → 语音播报 | `ready`、`value`、`text`、`spoken` |
| `vla` | 三路相机与关节并行读取 → VLA 推理 | `command` |
| `navigation` | 指令校验 → 底盘执行 | 结果及停止回执 |
| `robot` | 指令校验 → 机械臂执行 | 结果及停止回执 |

相机、ASR、VLA、对话模型等分别绑定独立的常驻实例。同一个 `vla` 内部推理实例被开门和饮品阶段复用，无需额外登记 `vla_model`。
VLA Mock 检查三路图像与关节的采样编号、数据年龄和时间偏差，输出可传给控制服务的指令。
机器人组合服务把 `devices` 放在实际执行叶子上：底盘为 `robot01.base`，机械臂为 `robot01.arm`。
调用组合服务的上层 step 不声明设备权限，避免与运行时的叶子授权规则冲突。

公司介绍直接调用 `speaker`，按章节返回版本化检查点，以支持插入饮品流程后的恢复。
这里保留直接调用，因为运行时目前不聚合组合服务内部的原语检查点。
Mock 控制器在停止后返回本次设备授权关联的凭证，真实控制器需要替换为实际停止确认。

## 动态输入和流程

```text
音频事件 → asr → visitor_speech → 仲裁
                              ├─ welcome：导航 → VLA 开门 → 执行 → 问候 → 询问来意 → 返回
                              ├─ drink：循环确认饮品 → VLA 规划 → 执行递送
                              ├─ company_intro：分章节介绍，支持检查点恢复
                              ├─ tour：导航展厅 → 讲解 → 总结
                              └─ goodbye：送别并结束
```

音频事件包含 `data.audio.mock_transcript`，经预处理和 ASR 发布到共享 `visitor_speech`。
相机种子事件包含 `data.image.frame_id`：仲裁内部数据源名为 `frame`，外部注入 ID 为
`arbitration_frame`。Camera Mock 在种子上生成带相机身份和时间的三路采样。
真实适配器应使用 Stream / Blob 引用代替这些小型结构化模拟数据。

内部步骤按需从请求、事件和上下文绑定字段。上下文绑定不产生额外的执行线，
没有实际输入映射时不生成入口连线；循环的 `repeat.wait_for` 在本地配置下一轮输入。

## 运行验证

在 `r2r` 目录中，使用已有构建执行：

```bash
python3 -m unittest discover -s studio/tests -p test_task070_example.py -v
```

可通过 `R2R_TEST_BUILD` 和 `R2R_TEST_PYTHON_HOME` 指定构建与 Worker Python 安装。
测试启动真实 Daemon 和 18 个 Worker，运行 Mock 原语，验证：

- 到达、追问、先介绍公司、插入饮品、检查点恢复、参观和结束。
- 重复音频事件去重，多个请求的数据隔离，以及每个常驻模型只初始化一次。
- 三路相机与关节并行采集、推理等待全部输入，动作执行释放设备授权。
- 组合服务依赖失败、超时和 ASR 并发调用。

原有 operation 与组合调度回归仍保留在 `r2r_core/tests/test_arbitration_e2e.py`、
`test_composition_e2e.py` 中，后者使用固定的旧协议 fixture，避免将新示例误当成旧测试契约。
当前执行范围为本地协调器，重启后不自动续跑。

### 在 Studio 中连接与填写参数

普通步骤、服务调用和组合服务内部使用同一套 DAG 连接操作。拖动步骤的主输出到后级，
建立执行依赖；拖动具名输出通道到后级并选择目标输入字段，建立数据引用。例如将
`respond.text` 连接到 `speak` 的 `text`，会写入
`request.text: ${steps.respond.result.text}`。数据引用会等待上游结果，无需再写一条
同样的执行依赖。信号端口连线则生成 `waits.start`，用于条件触发。

工具栏的“数据流”和“控制流”可分别显隐。数据流使用绿色实线，控制流使用灰色虚线，
意图分派沿用紫色连线；这些开关只改变显示，节点、配置和运行顺序保持一致。
`graph_version: 2` 按显式数据和控制依赖执行，独立步骤与结构组可并行。
“完成后开始”表示配置中存在执行依赖。组内的循环由 `repeat` 表达。

“确认饮品选择”就是一个重复组：执行 `ask`，检查 `steps.ask.result.ready`；
为 false 时等待 `visitor_speech` 的新事件，仲裁更新意图参数后再尝试一轮，
为 true 时退出组并进入 VLA 规划。超时会使该流程失败。该循环没有回连的 DAG 边。

服务面板区分两类定义。单原语服务的 `params` 来自原语 `args`，用于启动初始化，
返回通道由原语 `spec.result_channels` 声明，每次调用的数据填写在调用步骤的 `request`。
组合服务通过内部步骤读取 `request.*`，并在 `result` 中映射对外通道。
两种服务都可设置 `on_event`，将数据源事件转换为请求，并选择结果发布目标。
内部支持 `serve()` 的原语复用实例，其初始化参数与本次请求在面板中分开展示。

参数编辑器优先使用原语或组合服务的正式 `request_schema`，展示类型、用途、必填项与默认值，并与初始化参数分开。缺少契约时，才使用实际引用或 Python AST 提取的兼容提示。文本、数值、布尔和枚举有对应控件，复杂对象可用 YAML；动态输入通过单个树状下拉框选择“来源引用”。

数据源的“结果发布服务”指将服务返回值自动发布到此数据通道的事件触发服务。
例如 `audio_segments` 触发 `asr`，其返回对象 `{text: ...}` 发布到 `visitor_speech`，
再触发订阅此数据源的仲裁。它与消费此数据源的服务、调用步骤是不同的角色。

### VLA 并行采集

`vla` 的内部依赖为：

```text
capture（三路图像）──┐
                    ├→ infer → command
joints（关节状态）───┘
```

框架为每次 `vla` 调用生成 `context.batch_id`，其嵌套相机调用与关节读取沿用该批次。
两个采集步骤互不依赖，可以并行调度，无需“生成编号”节点。三路图像和关节结果
携带该批次作为 `sample_id`，并保留各自真实采样时间。
推理等待两路结果，检查轮次一致、采样新鲜度和时间偏差。轮次标识不能代替硬件时钟同步，
接入真实设备时应继续使用设备时间戳和部署所需的时间同步机制。

运行测试包含两路各延迟 400ms 的采集，通过 Worker 的开始、完成记录验证执行区间交叠，
同时校验推理拿到同一轮次的全部样本。

### ASR 调用契约

`diagram.yaml` 与 `composed.yaml` 中的 `asr.request_schema` 描述公开音频输入，ASR 原语自身也声明处理后的音频、可选延迟及失败模拟字段。Studio 使用契约生成字段提示，整数与布尔固定值可直接填写；动态音频仍连接上游输出。普通 ASR 调用与常驻 ASR 调用接受相同的业务字段，`report_path` 继续是初始化参数。默认值在每次调用中补齐，类型错误在业务处理前报出字段路径。

ASR、相机、关节、VLA 和文本处理使用正式请求契约。内部模型由服务管理，旧式显式服务调用继续兼容。

### 图版本 2

`diagram.yaml` 与 `composed.yaml` 已使用 `graph_version: 2`，饮品确认组与后续步骤的先后关系写成显式依赖。组顺序升级只改变关系的表达，原来的接待行为保持。独立组和普通步骤可以并行，子组可通过 `context` 接入上层输出，通过 `result` 命名返回。局部仲裁不会暂停旁边独立运行的组；整体插入后恢复不会重复已完成的采集。

基础 `tasks.yaml` 继续作为旧版兼容用例。当前公开服务为 7 个；内部模型辅助登记和采样编号步骤已移除，`speaker` 因跨流程共享及检查点恢复保留公开服务身份。通用信息收集组件仍待后续批次实现。


## 数据源与外部接入

`compact.yaml` 和 `peers.yaml` 使用任务级 `data_sources`，每个输入通过 `target` 声明仲裁归属，省去显式 `event_sources` 列表。`reply` 为 `r2r_msgs/msg/Json`，其中 `data.json` 包含公开仲裁输出事件。访问令牌按部署配置授予数据源的读写权限。普通原语的输入输出可声明为 `kind: stream` 后使用相同外部接口。完整调用和部署示例见项目手册 `docs/developer-guide/tasks/interaction-endpoint.md`。

## 请求引用与触发

`compact.yaml` 将 `${context.intent.slots.beverage}` 显式绑定到 `request.slots.beverage`；`peers.yaml` 使用 `${context.intent.slots}` 传递完整槽位对象，所选仲裁器仍须遵守入口的 slots 契约。通用引用可写为 `${steps.prepare.result}` 或 `${data_sources.camera.image}`，
后者直接读取消息载荷，省略框架封套中的 `.data`。在 YAML 行内集合中使用时加引号。
需要默认值时继续使用 `{from: 路径, default: 值}`。

`request` 在步骤激活时取值。外部消息持续触发服务需配置 `on_event.trigger`；
省略 `on_event.request` 时，当前消息的完整业务载荷就是请求。内部流程通过依赖、
信号条件或仲裁激活后，绑定请求并复用同一个常驻服务实例。
