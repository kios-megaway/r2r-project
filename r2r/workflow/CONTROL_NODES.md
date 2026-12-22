# 事件与结构化控制节点

本批在 `r2r.workflow.v1` 开发协议中增加 `wait_event`、`scope`、`parallel`、`foreach` 和 `repeat`。
节点 ID、词法作用域、输入输出校验与现有 call/subflow 使用同一套规则。每个容器内部可以继续组合其他节点。

## 事件等待

流程通过可选的 `events` 映射声明事件载荷契约。相同事件名在主流程和子流程中必须使用相同契约。
事件名字和关联键分别表示“发生什么”和“属于谁”，例如 `drink_answer` 与一次来访的 ID。

```yaml
events:
  drink_answer:
    type: object
    properties:
      choice: {type: string, enum: [coffee, beverage, none, unclear]}
    required: [choice]
    additionalProperties: false
steps:
  - id: answer
    type: wait_event
    event: drink_answer
    correlation: {$ref: input.visitor}
    timeout_s: 30
```

输出为事件载荷，可通过 `steps.answer.choice` 引用。进入等待时记录事件位置，只有此后发布、
尚未过期、类型与关联键匹配的事件才会被使用。旧状态读取应由另一个明确的能力实现，不能借此等待接口读取旧回答。
多个已经存在的匹配等待者可以收到同一个事件，属于广播语义；它不是消费者之间的任务分配队列。

对于“发开门指令，同时等待门状态”这类组合，设备可能在等待分支初始化之前就完成动作。
可以显式设置 `since: run_start`，从当前运行实例接纳时的位置开始查找事件，接住同一实例内较早到达的确认。
默认 `since: wait_start` 仍从当前等待开始。`run_start` 不读取启动前的旧事件，也不等同于读取最新状态；
应搭配唯一来访/动作关联键，只用于对应阶段的一次确认。反复对话等待使用默认值，避免重复使用同一回答。

应用事件源在同一执行器事件循环内调用：

```python
runtime.publish_event(
    "drink_answer", visit_id, {"choice": "coffee"},
    event_id="answer_001", ttl_s=60,
)
```

发布返回 `event` 和 `duplicate`。event ID 为字母开头的 1..64 位标识，关联键为 1..128 位字符串。
事件 TTL 为大于 0 且不超过 3600 秒，默认 60 秒。有效期内重复 ID 和相同内容不会产生新事件、延长 TTL 或唤醒新等待者；
同 ID 的不同内容会报冲突。TTL 过后可清理该事件，重新使用 ID 会成为新的事件，来源应保持事件 ID 唯一。

载荷必须是有限 JSON，最多 64 KiB。发布时先做通用 JSON 校验，等待者再按自己声明的事件契约校验。
不符合契约的匹配事件会使等待失败，避免将错误数据用于下一动作。超时结束为 `FAILED/WAIT_TIMEOUT`，
等待和中断观察者退出时会注销订阅，使用异步等待而不是占用原语 Worker。

有效事件默认最多 1000 条，可用构造参数 `event_capacity` 调整为 1..10000。发布时清理已过期记录，
满容量时抛 `EventInboxFull`，调用者决定重试或丢弃策略。数据库中的事件顺序可跨进程重开后保留，
当前通知只在单协调器进程内发送；没有开放远程发布 API 或跨进程通知通道。

## 事件入口与去重

先发布已检测到的事件，再显式请求启动一个业务实例：

```python
runtime.publish_event("visitor_arrived", visit_id, {"visitor": visit_id}, event_id="camera_arrival_001")
admission = runtime.admit_event(
    compiled, {"visitor": visit_id}, event_id="camera_arrival_001",
    trigger_id="reception", dedup_key=visit_id, max_active=1,
)
```

入口会检查事件存在、有效、符合入口流程的声明契约，再原子执行容量检查和实例创建。
应用负责将事件载荷映射为流程输入。`trigger_id + dedup_key` 表示一次业务的稳定身份，摄像头重复检测
同一次来访时应复用此键。不同原始事件可以归并到同一业务实例；同业务键变更输入或 revision 会报冲突。
入口关联记录与实例在同一事务提交，去重在状态库重开后继续有效，保留期与实例保留期相同。

`max_active` 默认 1，可配置为 1..100。容量按整个状态库计算，计入 `PENDING`、`RUNNING` 和
`NEEDS_ATTENTION`，待确认设备结果的请求会继续占用容量；可以通过第三批的显式 reconcile 核对并关闭旧实例。重复接纳已有实例不占用新容量。
忙碌返回 `{accepted: false, code: BUSY}`，本批没有后台排队或自动重试。直接 `start()` 的应用调用
不受此入口容量策略约束；同一设备的所有业务应由应用统一走受控入口，最终设备授权在后续控制层完成。

## 作用域、超时和中断

作用域声明自己的输出契约，正常路径和处理路径都必须产生同一类型的结果：

```yaml
- id: guarded_dialogue
  type: scope
  timeout_s: 35
  steps:
    - id: dialogue
      type: subflow
      workflow: drink_dialogue
      inputs:
        visitor: {$ref: input.visitor}
  output_schema:
    type: object
    properties:
      choice: {type: string, enum: [coffee, beverage, none, unclear]}
    required: [choice]
    additionalProperties: false
  outputs: {$ref: steps.dialogue}
  on_timeout:
    steps: []
    outputs: {choice: none}
  interrupt:
    event: visitor_left
    correlation: {$ref: input.visitor}
  on_interrupt:
    steps: []
    outputs: {choice: none}
```

