# 步骤图与配置字段

任务文件可用 `tasks` 列表保存多个 Task，各 Task 用步骤图声明调用方式、输入来源和执行依赖。基础图中可以按需加入服务、共享数据和仲裁，相关专章见[任务编排](README.md)。

新建任务可使用 `validate --strict --review` 检查完整契约并查看执行预览，具体流程见[AI 编写与人工审核](ai-authoring.md)。YAML 加引号的值保留字符串类型，重复字段会在加载时报告行列位置；未知字段、未知角色和已知的结果引用冲突会在执行前报告。

## Task 顶层

```yaml
tasks:
- id: text_pipeline
  name: 文本规整示例
  graph_version: 2
  input:
    text: "  coffee  "
  steps:
  - step_id: clean
    action: R2R.Mock.Reception.Text
    params:
      text: ${input.text}
  - step_id: consume
    action: R2R.Mock.Reception.Text
    params:
      text: ${steps.clean.result.text}
```

在具备接待 Mock 的 Text 原语的节点上，`clean` 读取任务输入 `input.text`，`consume` 再读取 `clean` 返回的 `text`。这条结果引用让运行时自动建立从 `clean` 到 `consume` 的数据依赖。

| 字段 | 用途 | 使用规则 |
| --- | --- | --- |
| `id` | 任务注册标识 | 同一注册表中唯一，运行时按它选择任务 |
| `name`、`description` | 展示名称与说明 | 修改展示文字不改变引用 |
| `graph_version` | 图执行语义 | 新任务使用 2；缺省保留旧语义 |
| `type` | 既有任务类型 | 普通任务使用 `graph`，缺省按 graph 处理 |
| `input` | 本次启动输入 | 可选对象，用于启动时已知的数据 |
| `context` | 任务上下文 | 可选对象，供内部绑定读取 |
| `roles` | 节点角色与约束 | 可选，步骤通过 `role` 引用 |
| `services` | 可复用服务定义 | 详见[服务调用](services.md) |
| `data_sources` | 类型化共享输入 | 详见[组合服务与数据源](composed-services.md) |
| `steps` | 执行步骤 | 普通图需要非空步骤列表 |
| `arbitration` 等 | 动态事件与流程切换 | 详见[仲裁配置](arbitration.md) |

当多个任务放在同一个目录中管理时，可统一注册，并在新增或修改文件后执行 `task reload` 更新定义。节点的 Manifest 能力配置仍按独立流程维护。见[任务管理](registry.md)。

## 步骤类型

填写步骤参数前，先按调用对象选择一个实现字段。普通原语使用 `action`，已经声明的服务使用 `service`，需要封装内部步骤图时使用 `steps`。参数和依赖字段的适用范围见下表。

| 字段 | 适用对象 | 含义 |
| --- | --- | --- |
| `step_id` | 所有步骤 | 当前作用域内的稳定标识 |
| `name` | 所有步骤 | 显示名称，引用仍使用 ID |
| `action`、`params` | 普通原语调用 | 能力 ID 与本次执行参数 |
| `service`、`request` | 服务调用 | 服务 ID 与本次业务输入 |
| `steps`、`context` | 普通子流程 | 内部图与命名输入 |
| `request_schema`、`result_channels`、`result` | 子流程边界 | 输入契约、输出契约与输出映射 |
| `depends_on` | 支持依赖的步骤 | 显式控制依赖 |
| `waits` | 原语等待端口及条件依赖 | 端口到信号表达式的映射 |
| `inputs`、`outputs` | 有数据端口的原语 | Stream／Blob 端口连接 |
| `emits` | 原语信号端口 | 业务信号名称映射 |
| `role`、`requirements` | 执行位置约束 | 角色或节点属性匹配，按对应步骤类型使用 |
| `cpu_cores`、`cpu_exclude` | 实际执行原语的步骤 | 节点内 CPU 亲和性 |
| `devices` | 有限设备动作 | 部署登记的逻辑设备授权 |
| `background` | 既有常驻原语步骤 | 声明会话不等待其自然退出 |
| `timeout_ms` | 支持执行期限的原语步骤 | 毫秒期限；与设备动作等组合有额外约束 |
| `request_timeout_ms` | 服务调用 | 本次请求期限 |
| `branches`、`repeat`、`observe`、`interrupt` | 满足各自约束的控制结构 | 分支、有限重复、观察与中断，详见[服务与阶段控制](services.md) |

## 数据引用

