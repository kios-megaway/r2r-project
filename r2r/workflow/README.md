# R2R 0.7 通用工作流（开发中）

本模块包含 `V0.7.0` 前四批工作流后端实现。它将业务流程、能力契约和部署绑定分开，支持顺序调用、
条件分支、子流程、事件等待、作用域、结构化并行和有界循环，并保存独立的运行实例和事件记录。现有 Task/DAG、OperationPipeline、
Job 和 Flow v1 继续使用原有语义。本轮暂不涉及 Studio。

引擎、SQLite 状态库和 JSON 接口使用 Python 标准库。读取 YAML 需要 PyYAML。
从 R2R 源码目录运行 `python3 -m workflow --help`。发布目录保留相同入口；本轮没有生成发布包。

## 先运行一个完整示例

见 [迎宾示例](../examples/reception_workflow/README.md)。它包含前往门口、开门、询问来意、
返回前台、询问饮品、饮品分支、参观及返回。所有能力均使用明确标识的 mock 绑定。
同目录的 `inspection.yaml` 使用相同引擎组织巡检，控制语义与业务领域无关。

## 开发流程

1. 在能力目录声明稳定的能力 ID，以及输入、输出契约。
2. 通过 `call`、`switch`、`subflow` 编写业务流程。流程仅引用能力 ID，不写原语路径或控制 topic。
3. 在部署绑定中选择适配器和实现。不同作者的原语使用现有的完整注册 ID，适配器按精确 ID 查找。
4. 执行校验，然后用 mock 验证各个分支。
5. 在应用中显式注册能力适配器，创建持久化状态库和执行器。部署绑定与全部子流程一起参与 revision 计算。

### 三份文档

- `r2r.capabilities.v1`：能力目录，每项包含 `input_schema` 和 `output_schema`。
- `r2r.workflow.v1`：流程 ID、输入输出契约、结构化步骤和输出映射。
- `r2r.workflow.bindings.v1`：能力 ID 到 `adapter`、`config` 的映射。

结构 schema 在 `schemas/*workflow*.schema.json` 和 `schemas/capabilities-v1.schema.json`。
编译器还负责类型兼容、作用域、重复节点、子流程依赖和部署引用检查，结构 schema 不能替代编译。
未知版本、节点类型和控制字段直接报错。旧 `flow.yaml` 不会被解释为新 workflow。

Schema 子集支持 `object`、`array`、`string`、`integer`、`number`、`boolean`、`null`，以及
`properties`、`required`、布尔 `additionalProperties`、`items`、`enum`、`minimum`、`maximum`
和 `description`。不支持的关键词直接拒绝。建议对象契约写明 `additionalProperties: false`。

### 节点与变量

```yaml
steps:
  - id: ask
    type: call
    capability: ask_drink
    timeout_s: 30
    inputs:
      visitor: {$ref: input.visitor}
      scenario_choice: {$ref: input.mock_drink}
  - id: choose
    type: switch
    value: {$ref: steps.ask.choice}
    cases:
      - equals: coffee
        steps:
          - id: coffee
            type: subflow
            workflow: coffee_service
            inputs:
              visitor: {$ref: input.visitor}
    default: []
```

`$ref` 是一个完整 JSON 值，支持 `input.<字段>` 和 `steps.<节点ID>.<字段>`，也可引用整个
`input` 或某个步骤的完整输出。引用保持类型，不做字符串替换，也不执行 Python/JavaScript。
只允许访问本作用域已完成步骤和契约中的必填字段。分支内部结果不自动流出；需要合并结果时，
用具有明确输出契约的子流程封装。节点 ID 在一个流程内唯一，子流程有独立作用域，首版禁止递归。

`switch` 必须声明 `default`，每个 case 使用标量常量和 `steps`。只执行匹配的一个分支。
新增控制节点与组合方式见 [事件与控制节点](CONTROL_NODES.md)。条件仅使用类型化字段引用、标量比较和可选取反，不执行代码表达式。

流程输入、单次能力输入/输出和流程输出最多 64 KiB，完整编译定义最多 1 MiB。
图像、视频和模型文件通过 Stream、资源引用传递。

