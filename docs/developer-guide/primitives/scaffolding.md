# 原语类型与脚手架

创建原语时，先按用途选择计算、持续数据处理或仲裁接口，再决定 Task 如何调用它。`action` 用于执行一次，`services` 用于复用实例，仲裁绑定用于调用 `arbitrate()`。如果需要把多个原语封装成一次调用，则在 Task 中用内部步骤图定义组合服务。完整练习见[应用开发实践](../development-workflow.md)，接口与生命周期入口见[原语开发](README.md)。

## 接口选择

| 用途 | 开发接口 | 任务用法 | 脚手架 |
| --- | --- | --- | --- |
| 一次业务请求，如推理、查询、设备指令 | `serve(request, context)` | `action/params` 普通调用，或 `services` 配合 `service/request` 复用 | `--kind handler` |
| 自定义有限执行、Blob 或信号处理 | Python `execute()`，C++ `execute(Context&)` | 普通 `action` | `--kind execute` |
| 相机、传感器等持续采集与发布 | 有界 I/O 和协作取消的 `execute` 循环 | 普通 `action`，按图中关系配置 `background` 与端口 | `--kind stream`，兼容 `--resident` |
| 仅复制可重入计算阶段 | Python `@r2r.replica_stage` | 服务绑定流端口并启用调度 | `--kind replica-stage` |
| 自定义规则或模型客户端仲裁 | `arbitrate(event, context)` | `arbitrators.<名称>.primitive`，入口使用 `arbiter: <名称>` | `--kind arbiter` |
| 使用 SDK 模型适配器的 LLM/VLM 仲裁 | Python `r2r.Arbitrator` | 模型配置放在绑定的 `params.model` | `--kind model-arbiter` |
| 仲裁器内主动检测 | Python `monitor(sample, context)` | 仲裁绑定声明 `monitor.inputs/conditions` | 仲裁模板追加 `--monitor` |
| 带模型加载、配置和清理的请求处理 | `setup/serve/teardown` | 与普通请求原语相同 | `--service` |
| 已有 Operation 应用 | 请求操作协议 | `operations.steps` | `--operation` 与任务 `--operations` |

`--kind` 用来选择源码骨架，不增加运行时原语分类。省略时为 `auto`：声明请求契约时生成 `serve()`；契约、端口和信号均省略时也生成 `serve()`，其他有限执行生成 `execute()`。需要明确行为时选择对应模板。

Python 与 C++ 都可生成请求、有限执行、持续执行和自定义仲裁模板。SDK 内置模型适配器及主动监测模板使用 Python；C++ 仲裁可接入自选模型客户端。创建 C++ 原语时追加 `--lang cpp`。

`setup()` 完成实例初始化，`serve()` 处理本次调用，`teardown()` 清理资源。共享服务由运行时管理生命周期和请求循环。端口、信号、资源、版本、环境与设备授权仍使用现有原语机制；仲裁器也可按业务需要实现 `serve()` 或普通输入输出。

## 副本阶段脚手架

在解压后的 Runtime ZIP 根目录执行以下命令。此模板仅支持 Python，C++ 仍可用完整原语副本。创建原语时，显式的 `--kind` 不与 `--resident`、`--service` 或 `--operation` 混用。下方的 `--service` 是**任务**选项。

```bash
mkdir -p stage-demo
./bin/r2r_cli --locale zh new primitive R2R.Test.Compute \
  --author acme --kind replica-stage --dir stage-demo
./bin/r2r_cli --locale zh new task --id scheduled --out-dir stage-demo \
  --service seg:R2R.Test.Compute__acme \
  --bind-input seg:frames=frames --bind-output seg:results=results \
  --service-scheduling 'seg:{"enabled":true}' --call infer:seg
```

`stage-demo/` 内应生成 `R2R_Test_Compute__acme.py` 和 `scheduled_tasks.yaml`。模板将单个 Json 输入 `frames` 原样返回给 `results`，以 `json.sample_id` 关联输入与结果。每个副本通过 `load_compute()` 加载资源，在 `compute()` 中独立处理帧，再由 `close_compute()` 释放资源。`--service-scheduling` 在 `services.seg` 下写入 `scheduling.enabled: true`。

这两步只生成骨架。运行前还需实现计算、登记原语和任务，接入带 `sample_id` 的上游帧及下游消费者。默认不开启自适应输出节奏；`output_pacing: adaptive` 要求 `partitioned` 输入、`ordered` 输出及单输入的 `@r2r.replica_stage(input_policy="latest")`。详见[调度指南](../../../r2r/docs/developer/scheduling-runtime.md)和[可运行示例](../../../r2r/examples/reentrant_segmentation/README.md)。