引用整个值时，推荐用 `${路径}` 保留原数据类型。需要为引用声明默认值或类型时，使用 `{from: 路径, default: 值, type: 类型}`，原有 `from` 和 `$ref` 对象形式继续兼容。固定字符串直接填写，如果字符串本身是 `${路径}`，用 `$${路径}` 保留其字面值。

```yaml
request:
  text: ${steps.listen.result.text}
  options: {from: context.dialogue_options, default: {}}
```

可引用的范围取决于表达式所在结构，包括任务的 `input.*`、当前 `context.*`、前序 `steps.<id>.result.*`，以及调用或仲裁提供的 `request`、`event` 和 `activation`。需要读取数据源业务载荷时，用 `${data_sources.名称}` 取得完整对象，或用 `${data_sources.名称.字段}` 取得字段。事件封套元数据仍通过兼容路径 `sources.名称` 获取。

同样可以用 `request: ${steps.prepare.result}` 把上一步的完整结果传入本次请求，并用 `default` 处理缺失值，按绑定规则补充 `type`。可引用的公开输出名称和类型来自 `result_channels`。参数绑定按已声明的引用路径取值，shell 环境变量和任意表达式不会在普通参数中执行，配置文件的路径展开另按其规则处理。见[递归接口](interfaces.md)。

## 数据依赖与控制依赖

`graph_version: 2` 根据结果引用、`depends_on` 和 `waits` 分别建立数据、控制和业务条件依赖，因此执行顺序由这些依赖决定，互不依赖的根步骤可以并行。

```yaml
# 父图中已存在 capture 和 read_joints 时的片段。
- step_id: infer
  service: policy
  request:
    image: ${steps.capture.result.image}
    joints: ${steps.read_joints.result.joints}
- step_id: write
  service: joint_writer
  request:
    joints: ${steps.infer.result.joints}
```

如果 `capture` 和 `read_joints` 之间没有依赖，它们可以并行运行。`infer` 通过两条结果引用等待图像和关节数据，`write` 再使用推理返回的关节结果。若只需保证写入发生在推理成功后，可用 `depends_on: infer` 表达顺序。若还有额外的业务就绪条件，则在 `waits` 中绑定相应信号。

```yaml
waits:
  start: {and: [camera_ready.ready, controller_ready.ready]}
```

`waits` 中的裸步骤 ID 表示成功依赖，`step.signal` 表示具名信号，均通过等待端口绑定；常用启动端口为 `start`，其他端口应与原语声明对应。多个条件可用列表或 `and` 表达全部满足，用 `or` 表达任一满足，`not` 按信号编译规则解释。结果字段则通过 `steps.<id>.result.<通道>` 引用，信号完整语义见[信号与同步](../primitives/signals-and-sync.md)和[信号模式](../signals/signal-patterns.md)。