## 应用接入

```python
from workflow import FunctionAdapter, RunStore, WorkflowRuntime, compile_workflow

# 由应用加载的字典：workflow_doc / capability_catalog / deployment / subflow_docs。
compiled = compile_workflow(workflow_doc, capability_catalog, deployment, subflow_docs)

async def navigate(inputs, context, config):
    # 应用显式接入自己的导航服务，向控制端传递 context.invocation_id。
    result = await navigation_client.go(inputs["place"], request_id=context.invocation_id)
    return {"arrived": result.arrived}

# 名称为完整注册 ID；若原语作者后缀存在，也必须保留。
adapter = FunctionAdapter({exact_primitive_id: navigate})
with RunStore("state/workflows.sqlite") as store:
    runtime = WorkflowRuntime(store, {"function": adapter})
    try:
        run_id = runtime.start(compiled, inputs, request_key="reception_001")
        result = await runtime.wait(run_id)
    finally:
        await runtime.close()
```

上面的 `navigation_client` 是应用已有服务。`FunctionAdapter` 不会绕过 Worker，直接装载原语文件。
绑定形式为 `adapter: function` 和 `config: {handler: <完整实现ID>}`。所有函数必须是异步函数，
接受 `(inputs, context, config)` 并返回符合契约的 JSON；同步阻塞代码应由适配器移到受管线程/进程。
`context` 包含 run ID、revision、完整节点路径、稳定 invocation ID 和超时时间。

绑定可携带 `resources` 和 `options` 对象。资源描述文件仍由既有 `ResourceSpec.from_file()` /
`ResourceManager` 解析和管理，具体适配器负责加载、缓存、释放和记录实际版本。
FunctionAdapter 的配置不会将资源 ID 自动解释成模型对象。需要框架管理的固定资源加载时，使用
[managed_action 绑定](MANAGED_ACTIONS.md)。本轮没有新增跨进程模型缓存。
迎宾 mock 的资源字段仅用于展示不同技能绑定，mock 不执行资源解析或加载。

### 现有 Operation 任务

应用可以创建 `OperationTaskAdapter({alias: task_handle})`，在绑定中写
`adapter: operation_task`、`config: {session: <alias>}`。`task_handle` 是应用通过既有
`DaemonClient.task(session_id)` 或 `start_task()` 得到并持有的句柄。

适配器等待 READY，使用稳定调用 ID 提交一次 goal，然后查询结果。它调用整个既有任务流水线，
不能选择流水线中的任意 actor。返回契约为必填 `status: COMPLETED` 的对象。
现有任务成功状态没有通用业务输出，因此该适配器不能直接作为结构化对话结果来源。
每个适配器实例按实际 session ID 拒绝重叠调用；跨进程的忙碌状态仍由原任务入口确认。
它不执行全局取消，也不自动启动另一个 task 代替失败的已有会话。

自定义适配器需要实现：

```python
class MyAdapter:
    def validate_binding(self, config, contract):
        # 静态检查绑定、契约和应用已注册的目标，不能产生设备动作。
        ...

    async def invoke(self, context, config, inputs):
        # 返回契约输出；仅在明确收到失败结果时抛 CapabilityFailed。
        # 网络中断、未知执行结果等应抛 OutcomeUnknown 或其他异常。
        ...
```

流程文件不能动态 import 模块。能力代码和凭据由应用部署，数据库保存的绑定应只包含非敏感标识。

## 运行身份和持久化

SQLite 保存编译定义、revision、输入、状态和单调递增事件游标。查询快照标识为
`r2r.workflow.run.v1`，事件标识为 `r2r.workflow.event.v1`。开始外部调用前先持久化
`CALL_ISSUED`，其中含稳定 invocation ID。相同 `request_key`、revision 和输入返回同一实例；
相同 key 携带不同内容会报冲突。该机制防止本状态库重复接单，设备端仍需按自己的协议处理请求身份。