## 请求原语脚手架

以下命令在工程目录执行，生成器会自动登记原语和任务。`r2r` 为发行包命令，源码构建的对应可执行文件为 `build/bin/r2r_cli`。

```bash
r2r new primitive R2R.Acme.Normalize \
  --author acme --version 0.1.0 --kind handler \
  --summary '整理文本并返回标准结果' \
  --request-schema '{"type":"object","required":["text"],"additionalProperties":false,"properties":{"text":{"type":"string"}}}' \
  --result-channels '[{"name":"text","type":"string"}]'
```

第三方能力 ID 自动带作者后缀，例如 `R2R.Acme.Normalize__acme`。本页从开发目录发现原语，任务直接引用完整 ID；装饰器保留版本元数据。生成的业务函数留有明确实现位置，填写为：

```python
def serve(self, request, context):
    if context.cancelled():
        return context.result({}, success=False, message="Cancelled")
    return {"text": request["text"].strip()}
```

配置的职责分别为：

| 声明 | 开发者读取 | 含义 |
| --- | --- | --- |
| `args` | Python `self.params`；C++ 在 `init(params)` 保存 | 初始化参数，例如模型路径、连接选项 |
| `config_schema` | `self.config` / C++ `config` | 可配置实例状态 |
| `request_schema` | `serve()` 的 `request` | 本次业务输入，包含校验和默认值 |
| `result_channels` | `serve()` 返回字典的命名字段 | 可供下游引用的业务结果 |
| `inputs/outputs` | 普通 Stream 或 Blob API | 连续数据或大块数据 |
| `waits/emits` | 原语信号 API | 执行条件与业务信号 |