`visitor_left` 也需要在流程 `events` 中声明。`interrupt` 在进入作用域时开始观察；相应事件触发后
停止作用域主体，通过 `on_interrupt` 产生结果。没有处理路径则以 `SCOPE_INTERRUPTED` 失败。
在业务设计中，处理路径的输出应明确表达离开/结束状态，并让后续流程据此分支；完整迎宾示例在外层
服务作用域收到离开事件后直接结束，不继续饮品或参观。

`on_timeout` 处理作用域期限或内部事件等待期限，`on_error` 处理明确的能力失败和有界循环耗尽。
主体步骤结果不会泄漏到处理路径；处理路径可读作用域之前的结果和自身已完成步骤。
处理路径的步骤不受主体的超时计时器约束，可自行嵌套带期限的 scope。
输出契约错误和未知设备结果不能被 `on_error` 当成成功恢复。

超时、中断和并行结束会先取消并收拢相关协程。若涉及未确认停止的真实能力调用，则进入
`NEEDS_ATTENTION`，不执行恢复路径、不推进下一动作。内置 mock 是可确认取消的纯模拟；
FunctionAdapter 和 OperationTaskAdapter 不因协程返回就获得设备停止确认。第三批的
[受管动作接口](MANAGED_ACTIONS.md)可以向实际设备后端定向请求停止，确认后才允许恢复路径继续。
这里不提供物理回滚。取消确认期限与失控适配器隔离规则见 [工作流手册](README.md)。

## 并行与结果汇总

```yaml
- id: door
  type: parallel
  mode: all
  branches:
    - id: command
      steps:
        - id: press
          type: call
          capability: press_door
          inputs:
            visitor: {$ref: input.visitor}
      output_schema:
        type: object
        properties:
          completed: {type: boolean, enum: [true]}
        required: [completed]
        additionalProperties: false
      outputs: {$ref: steps.press}
    - id: confirm
      steps:
        - id: sensor
          type: wait_event
          event: door_opened
          since: run_start
          correlation: {$ref: input.visitor}
          timeout_s: 10
      output_schema:
        type: object
        properties:
          open: {type: boolean, enum: [true]}
        required: [open]
        additionalProperties: false
      outputs: {$ref: steps.sensor}
```

`all` 等待所有分支成功，结果为 `{command: ..., confirm: ...}`。可以引用
`steps.door.confirm.open`。任一分支失败时，先停止其他分支，再确定整个节点的状态。
各分支可读并行节点之前的结果，内部步骤各自隔离，禁止跨分支引用和共享变量写入。

`first` 等待首个进入终态的分支，成功时返回 `{branch: <分支ID>, result: <分支输出>}`，
失败时结束并行节点；同一轮观察到多个终态时按声明顺序选择。各分支输出必须兼容第一分支的契约。
返回之前先停止其他分支。任何分支的未知动作结果具有优先级，不能被某个成功分支覆盖。
它适合事件之间的竞争；涉及设备动作时，使用受管动作的停止确认和设备授权，未确认结果仍具有优先级。

并行分支数量为 1..16。框架不自动让单 actor 支持并发，也不会因声明 parallel 就允许两个分支
同时控制同一手臂。现有 Operation task 仍保留自己的忙碌检查。

## 有界循环

`foreach` 顺序处理一个类型化数组，并将每轮显式输出汇总为数组：

```yaml
- id: route
  type: foreach
  items: {$ref: input.checkpoints}
  max_items: 20
  steps:
    - id: navigate
      type: call
      capability: navigate
      inputs:
        place: {$ref: loop.item}
  output_schema: {type: string}
  outputs: {$ref: loop.item}
```

`loop.item` 和 `loop.index` 只在当前循环体内可用；嵌套循环使用最近一层，子流程通过显式输入接收外层值。
数组超过 `max_items` 时在执行首轮前失败，空数组返回空结果。每轮步骤有独立作用域、节点路径和调用 ID。

`repeat` 使用固定的 `count` 上限，可在每轮结束后检查停止条件：

```yaml
- id: clarification
  type: repeat
  count: 3
  collect: last
  steps:
    - id: answer
      type: wait_event
      event: drink_answer
      correlation: {$ref: input.visitor}
      timeout_s: 30
  output_schema:
    type: object
    properties:
      choice: {type: string, enum: [coffee, beverage, none, unclear]}
    required: [choice]
    additionalProperties: false
  outputs: {$ref: steps.answer}
  until:
    value: {$ref: steps.answer.choice}
    equals: unclear
    negate: true
```

这个例子在答案不再是 `unclear` 时完成。`until` 可读本轮已完成步骤和 `loop.index`，使用标量
比较，可选 `negate` 默认为 false。达到 count 仍未满足条件时以 `LOOP_EXHAUSTED` 失败，
不会假定最后一次回答有效。没有 until 时执行固定轮数。

`collect` 默认 `all` 返回各轮结果数组，`last` 返回最后一轮结果，方便子流程输出最终确认的值。
`count` 和 `max_items` 为 1..100。每个实例还有总节点预算，默认 10000，可通过 `node_budget`
在 1..100000 之间配置，用于约束嵌套循环的展开。结果仍受 64 KiB 限制，长时间模型推理应放在能力内部。

完整可运行组合见 [事件迎宾与巡检示例](../examples/reception_workflow/README.md)。