状态为 `PENDING`、`RUNNING`、`COMPLETED`、`FAILED`、`CANCELLED`、`NEEDS_ATTENTION`。
明确的能力失败或输出契约错误结束流程。未能确认停止的调用超时、传输异常和关闭协调器时的在途动作进入
`NEEDS_ATTENTION`；受管动作超时且已确认停止时，可以进入声明的超时处理路径。运行记录保留当时已完成的节点结果，失败后没有自动重试或物理回滚。

一个状态库同时只允许一个写协调器；查询接口以只读方式连接，不会干扰正在运行的实例。
重新打开写协调器时，把遗留的 PENDING/RUNNING 实例标记为 `NEEDS_ATTENTION`。
已提供显式 `runtime.cancel(run_id)` 和 `runtime.reconcile(run_id)`，用于定向停止、查询事实和关闭已确认停止的旧实例。
它们不重发调用意图，也不自动续跑。受管单动作通过同一状态库的设备授权方仲裁占用；
多库、多进程的实际设备仍需集中到统一控制入口。详细说明见 [受管动作开发](MANAGED_ACTIONS.md)。

`runtime.wait()` 的客户端超时不会取消流程。适配器调用超时会停止下游推进；取消协程不代表
机器人已停止。适配器须响应协程取消并自行管理它已提交的外部请求。取消确认等待默认最多 0.25 秒，
可通过 `cancellation_grace_s` 调整到不超过 5 秒。超时未退出的适配器协程会被隔离，迟到结果不会推进流程，
执行器拒绝接纳新实例，直到外部完成设备核对并重新创建执行器。协程退出本身仍不代表设备停止。
异步框架不能抢占阻塞整个事件循环的同步设备代码。
同步磁盘写入采用 SQLite FULL/WAL，适合首版单协调器验证；还未开展吞吐基准或多机器人负载优化。
状态库、已完成实例和事件暂不自动清理，部署方需管理磁盘保留策略。

## 当前 CLI

- `python3 -m workflow validate ...`：协议、契约、引用和部署映射检查；适配器自身检查在应用注册后进行。
- `python3 -m workflow run ... --mock`：只允许内置 mock 绑定。
- `python3 -m workflow get RUN_ID --store ...`：查询固定运行快照。
- `python3 -m workflow list --store ...`：实例列表，最多 200 条。
- `python3 -m workflow events RUN_ID --store ... --after N --limit 200`：事件分页。
- `python3 -m workflow calls RUN_ID --store ...`：已保存的调用身份与结果。
- `python3 -m workflow devices --store ...`：当前持久化设备占用。

事件驱动的迎宾与巡检示例还可使用 `examples/reception_workflow/run_events.py`，详见示例手册。

它保留为独立的离线验证与 mock 入口。Daemon 托管执行、CLI 和 REPL 接入见 [服务开发手册](SERVICE.md)。
真实能力通过应用注册适配器接入；CLI 不提供任意插件导入或硬件执行开关。

## 后续升级

第二批已实现事件等待与入口去重、作用域及超时/中断处理、结构化并行和有界循环。
第三批已提供本机受管单动作控制器、固定资源版本与指纹、持久化设备授权、定向取消和重启核对。
第四批已提供 Daemon/Worker 受管集成与 CLI。后续重点是生产设备驱动、既有池调度、跨机权威以及业务检查点与续跑策略。Studio 后续使用同一语义协议接入。

测试：从源码根目录运行 `python3 -m unittest discover -s workflow/tests -v`，
或配置 CMake 后运行 `ctest --test-dir build -R workflow_python --output-on-failure`。


## Daemon 与受管 Worker 接入

第四批已加入 Daemon 托管流程服务、独立 Python 受管 Worker、定向执行/查询/停止协议与 CLI。
`r2r_cli new managed-action` 可生成可运行的完整开发模板，目标命名沿用作者后缀规则。
协调服务仅解析校验资源，权重和自定义对象在 Worker 加载与缓存。
接入方法和当前边界见 [服务开发手册](SERVICE.md)，
[跨进程策略切换示例](../examples/reception_workflow/service/README.md)可通过真实 Daemon 运行。
