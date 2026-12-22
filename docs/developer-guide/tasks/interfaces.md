# 子流程与原语的统一接口

普通子流程、意图子流程和组合服务沿用原语的 `request_schema` 与 `result_channels` 声明命名输入、返回通道、类型、默认值和必填项。这样可以在保留公开接口的前提下，把内部实现从单个原语换成多层子图。既有配置省略契约时沿用原有行为，新建流程可在设计阶段声明接口。

## 输入、实现与返回

普通子流程和组合服务都通过 `request_schema` 定义输入，内部引用随调用方式而定。普通子流程从 `context` 接收值，内部读取 `context.字段名`。组合服务从每次调用的 `request` 接收值，内部读取 `request.字段名`。服务实例的初始化配置另由原语的 `params.config` 提供。

```yaml
graph_version: 2
steps:
  - step_id: normalize
    request_schema:
      type: object
      additionalProperties: false
      required: [text]
      properties:
        text: {type: string}
        locale: {type: string, default: zh}
    context:
      text: 来一杯咖啡
    steps:
      - step_id: clean
        action: R2R.Mock.Reception.Text
        params:
          text: {from: context.text}
    result:
      text: {from: steps.clean.result.text}
    result_channels:
      - {name: text, type: string}
  - step_id: consume
    action: R2R.Mock.Reception.Text
    params:
      text: {from: steps.normalize.result.text}
```

示例用 `result` 将内部 `clean` 的结果映射为子流程的 `text`，再用 `result_channels` 声明这个公开通道，供 `consume` 引用。通道默认必需，设置 `required: false` 后可省略该通道。校验会拒绝契约之外的额外返回字段。通道类型与原语一致，支持 `string`、`integer`、`number`、`boolean`、`object`、`array`、`null` 和 `any`，并兼容 `int`、`float`、`bool`、`dict`、`list` 别名。

输入定义沿用请求契约的对象、数组、枚举、默认值、必填项及额外字段约束，加载时检查契约、字面量和映射，带来源引用的值则在运行时解析后再次校验。每层嵌套分别执行这些检查：输入无效时不执行内部业务步骤，输出无效时不向下游发布成功结果，因此父流程只需引用直接子流程通过校验的公开返回。

意图子流程采用相同的输入与输出声明。其 `context` 可以映射 `context.intent.slots`；普通子流程由依赖触发，意图子流程由仲裁激活。完成事件中的 `event.data.result` 是经过输出契约校验的公开结果。输入或返回契约错误进入活动失败路径，保留查询和取消能力，不发布活动成功事件。

## 单原语与组合服务替换

调用节点保持如下形式：

```yaml
steps:
  - step_id: normalize
    service: text_service
    request: {text: 来一杯咖啡}
  - step_id: consume
    action: R2R.Mock.Reception.Text
    params:
      text: {from: steps.normalize.result.text}
```

服务可以绑定单原语：

```yaml
services:
  text_service:
    primitive: R2R.Mock.Reception.Text
```

也可以换成组合实现，调用步骤和下游引用保持不变：

```yaml
services:
  text_service:
    request_schema:
      type: object
      required: [text]
      additionalProperties: false
      properties:
        text: {type: string}
    steps:
      - step_id: clean
        action: R2R.Mock.Reception.Text
        params:
          text: {from: request.text}
    result:
      text: {from: steps.clean.result.text}
    result_channels:
      - {name: text, type: string}
```

示例使用接待场景已有的 Text mock。原语需注册到当前节点能力目录。组合可以继续调用其他组合服务，调用图保持无环；结构嵌套仍遵循最多 16 层等现有限制。

## 状态与管理能力

查询继续使用同一个 `StepClient`。单原语、普通子流程、组合调用和已激活的意图活动都可查询；意图活动使用事件中的 `instance_id`，从而区分同一意图的多次激活。

```python
from r2r import StepClient

flow = StepClient(session_id, "normalize", socket_path="/tmp/r2r_daemon.sock")
state = flow.get()
print(state["state"], state["kind"], state["interface"])
for child in flow.children():
    print(child["step_id"], child["parent_step_id"], child["state"])
```

查询得到的 `interface` 描述 `request_schema` 和 `result_channels`。如果需要查看内部执行，可用 `children` 获取直接子步骤的 ID，或调用 `children()` 获取步骤清单，再用同一客户端继续向下查询。清单中的 `parent_step_id` 只记录包含关系，控制依赖仍由任务图表达。

不同结构按自身执行语义提供状态：普通子流程汇总内部失败与执行状态，组合调用反映本次请求的执行状态，意图活动保留 RUNNING、WAITING、PAUSED、FAILED 等仲裁状态。查询记录沿用会话日志，并遵循现有日志保留策略。

`live: true` 随查询对象表达不同含义：组合查询表示会话仍活跃，其状态来自调度器与日志的聚合；单原语查询则表示原语管理端点已应答。组合由会话协调器管理，配置 revision 和 generation 使用占位值，内部资源版本应查询对应实例；会话结束后保留只读查询记录，实例修改操作在活跃会话中执行。

管理工具先读取 `capabilities` 再显示操作：

| 能力 | 单原语 | 普通子流程、组合调用、意图活动 |
| --- | --- | --- |
| 查询 | 统一步骤接口 | 统一步骤接口 |
| 查询内部步骤 | 空清单 | 直接内部执行步骤 |
| 修改配置 | 常驻实例声明 `config_schema` 时支持 | 进入内部，管理实际资源拥有者 |
| 绑定资源 | 常驻实例的配置资源字段 | 进入内部，管理实际资源拥有者 |
| 重启 | 实例明确支持时开放 | 返回 `UNSUPPORTED_OPERATION` |

步骤清单提供关系和状态，管理操作则应根据实时 `get()` 返回的 `capabilities` 决定。需要管理内部常驻原语时，可用步骤记录中的 `service_id` 创建 `StepClient`，定位实际服务拥有者；同一拥有者可被多个组合调用共享，因此应按实例归属管理。

管理入口按实际资源归属提供：组合调用聚合内部步骤，配置、资源绑定与重启由内部常驻原语的 API 执行；直接重启组合整体会返回 `UNSUPPORTED_OPERATION`，以防重复执行物理动作。任务取消使用 `SessionClient.cancel()`，意图切换和恢复由仲裁机制处理，组合调用仍遵循 `after_step` 恢复约束。

## Studio 配置

在子流程属性或输入 Dock 中打开“输入接口定义”，选择字段类型、必填项和默认值，再配置流程输入来源。服务使用相同表单，内部引用前缀显示为 `request`；子流程显示为 `context`。正式声明优先于自动推导，所有正式声明的字段都会保留在 Dock 和来源选择器中，便于逐步填充内部实现。

输出 Dock 先配置返回通道的来源，再在“输出接口定义”中选择类型和必填项。单原语服务的接口由原语提供，组合实现的接口由开发者在边界声明。所有编辑仍写回现有 YAML，不创建第二套接口配置文件。