可在命令中直接提供 JSON 契约，也可用 `--request-schema @request.schema.json` 从文件读取。Python 和 C++ 使用相同的声明校验，显式提供的契约可替换 `--service` 生成的 `prompt/answer/weights` 默认契约。字段格式及约束范围见 [spec 契约](primitive-spec.md#request_schema-编写规范)。

## 仲裁原语脚手架

```bash
r2r new primitive R2R.Acme.ReceptionArbiter \
  --author acme --kind model-arbiter

# 需要本地视觉判断时生成 monitor() 实现位置。
r2r new primitive R2R.Acme.VisualArbiter \
  --author acme --kind model-arbiter --monitor

# 规则仲裁或自行接入模型客户端。
r2r new primitive R2R.Acme.RuleArbiter \
  --author acme --kind arbiter
```

模型仲裁模板继承 `r2r.Arbitrator`，由 SDK 处理模型协议和流式文本。自定义仲裁模板返回 v2 决定，例如：

```python
def arbitrate(self, event, context):
    # 根据本次事件、可选意图和活动状态选择决定。
    return {"decision": {"kind": "wait", "reason": "no_change"}}
```

`monitor()` 读取标准消息 `sample.message`，返回 `r2r.Detection(key, present, data)`；信息不足时返回 `None`。共享状态需由原语同步，检测调用应遵守 `context.cancelled()`。输入订阅、新鲜度、稳定窗口和冷却由任务的 `monitor` 绑定控制，见 [仲裁器内的主动监测](../tasks/interaction-endpoint.md#仲裁器内的主动监测)。

## 任务脚手架

普通 DAG 模板默认生成 `Humanoid` 角色要求，运行前应与目标节点的 `morphology.type` 对齐。完整节点配置与实际执行步骤见[应用开发实践](../development-workflow.md)。

| 模板 | 用途 | 主要参数 |
| --- | --- | --- |
| `dag` | 普通有限步骤图，默认模板 | `--step`、`--param`、`--depends-on`、`--wait` |
| `service` | 声明共享实例并调用 | `--service`、`--call`、`--request` |
| `composed-service` | 将多个步骤封装为一次服务调用 | 公共 `--request-schema`、内部步骤、`--result`、任务 `--input` |
| `arbitration` | 由具名仲裁器选择服务或子流程 | `--arbiter`、`--arbiter-param`、`--intent`、`--call` |
| `--from FILE` | 从单任务 YAML/JSON 复制完整配置 | 保留嵌套组、显式绑定、数据源与已有扩展 |

### 普通调用与共享服务

```bash
r2r new task --id normalize_once \
  --step normalize:R2R.Acme.Normalize__acme \
  --param 'normalize:text=  hello  '

r2r new task --id normalize_shared --template service \
  --service normalizer:R2R.Acme.Normalize__acme \
  --call first:normalizer --request 'first:text=  hello  ' \
  --call second:normalizer --request 'second:text=${steps.first.result.text}'
```

多个 `--step` 或 `--call` 不隐含串行顺序。`${steps.first.result.text}` 自动建立数据依赖，仅控制先后时使用 `--depends-on second:first`。`--wait` 用于需要信号条件的场景。

### 多步骤组合服务

下面将同一文本能力调用两次，封装为一个公共输入输出接口：

```bash
r2r new task --id normalize_pipeline --template composed-service \
  --request-schema '{"type":"object","required":["text"],"additionalProperties":false,"properties":{"text":{"type":"string"}}}' \
  --service normalizer:R2R.Acme.Normalize__acme \
  --call clean:normalizer --request 'clean:text=${request.text}' \
  --call finish:normalizer --request 'finish:text=${steps.clean.result.text}' \
  --result '{"text":"${steps.finish.result.text}"}' \
  --input '{"text":"  hello  "}'
```

生成的 `services.flow` 包含公共契约、两个内部步骤和结果映射。任务入口只有一次 `service: flow` 调用。内部使用 `${request.text}` 读取本次公共输入，对外通过 `result.text` 返回结果。

已有组合服务定义可用 `--composed-service flow:@flow.json` 复用。文件内容为服务定义对象，包含 `request_schema/steps/result`，可增加 `on_event/publish`。这样同一服务既能由内部步骤调用，也能由声明的外部数据源触发。

### 仲裁调用服务

```bash
r2r new task --id reception --template arbitration \
  --arbiter reception:R2R.Acme.ReceptionArbiter__acme \
  --arbiter-param 'reception:model={"endpoint":"https://model.example/v1/chat/completions","model":"your-model","api_key_env":"ROBOT_MODEL_API_KEY","stream":true}' \
  --service normalizer:R2R.Acme.Normalize__acme \
  --call normalize:normalizer
```

单个仲裁器自动绑定所有新建入口；存在多个平级仲裁器时，为每个入口填写 `--intent STEP:ARBITER`。模板会补齐标准对话输入与仲裁输出，多仲裁器使用各自具名输入。通过 `--data-source NAME:JSON` 声明自定义端口时，已有明确路由保持不变，其余默认交互端口按需补齐。

未填写 `--request` 的服务意图省略 `request` 和 `slots`，由服务的 `request_schema` 提供参数契约和整体请求绑定。显式配置请求时按原映射执行。完整多步骤示例见 [tasks.composed.yaml](../../../r2r/examples/schema_driven_arbitration/tasks.composed.yaml)，包含对话仲裁、两个内部步骤和按钮触发。

### 连续数据和完整配置复用

`--bind-input STEP:PORT=VARIABLE` 与 `--bind-output STEP:PORT=VARIABLE` 绑定原语端口，`--background STEP` 标记持续采集步骤。外部流通过 `--data-source` 声明 `kind: stream`、标准消息类型和访问方向。

已有完整任务可直接复制：

```bash
r2r new task --from config/reception_tasks.yaml --id reception_copy
```

生成器保留源任务中的图版本、嵌套子流程、意图别名、模型参数和数据类型。复制后使用 YAML 或 Studio 编辑内部图；`--from` 用于复制完整流程，新建步骤参数用于逐步定义，两种方式分开使用。

## 终端向导与校验

省略原语 ID 或任务步骤时，命令在终端中打开向导。原语向导提供接口模板、请求和结果契约、端口、资源环境与版本。任务向导提供模板、共享服务声明与调用、组合定义、仲裁器和意图归属、数据源、公开结果和输入。主界面随终端高度滚动，保持当前字段与操作提示可见。结构字段支持 JSON 或 `@文件路径`，复杂图可直接在 Studio 编辑。

新建时检查声明格式、模式冲突、重复标识、服务引用、递归组合、依赖环和不存在的结果来源。原语存在性、实际版本、模型参数和端口类型还应通过工程契约检查：

```bash
r2r lint --config config/node.yaml
# 已导出完整能力快照时，离线校验实际原语契约。
r2r lint --tasks config/reception_tasks.yaml --contracts contracts.json
```

生成器沿用原子保存、覆盖确认和工程登记。修改已有 Python 原语 spec 时保留业务函数及请求、配置、返回与仲裁契约；切换实现方式时新建对应模板，再迁移业务代码。