旧任务缺省使用版本 1 的组屏障兼容规则。迁移时需显式补出原有顺序依赖和条件；Studio 迁移支持撤销，源码工具与运行时共用迁移测试数据。仅修改版本号会改变并行语义，迁移说明见[步骤图升级](arbitration.md#步骤图执行规则与迁移)。

## 节点、设备与 CPU

`roles` 将步骤映射到具备指定属性的节点。例如：

```yaml
roles:
- id: robot
  requirements: {type: Humanoid}
steps:
- step_id: write_marker
  role: robot
  action: R2R.Test.Marker
  params: {marker_file: marker.json}
```

能力 ID 仍需在原语和 Manifest 中对应。设备逻辑 ID 则由部署登记，`devices` 用于动作授权，`requirements` 用于节点筛选，两者分别配置。设备动作要求有限、单次激活，不与 `retry`、`loop`、`race`、`operations`、步骤 `timeout_ms` 等受限字段组合；服务调用的期限使用 `request_timeout_ms`。设备回执与未知状态见[实例与设备管理](../api/instances.md)。

### 跨节点结果引用

普通有限步骤可以用同一份任务配置在单机或多机上运行。以下任务由 Manifest 中的能力决定部署位置：两项能力可以在同一台设备上提供，也可以由不同设备分别提供。

```yaml
id: speech_intent
graph_version: 2
steps:
- step_id: asr
  action: R2R.Speech.ASR
- step_id: intent
  action: R2R.Speech.Intent
  params:
    text: {from: steps.asr.result.text, type: string}
```

协调器确认远端步骤的业务结果后，才放行依赖该结果的步骤，应用可在会话报告中读取已确认的结果。若已确认的结果省略某个字段，可以通过引用的 `default` 补齐。如果节点掉线使整份结果都无法确认，会话报失败并保留执行结果未知状态，应用应按原执行身份查询并人工处理。跨节点结构化结果上限为 64 KiB，图像、音频等大数据仍经 Blob 或 Stream 端口传输。

### 跨节点分支与分组

`graph_version: 2` 的有限任务图支持将分支和嵌套分组中的原语部署到不同节点。单机和多机复用同一份任务，通过 `branches`、`depends_on`、分组 `context` 和 `result` 描述逻辑。协调器根据已确认的结果选择分支，未选中的步骤记为 `SKIPPED`，不会在执行节点启动。

下例中，意图分类、饮品准备和交付可分别由不同节点提供。分组输出仍通过组 ID 引用，和普通步骤的结果引用写法一致。

```yaml
id: serve_drink
graph_version: 2
steps:
- step_id: intent
  action: R2R.Speech.Intent
  branches:
    field: drink
    cases: {coffee: coffee, tea: tea}
- step_id: drinks
  depends_on: intent.coffee
  context:
    drink: ${steps.intent.result.drink}
  steps:
  - step_id: prepare
    action: R2R.Drinks.Prepare
    params:
      drink: ${context.drink}
  result:
    order_id: ${steps.prepare.result.order_id}
- step_id: deliver
  action: R2R.Drinks.Deliver
  params:
    order_id: ${steps.drinks.result.order_id}
```

普通结果引用使用跨节点结果引用协议 v1；包含分支或分组的跨节点任务要求参与节点支持跨节点任务图协议 v2。版本不匹配时，调度器在启动步骤前报错。带常驻服务、意图仲裁、观察或中断的阶段，以及设备授权动作，仍遵循原有的同机约束。

协调器的会话报告保留远端原语的失败分类和详情。RPC 拥塞或超时导致确认失败时报告 `TRANSPORT_ERROR`，节点失联由看门狗判断为 `NODE_LOST`。运行时重试的是启动许可或结果回执，重复请求不会再次执行原语。回执去重记录保存在协调器的有界内存中，不跨进程重启恢复任务。

取消跨节点有限任务时，协调器先停止放行新步骤，再向参与节点确认原语是否退出。会话摘要的 `stop_confirmation` 从 `PENDING` 更新为 `CONFIRMED`，或在确认窗口内未取得全部证据时更新为 `UNKNOWN`。跨节点部署应统一参与节点版本，使结构化错误和停止确认使用一致协议。

### CPU 亲和性


CPU 亲和性限制执行线程可使用的核心范围，便于安排控制、感知和后台负载的运行位置。两个字段均为整数数组；需要核心独占或硬隔离时，应使用部署侧 cpuset／cgroup。

```yaml
steps:
  - step_id: "control_loop"
    action: "R2R.Motion.Control"
    cpu_cores: [2, 3]        # 只在核心 2、3 上运行（白名单）

  - step_id: "logger"
    action: "R2R.Util.Logger"
    cpu_exclude: [2, 3]      # 不占用核心 2、3，其余核心都可（黑名单）
```

若需分别安排 daemon 和 Worker 池的运行位置，可先在节点配置中设置各自的 CPU 范围，再让步骤在 Worker 的可用范围内选择执行核心。

```yaml
# node.yaml，示例适用于 CPU 0..7 均可用的机器
daemon:
  cpu_cores: [0]
extensions:
  worker_cpu_cores: [1, 2, 3, 4, 5, 6, 7]
```

`daemon.cpu_cores` 在启动时设置 daemon 主线程的亲和性，后续创建的 daemon 线程继承该范围。
`extensions.worker_cpu_cores` 在每个 Worker 执行可执行文件前设置其启动范围，对默认 Python、
命名环境及 Native Worker 一致生效，扩容、崩溃补建和工程重载也使用同一规则。
两个字段都使用无重复的整数数组，省略或 `[]` 表示沿用默认值。

若省略 Worker 范围，进程池沿用 daemon 应用 `daemon.cpu_cores` 前记录的原始启动范围。
例如 daemon 以 `0-7` 启动并在配置中绑定到 `[0]` 时，Worker 默认仍可使用 `0-7`。
如果用 `taskset -c 0 ./run.sh ...` 启动，记录的范围是 `{0}`，此时需要显式配置
`extensions.worker_cpu_cores` 才能让步骤选择其他核心。

显式设置可调整从 `taskset` 继承的亲和性，但列表中的所有核心都必须满足系统的 cpuset/cgroup、
在线 CPU 和权限限制。校验按完整列表进行，发现不可用的核心时，启动报错退出，重载则返回错误。

修改 `daemon.cpu_cores` 后，需要重启 Daemon 以更新进程启动亲和性。修改 `extensions.worker_cpu_cores` 后，可通过工程重载让重建的 Worker 使用新范围，清空该字段则恢复原始启动范围。配置两项范围时均应使用目标机器的实际 CPU 编号，容器内沿用宿主机编号。

- **`cpu_cores`**：白名单，限制该执行 Worker 的所有线程（含模型线程池）。
- **`cpu_exclude`**：黑名单，从该 Worker 当前允许的启动 CPU 范围中排除这些核心。
- **两者并存时非空 `cpu_cores` 优先**；两个字段都必须通过格式校验。
- **只支持无重复的整数数组**，CPU ID 范围为 `0..1023`；字符串、布尔、浮点、负数、
  重复 ID 均会被计划校验/编译拒绝。空数组表示该字段不施加限制。
- **不声明**时使用 Worker 启动时的 CPU 范围与当前内核 cpuset/在线核心限制的交集。
  实际白名单在执行节点检查，不使用协调节点的 CPU 数代替远端机器的可用范围。

**生效机制（Python / Native Worker）**：普通执行及 `preload`/`warmup` 在导入/初始化资源前，
通过 `/proc/self/task` 枚举现有线程并设置/核验每个线程的 affinity。新线程继承创建者
的范围；原语初始化后会再次应用策略，以覆盖初始化过程中创建的原生线程池。
任务成功或失败后，所有仍存活的线程（包括本次新建的线程）都会恢复到 Worker 当前
允许的启动 CPU 范围。后续任务可以复用模型/线程池并指定另一组 CPU。
原语应在返回前等待本次异步工作完成。常驻服务的策略覆盖整个 `execute()` 生命周期，
其内部多个 Operation 请求共享步骤的 CPU 范围，不按业务 payload 动态切换。

如果绑定期间有线程创建或退出，Worker 会重新扫描线程并核验亲和性。线程已经退出所产生的 `ESRCH` 可以跳过。若设置出现其他错误、线程绑定始终无法稳定、白名单包含离线或受限核心，或黑名单排除了全部可用核心，执行会返回明确失败。

若无法恢复启动亲和性，Worker 会退出并由进程池回收，后续任务使用新建或已恢复设置的 Worker。非空绑核策略适用于 Linux，在其他平台请求时会返回失败。

Worker 使用协作式线程调度策略；核心独占与 CPU 配额由部署侧 cpuset／cgroup 管理，硬实时要求由专用实时调度方案保障。
新 SDK 的 C++ 原语使用相同策略；旧进程内 `REGISTER_PRIMITIVE` 原语保留原执行方式。
第三方代码若在执行过程中自行改绑，或启动独立子进程，
不属于这里的持续强制控制；需要硬隔离时由部署侧 cpuset/cgroup 管理。
外部 cpuset/CPU 在线状态在任务边界重新探测，运行中的收窄由内核约束。
`cpu_cores` 不改变 Worker 的选择，进程仍由环境分桶和原语软亲和性决定。

> `cpu_cores`/`cpu_exclude` 与 daemon 配置里的 `hardware.cpu_limit`（节点级 CPU 占用
> 上限）**互不影响**，是两套独立机制。

## 常驻采集与容量

当原语在 `execute()` 中持续采集时，可以用 `background: true` 保留常驻步骤，并通过实际就绪机制放行依赖步骤。需要关联每次请求和结果时，应声明 Task `services`，由框架维护请求循环并提供服务接口。

持续 Stream 要求生产者和消费者在运行时间上重叠，因此连接两端时要区分几个就绪阶段。计划注册应答表示计划已接收，步骤启动事件表示执行已开始，消费者实际完成订阅则需要应用级握手确认。若要保留 Zenoh 关键首帧，可用就绪握手、重发或快照。详见[数据通信概览](../data-communication/overview.md)。

部署时按同时运行的服务、内部实例、常驻采集和有限任务核对 Worker 容量，再用 CPU 亲和性配置所选 Worker 的运行范围。

## 校验与运行

先用离线 lint 检查配置，再在启动任务之前用 Task API 校验实际计划。校验覆盖结构、引用、契约和可见能力，动态输入还会在绑定后检查类型。遇到失败时，可结合步骤作用域、实际服务实现和会话事件定位。

```bash
r2r_cli lint --config daemon_config.yaml
r2r_cli task list
r2r_cli task run text_pipeline
r2r_cli session <session_id>
```

CLI 命令需连接实际节点，示例省略连接选项。任务文件的修改通过 `task reload` 生效；节点部署变更按对应配置的生效规则处理。

## 扩展控制

普通图的 `loop` 等既有控制字段与结构组、设备授权、动态仲裁存在组合限制。有限原语的 `race` 和重新竞价按下文的确认规则运行。有限重复和观察的完整配置见[共享 VLM 示例](../../../r2r/examples/shared_vlm_task/README.md)；动态追问和意图恢复见[仲裁](arbitration.md)。Milestone 和实验性 foreach 属于按需选用的扩展，以下保留各自字段参考。

## Milestone 后置校验

`step.milestone.inputs.image` 与相机 `outputs`、VLA `inputs` 引用同一隧道，
生产与消费端的图像端口均声明 `method: stream`，通过同一隧道传输画面。相机必须显式声明
`outputs: {frames: camera_stream}` 并常驻，Milestone 不重新打开相机。

启用后原 step ID 的成功代表校验按策略放行，动作实际执行移入内部节点；禁用保持旧行为。
Milestone 面向单次动作的后置校验，支持 fail/continue 策略；持续 VLA 阶段握手应使用服务调用、业务信号与阶段控制机制。校验会拒绝未定义的组合和自定义信号绕过。
完整配置、帧二进制契约、profile 和限制见
[Milestone 指南](../../../r2r/llm_agent/MILESTONE.md)。

## 有界 foreach（实验性）

`step_id + foreach: {from: 目标Stream隧道, steps: 有限子步骤数组}` 表示顺序遍历冻结批次。
下游用 `waits.start` 引用组 ID，运行时接收批次后展开为普通 DAG。
每个任务配置一个 foreach 组，包含 1..16 个 item、1..8 个线性子步骤，按单层顺序展开。role、嵌套、并行和自动恢复配置会被校验拒绝。总截止时间包含输入等待和后续链路。完整语法、目标上下文与限制见
[FOREACH指南](../../../r2r/config/fulfillment/FOREACH.md)。

## 取消、执行权与结果确认

协调器使用执行节点、Daemon 实例和激活编号标识一次执行，以便关联远端启动、停止和终态回执。同一身份上的重复许可和相同终态只接纳一次，冲突结果和旧实例消息会被拒绝。

取消任务时，协调器先关闭后续派发，再把取消传播给已注册和执行中的远端激活。收到取消应答后，应继续检查 `stop_confirmation`。`PENDING` 表示运行时仍在等待，`CONFIRMED` 表示已收齐停止证明，`UNKNOWN` 则需要按原执行身份核查。真实设备的停止还须以设备控制回执为准。

如果启动应答丢失、节点退出或网络分区导致结果未知，运行时只重试控制消息或查询同一份结果回执，业务动作保留原执行记录。Daemon 重启后，旧许可随原实例身份失效，当前执行记录只用于会话内确认，业务会话不会跨协调器重启恢复。

## 跨节点竞速与重新竞价

同一编译子图中设置 `race: true` 的有限原语组成一个竞速组。首个已确认成功成为候选胜者，协调器取消其余成员，收齐所有成员的明确终态和停止确认后，才发布胜者成功并放行下游。败方记录为 `SKIPPED`。全部失败或任一败方停止未确认时，会话失败，下游保持阻止状态。

```yaml
steps:
- step_id: local_search
  action: R2R.Search.Local
  race: true
- step_id: remote_search
  action: R2R.Search.Remote
  race: true
- step_id: present
  action: R2R.Output.Present
  depends_on: local_search
```

对竞速成员名称的普通 `depends_on` 等待整个竞速组确认成功，即使该成员最终为败方。结果按成员保存，绑定时使用明确的成员输出，败方名称保留其自身结果身份。竞速面向有限、单次原语调用，校验会拒绝常驻执行、设备授权、循环或业务重试的组合。不同组合调用各自维护竞速组。

`re_auction: true` 在依赖就绪、业务动作开始前重新评估执行节点。初始计划已在旧远端注册时，必须得到旧节点“执行处于启动前状态且许可已撤销”的明确应答，才能给新节点创建新激活；应答丢失也阻止转移。动态叶子在首次派发前直接竞价，随后创建首次执行许可。新节点派发不明时终止当前尝试，不回退本机执行。已开始的动作通过停止与检查点恢复处理，不使用重新竞价迁移。

```yaml
- step_id: infer
  action: R2R.Vision.Infer
  depends_on: capture
  re_auction: true
```

重新竞价步骤关联的数据通道采用可跨节点的传输路径，普通固定部署步骤保留同节点共享内存优化。仲裁恢复的配置和原语声明见[仲裁恢复](arbitration.md)。
