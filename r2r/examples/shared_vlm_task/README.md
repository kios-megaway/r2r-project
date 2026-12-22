# Task 中的共享 VLM 与信号汇总

本例通过普通 Task 启动一个常驻 VLM 模拟原语，分别判断访客到达和离开。两次请求使用不同提示词，共享同一个模型对象；结果归属到各自的调用步骤，再由信号汇总节点判断是否进入下一阶段。

`primitives/R2R_Example_SharedVLM.py` 使用确定性的观察值模拟推理。`observation: true/false/null` 分别返回 `match/no_match/uncertain`。结果同时包含 `pid`、`load_id` 和 `call_index`，便于核对模型复用。

## 运行配置

将本目录的 `primitives` 加入工程 Python 原语目录，并将 `tasks.yaml` 中的任务加入工程任务配置。加载工程、启动 Daemon 后执行：

```bash
r2r run shared_vlm_reception
```

原语发现和能力注册沿用现有工程流程。也可通过 CLI 的 `validate` 或应用 `validate_plan` 检查任务；运行结果在普通会话日志中查询。

`services.vlm` 是模型所有者，`params` 保存权重与加载选项。`check_arrival` 和 `check_departure` 使用 `service: vlm` 引用这一实例，`request` 保存各阶段的提示词和观察输入。框架自动创建一个原语实例并管理其常驻通道，调用步骤和汇总步骤仍由同一 Task 调度器处理。原有“owner action step + service 引用”写法继续兼容。

## 原语开发

普通 `action` 与共享 `service` 使用同一份请求契约。示例的 `args` 仅包含 `weights` 和 `report`，每次变化的 `prompt`、`observation`、`visitor_id` 等字段由 `request_schema` 声明，返回字段由 `result_channels` 声明。固定请求拒绝未知字段；观察值、历史值和访客标识保留示例需要的通用数据类型，其中访客标识允许任务中的数字编号或字符串。

实现 `serve(request, context)` 后，基类的 `execute()` 已能完成一次请求。示例显式保留 `execute_once()` 转发，以展示普通与共享调用的共同入口；框架负责服务请求循环、编号、队列、取消及结果关联。可在能够导入本例原语与 SDK 的环境中执行以下验证：

```python
from R2R_Example_SharedVLM import UserPrimitive
from r2r import InvocationContext
from r2r.testing import PrimitiveTest

with PrimitiveTest(UserPrimitive, params={"weights": "mock-v1"}) as service:
    first = service.call(
        {"prompt": "Check arrival", "observation": True, "visitor_id": 1},
        context=InvocationContext(session_id="test", request_id="arrival"),
    )
    second = service.call(
        {"prompt": "Check departure", "observation": False, "visitor_id": 1},
        context=InvocationContext(session_id="test", request_id="departure"),
    )
    assert first["success"] and second["success"]
    assert first["data"]["load_id"] == second["data"]["load_id"]  # 同一模型实例。
    assert [first["data"]["call_index"], second["data"]["call_index"]] == [1, 2]
    assert second["data"]["request_id"] == "departure"  # 结果归属本次请求。
```

真实模型可在 `setup()` 中通过资源管理器取得权重租约，在 `teardown()` 中关闭本次创建的模型及租约。实例级 `init()/cleanup()` 由 Worker 实例池管理，这里的 `setup()/teardown()` 对应本次有限调用或整段共享服务生命周期。部分初始化失败也会进入清理，因此清理逻辑应允许资源尚未创建。

连续策略的请求预算、消息身份和 Stream 回放见[有界连续推理参考](../stream_policy/README.md)，完整契约与审查要求见 [AI 编写原语](../../../docs/developer-guide/primitives/ai-authoring.md)。

| 调用形式 | 加载选项 | 本次输入 | 生命周期 |
| --- | --- | --- | --- |
| `action: R2R.Perception.VLM` | step 的 `params` | 一次执行参数 | execute → setup → serve 一次 → teardown |
| `services.vlm`，由 step 的 `service: vlm` 引用 | 服务绑定的 `params` | 每个调用步骤的 `request` | setup → 多次串行 serve → teardown |

服务所有者在 `services` 中单独声明，不占用业务 step；调度器自动设置后台执行和框架保留的服务通道。`resident` 不代表服务能力，只有覆盖 `serve()` 才能被绑定。调用步骤的 `request` 不会覆盖服务实例的 `self.params`。多模态输入建议先由采集/同步原语封装成一个具备 `sample_id`、时间戳、图像引用和关节状态的 `observation` 对象，再整体传入：

```yaml
services:
  vla:
    primitive: R2R.Robot.VLA.Inference
    params: {weights: grasp-v3}
input:
  observation: {sample_id: sample-42, frames: {front: "stream://...", left: "stream://...", right: "stream://..."}, joints: "blob://..."}
steps:
  - step_id: infer
    service: vla
    request:
      observation: {$ref: input.observation}
      instruction: "抓取红色杯子"
```

请求也可以直接整体引用 `request: {$ref: steps.snapshot.result.observation}`，避免重复列出多路图像和关节字段。实际图像/张量走 Stream/Blob，控制请求只传引用和小型元数据。采样对齐由采集适配器保证，并通过 `sample_id`、时间戳及允许偏差做校验。

`context` 在两种模式下提供相同接口：`cancelled()`、`activation`、`request_id`、`operation_id`、`device_grants`、`result()` 和 `stopped()`。动作身份和授权按本次调用固定，读取返回副本。返回普通字典表示业务数据并默认成功；显式失败使用 `context.result(data, success=False, message="...")`。业务字典中的 `success`、`data`、`message` 字段保持为业务数据，框架不会将它们猜测为执行状态。设备动作在实际控制器确认停止后，可将 `context.stopped(evidence={...})` 合入业务结果；取消标记本身不证明停止。

旧的 `execute()`、`ResidentService`、`OperationEndpoint` 实现继续使用原生命周期。已有 operation 协议仍负责应用目标接入、操作审计和业务里程碑；Task service 则负责 Task 内步骤调用。两者复用 `r2r.operation.v1` 的实例身份、请求关联、终态、取消和历史查询传输，不合并成同一种业务编排入口。采用可选 `serve()` 的新原语可通过有限 `execute()` 调用一次，也可经 Task service 或 operation 通道连续处理请求。完整 mock 见 `primitives/R2R_Example_SharedVLM.py`。

## 信号汇总

`R2R.Control.SignalGate` 在调度器中读取各来源的最新有效结果。下面的条件要求访客存在且机械臂没有持物，并持续稳定 300 毫秒：

```yaml
- step_id: ready_to_greet
  action: R2R.Control.SignalGate
  params:
    mode: state
    sources:
      visitor:
        signal: check_arrival.result
        field: verdict
      occupied:
        signal: arm.state
        field: holding_object
    rule:
      and:
        - visitor
        - not: occupied
    max_age_ms: 1500
    stable_ms: 300
    timeout_ms: 10000
```

片段中的 `arm` 是同任务中的机械臂状态原语，需自行接入。`field` 可使用点分路径；布尔值直接参与逻辑运算，`match/no_match/uncertain` 对应真、假、未知。其他标量可通过 `equals` 转为布尔判断。默认只在通过时提前完成；设置 `complete_on: settled` 可在明确为假时立即输出 `rejected`。

节点完成时输出 `result`，并且只发出 `passed/rejected/unknown` 中的一个条件信号。后继通过 `waits.start: ready_to_greet.passed` 等待选中分支。未选分支记录为 `SKIPPED`，其后按 OR 连接的汇合可以等待实际执行的分支。

| 配置 | 行为 |
| --- | --- |
| `mode: state` | 根据结果载荷计算真、假、未知 |
| `mode: event` | 有效事件已出现时为真，尚未出现时为未知 |
| `rule` | 具名来源或嵌套 `and/or/not` |
| `max_age_ms` | 事实有效期；0 表示本次会话内保留，可逐来源覆盖 |
| `stable_ms` | 条件连续成立的时长，默认 0 |
| `timeout_ms` | 本节点求值期限，默认 30000，范围 1..3600000 |
| `reset` | 同任务信号引用，清除该信号之前的观察轮次 |
| `complete_on` | `passed` 默认等待通过或超时；`settled` 允许明确为假时立即结束 |

来源没有数据、载荷字段不存在、结果不确定或事实过期时，状态均为未知。`not: visitor` 需要有效的“无人”结果才能成立。一个来源可以被多个节点独立观察，信号采用广播与会话隔离，重复事件不刷新有效期。

## 动态数据与重复阶段

`dynamic_tasks.yaml` 展示了共享同一 VLM 实例的两轮访客接待。每轮独立询问、必要时补问、选择饮品分支并汇合到参观步骤；补问读取本轮询问结果，第二位访客不会读到第一轮的结果。

```yaml
input:
  question: "请问您想喝什么？"
context:
  visitor_id: visitor-17
steps:
  - step_id: ask
    service: vlm
    request:
      prompt: { $ref: input.question, type: string }
      visitor: { $ref: context.visitor_id, type: string }
  - step_id: clarify
    service: vlm
    waits:
      start: ask.no_match
    request:
      previous: { $ref: steps.ask.result.verdict, type: string }
```

步骤组通过 `repeat: 2` 产生不同轮次的激活身份。`$ref` 支持任务输入、上下文、激活信息和前序结果；结果引用自动建立依赖。`branches` 根据原语结果字段选择互斥端口，未选路径会记为 `SKIPPED`。重复次数为有限编译期展开，范围 1..32；共享服务所有者须放在重复步骤组外。

## 阶段内的持续观察

`observed_tasks.yaml` 使用 `R2R.Example.VisitorState` 产生“在场→离开”的模拟状态，并通过阶段内的 `observe` 持续判断。每轮在访客在场时调用共享 VLM 模拟接待，访客离开时记录结束。模拟传感器重复发送“在场”样本时，观察器不会重复发出判断事件。

```yaml
- step_id: reception
  repeat: 2
  observe:
    - step_id: departure
      sources:
        visitor:
          signal: camera.state
          field: present
          max_age_ms: 1000
      rule:
        not: visitor
      stable_ms: 100
      timeout_ms: 30000
  steps:
    # 在此声明 camera 状态来源和业务步骤。
    # 业务步骤可通过 waits.start: departure.match 等待离开判断。
```

观察器在阶段进入后启动，发出 `state` 和本次变化对应的 `match/no_match/uncertain`。同一观察器可以先输出“未离开”，再输出“已离开”；这些连续事件不会排除相反分支。缺失或过期来源立即变为未知，明确结果经过 `stable_ms` 稳定窗口后输出。`emit_initial` 默认为 true；设为 false 会将启动快照作为基线，只通知后续变化。状态变化在会话报告中记录为 `OBSERVATION`，携带轮次、来源真值与激活身份。

阶段工作步骤收束后，框架先通知观察器退出，等待其退出后才放行下一轮。观察达到 `timeout_ms` 时输出未知并结束；关闭时将从未发出的判断端口标记为不可到达，相关等待路径记为 `SKIPPED`。源数据的有效期由观察器的 `sources.max_age_ms` 管理；观察结果 `state` 表示最近一次变化，下游需要持续时效判断时应直接引用原始状态来源。

`observe` 消费已有信号，不会主动轮询 VLM 或摄像头。新帧、新提示词推理和模型加载仍由原语或共享服务提供。观察结果可以驱动后续步骤；需要中断正在执行的动作时，可使用下文的 `interrupt` 和停止回执流程。

## 脚手架

```bash
r2r new primitive R2R.Perception.VLM --author demo --service \
  --summary "共享 VLM 判断" --dir primitives/python

r2r new task --id reception \
  --step vlm:R2R.Perception.VLM__demo \
  --param vlm:model_resource=vlm_weights \
  --call arrival:vlm --request arrival:prompt="门口是否有人？" \
  --call departure:vlm --request departure:prompt="访客是否离开？" \
  --wait departure:start=arrival.match --out-dir config
```

生成的原语保留模型推理的实现位置；任务使用同一份 `steps` 配置。需要复用逻辑时，可以通过 `--step gate:R2R.Control.SignalGate` 配合对象参数生成汇总节点，也可直接修改 YAML。

## 当前执行范围

任务内共享服务和汇总节点要求参与步骤运行在协调节点。服务由原有 Worker 池承载，存活期间占用一个原有 Worker；更换提示词不会触发重新初始化。默认同一服务串行推理，每个服务最多等待 64 个调用，调用的 `request_timeout_ms` 同时限制排队、READY 等待和结果等待，默认 30000 毫秒。

每个任务最多 128 个控制节点，调度器最多同时接纳 256 个活动控制节点。控制等待使用有界的本地等待执行单元，避免阻塞启动模型和传感器所需的原语线程池。当前服务对象不会跨不同 Worker 或不同 Task 自动共享。

调用超时后保留该服务的忙状态并请求单次取消，相关 Task 进入失败处理，不自动重拍或重放请求。`request.cancelled()` 是协作信号，物理设备停止仍需设备后端确认。当前统一 Task 路径还未接入独立 Workflow 原型的持久化设备授权及重启核对；跨任务共享和自动续跑也仍待接入。

## 验证

```bash
ctest --test-dir build -R 'task_control|resident_service_python|invocation|device_authority' --output-on-failure
```

测试包含真实 Daemon、原有 Python Worker 池、两个访客轮次、同一模型实例、按前序结果补问、动态饮品分支、NOT/OR 汇合、分支跳过与缺失绑定拒绝。中断测试覆盖重复轮次、取消后等待控制器确认、无回执时阻断、取消步骤依赖的跳过，以及取消共享请求后的模型复用。单元测试覆盖事实过期、未知否定、重置、稳定窗口、状态变化去重、阶段观察退出、重复事件、请求关联、激活隔离、旧回执拒绝、确认期限、迟到结果和脚手架生成。

## 阶段中断与停止确认

[`interrupted_tasks.yaml`](interrupted_tasks.yaml) 在接待动作执行期间持续观察访客状态。访客离开时，阶段停止派发后续动作，取消当前动作，等待控制器确认停止，再进入收尾分支。仍使用原有 Task 配置和 Worker；中断条件可以连接观察器、信号汇总原语或其他步骤的事件端口。

```yaml
- step_id: reception
  interrupt:
    when: departure.match
    timeout_ms: 2000
  observe:
    - step_id: departure
      sources:
        visitor: {signal: camera.state, field: present, max_age_ms: 2000}
      rule: {not: visitor}
      stable_ms: 30
  steps:
    - step_id: camera
      action: R2R.Example.VisitorState
      params: {hold_ms: 1500}
      stop_confirmation: return
    - step_id: move
      action: R2R.Example.InterruptibleAction
      waits: {start: camera.state}
    - step_id: serve
      action: R2R.Example.InterruptibleAction
      depends_on: move
- step_id: finish_interrupted
  action: R2R.Example.InterruptibleAction
  waits: {start: reception.interrupted}
```

`interrupt.when` 是当前 Task 内的 `step.port` 事件引用。阶段内部的短步骤名按轮次展开。中断只响应阶段入口之后的新事件，早于入口的事件和其他轮次的同名端口不会取消当前动作。多个中断原因可以先通过 `observe.rule` 或 SignalGate 汇总为一个事件。

| 情况 | 调度行为 | 阶段结果 |
| --- | --- | --- |
| 工作步骤正常完成 | 等待步骤终态及观察器退出 | `completed` |
| 中断时步骤尚未启动 | 记录 `SKIPPED`，阻止启动 | 参与中断收束 |
| 中断时步骤正在执行 | 设置协作取消标志，等待执行返回及停止回执 | 全部确认后发出 `interrupted` |
| 回执缺失、关联不符、执行仍未返回或 Worker 被强杀 | 等待至确认期限，记录未确认步骤并失败结束当前会话 | `UNKNOWN`，后续阶段保持阻塞 |

`completed` 和 `interrupted` 为互斥结果出口。选择该出口后，另一条分支按既有依赖规则跳过。阶段使用 `repeat` 时，中断作用于当前轮次；只有本轮停止确认完成，才允许下一轮启动。需要停止整个业务时，将后续动作连接到明确的阶段结果端口。框架不会重新执行被中断的动作。

原语默认要求停止回执。开发者按以下流程实现设备动作：在 `execute()` 中轮询 `r2r.is_cancelled()`，向实际控制器发送停止请求，等待控制器针对当前动作的停止确认，然后返回 `create_stopped_result()`。正常返回成功也应表示该动作确实执行完毕，不能在后台设备动作仍在运行时提前返回。

```python
def execute(self):
    action = self.controller.start(self.params['target'])
    while not action.finished():
        if r2r.is_cancelled():
            self.controller.stop(action.id)
            if self.controller.wait_stopped(action.id, timeout=1.5):
                return self.create_stopped_result(
                    evidence={'controller_action_id': action.id,
                              'controller_state': 'STOPPED'})
            return self.create_result(False, 'Controller stop not confirmed')
        time.sleep(0.01)
    return self.create_result(True)
```

`create_stopped_result()` 只负责生成回执，不会调用控制器。回执位于 `data.stop_receipt`，包含 `schema_version: r2r.stop.v1`、当前激活的 `activation_id` 和 `stopped: true`。调度器校验激活关联；取消信号、错误文本、超时、Worker 退出以及旧轮次的回执均不能替代当前动作的停止确认。完整模拟实现见 [`R2R_Example_InterruptibleAction.py`](primitives/R2R_Example_InterruptibleAction.py)。

纯计算和状态采集步骤可显式声明 `stop_confirmation: return`，表示执行返回即可确认本次工作结束。共享服务调用采用此选项时，仍须收到服务所有者返回的请求终态，不能只依据本地调用等待结束。涉及设备持续运动、后台线程或外部副作用的步骤应保持默认回执要求。

共享服务处理函数通过 `context.cancelled()` 接收单个请求的取消。在控制器确认停止后返回 `context.stopped(evidence={...})`。调度器等待同一服务实例、同一请求的终态；常驻模型所有者保持运行，后续请求继续使用同一实例。缺少有效停止回执的设备请求保持服务占用，不放行新请求。

```python
def handle(payload, context):
    # 启动动作并在执行期间检查 context.cancelled()
    if context.cancelled():
        controller.stop()
        if controller.wait_stopped():
            return context.stopped(evidence={'controller_state': 'STOPPED'})
        return {'error': 'stop unconfirmed'}
```

`interrupt.timeout_ms` 是从中断事件抵达起计算的确认预算，范围为 1..3600000 毫秒，默认 5000 毫秒。当前可中断阶段的成员不能配置独立的 `timeout_ms` 或分离执行的 operations 管道，以便执行返回与停止确认保持同一条监督路径。Worker 池的取消强杀期限仍会生效；被强杀时阶段结果保持未知。

阶段中断覆盖同一 Task、同一调度节点内的中断和结果分支。`UNKNOWN` 会阻断当前会话的后续动作；需要跨 Task 保留设备占用时，声明下文的 `devices`，接入持久化设备权威。真实设备控制器负责确认原动作的停止状态，框架按回执释放占用。

## 跨任务设备占用与重启核对

`requirements` 与 `devices` 分别表达执行位置选择和设备占用，两者独立。`robot.arm` 是 `devices` 列表中的项目级独占标识，点号只是名称的一部分，框架不会将它解析成 manifest 路径，也不会据此发现机械臂。相同物理设备必须使用同一个标识；不同字符串会被当作不同设备。

| 配置 | 含义 | 是否申请独占 |
| --- | --- | --- |
| `requirements.uuid`、`requirements.name` | 筛选执行节点 | 否 |
| `requirements` 中的设备属性或 profile 条件 | 匹配 manifest 路径、能力约束或 profile 参数 | 否 |
| `devices: [robot01.arm]` | 为本次动作申请项目约定的设备标识 | 是，需要停止回执 |

`requirements.device_id` 不是框架统一的设备锁字段。如果项目的 profile 声明了这个属性，它参与能力匹配；框架不会自动把它转换成 `devices`，也不会检查这两处名称是否代表同一硬件。选择、连接和控制实际硬件由原语适配器实现，设备授权需随动作传到控制器。当前独占设备与共享服务路径要求 Task 在同一协调 Daemon 上执行，`requirements` 无法将其转为跨 Daemon 设备操作。

普通步骤的两项声明可以同时存在：

```yaml
- step_id: move
  action: R2R.Example.InterruptibleAction
  requirements: {uuid: robot-node-01}
  devices: [robot01.arm]
  params: {duration_ms: 1000}
```

其中 UUID 需要替换为当前协调节点的真实 UUID。共享服务调用沿用所有者的执行位置，`requirements` 和 `target` 放在所有者步骤，`devices` 放在实际动作请求步骤。调用步骤单独指定 `requirements` 或 `target` 会被拒绝，避免配置被静默忽略。

步骤中的 `devices` 声明本次动作需要独占的设备。普通原语与共享服务请求使用同一声明，模型所有者继续负责加载模型。示例 [`device_tasks.yaml`](device_tasks.yaml) 在一个模型实例上执行开门和递送饮料，两次请求分别申请并释放机械臂。

```yaml
- step_id: move
  action: R2R.Example.InterruptibleAction
  devices: [robot.base, robot.arm]
  params: {duration_ms: 1000}
```

调度器一次申请该步骤的全部设备，成功后先提交持久化记录，再执行原语。设备已被占用时，本次步骤失败并报告 `DEVICE_BUSY`，原语不会启动。当前采用立即拒绝策略；依赖明确的顺序动作使用 `depends_on` 串联。设备 ID 必须是长度 1..128、以 ASCII 字母开头的标识，后续可使用字母、数字、`_ . : / -`，同一步骤最多声明 32 个不同设备。所有开发者应使用同一套设备命名，例如 `robot01.arm.left`，以便不同 Task 对同一物理设备申请相同的占用记录。

设备动作正常完成和被取消时都需要停止回执。正常完成使用 `create_device_result()`，取消后确认停止使用 `create_stopped_result()`；二者都会将当前授权放入 `data.stop_receipt.grants`。

```python
def execute(self):
    # 设备控制器应校验授权身份、代次和递增序号，拒绝过期命令。
    action = controller.start(self.params['target'], grants=self.device_grants)
    while not action.finished():
        if r2r.is_cancelled():
            controller.stop(action.id, grants=self.device_grants)
            if controller.wait_stopped(action.id):
                return self.create_stopped_result(
                    evidence={'controller_action_id': action.id})
            return self.create_result(False, 'Stop unconfirmed')
        time.sleep(0.01)
    return self.create_device_result(
        evidence={'controller_action_id': action.id, 'controller_state': 'STOPPED'})
```

共享服务处理函数读取 `context.device_grants`，在动作完成或取消且控制器确认停止后，返回 `context.stopped(evidence={...})`。请求身份、服务实例和授权均属于本次调用；不同提示词仍复用同一个模型实例。授权列表属于框架控制元数据，不放入提示词或模型加载参数。

每项授权包含 `device`、`activation_id`、`authority_id`、`generation` 和 `fence`。`authority_id` 标识持久化权威，`generation` 在每次 Daemon 启动时递增，`fence` 在每次设备申请时递增。控制器需将原动作 ID 与授权一同记录，并在执行端拒绝旧授权；框架提供授权并检查回执关联，实际硬件接口的校验由设备适配器实现。

| 事件 | 占用处理 |
| --- | --- |
| 动作确认停止，回执匹配当前动作及全部授权 | 释放本次步骤占用的全部设备 |
| 本次调用确认尚未提交到执行器 | 释放授权，记录未执行 |
| 缺少回执、授权不符、执行异常或 Worker 强杀 | 记录 `UNKNOWN` 并保留占用 |
| Task 被取消或失败结束 | 未确认动作保留占用，等待原执行器返回或之后核对 |
| Daemon 重启或异常退出后重启 | 未释放记录保持 `UNKNOWN`；不自动解锁或重放原动作 |

设备账本使用 SQLite WAL 和完整同步，路径为 Daemon 持久化状态文件名后加 `.devices.sqlite3`，不随工程重载或任务日志目录切换。部署时将该文件、同目录的 WAL 文件和持久化状态目录一起保存。显式设置 `R2R_STATE_FILE` 可指定节点的状态位置，同一设备权威应始终使用同一路径。账本还持有进程级独占锁，同一路径只允许一个 Daemon 担任权威；损坏或无法打开的账本会使 Daemon 启动失败。

查询与核对使用统一 CLI：

```bash
r2r device list
r2r device get sess_dyn_1234/move
r2r device query sess_dyn_1234/move
r2r device reconcile sess_dyn_1234/move @controller-receipt.json
```

`device list` 返回当前占用记录，`device get` 可查询已释放记录及原始授权。会话日志记录 `DEVICE_GRANTED`、`DEVICE_RELEASED`、`DEVICE_UNKNOWN` 和 `DEVICE_RECONCILED`，可与步骤事件一起复盘。迟到终态产生的设备事件带有 `result.late_terminal: true`。Daemon 命令为 `task_devices`、`query_task_device` 和 `reconcile_task_device`；启用本地鉴权时，查询原服务和核对命令需要有效 token。

核对前，运维工具或设备适配器应按原 `activation_id` 向控制器查询，得到该动作的停止确认及原始授权，再生成回执文件。`device reconcile` 校验该回执并释放占用，不恢复原 Task，也不重新发送设备动作。没有无条件释放或按超时解锁入口。

```json
{
  "schema_version": "r2r.stop.v1",
  "activation_id": "sess_dyn_1234/move",
  "stopped": true,
  "grants": [
    {
      "device": "robot.arm",
      "activation_id": "sess_dyn_1234/move",
      "authority_id": "0123456789abcdef0123456789abcdef",
      "generation": 2,
      "fence": 17
    }
  ],
  "evidence": {"controller_state": "STOPPED"}
}
```

其中授权必须逐项匹配 `device get` 返回的原始列表；示例数值仅用于说明格式。框架将回执作为受信任设备适配器提供的确认，不能通过填写 `stopped: true` 代替实际控制器查询。原执行器仍在运行时，核对入口会拒绝释放，避免它稍后继续向设备发送命令。共享服务请求等待超时后，框架保留原服务实例、请求及授权的关联，最多保留 256 个未收束的设备请求；达到上限时，新设备服务请求在提交前被拒绝。会话结束后仍接收该请求的终态：有效停止回执释放占用；终态缺少回执或授权不符时，占用继续保持 `UNKNOWN`，但 `in_flight` 变为 `false`，设备适配器可以查询实际控制器并提交正确回执核对，无需重启 Daemon。

`device query <activation_id>` 向原服务实例查询该请求已保存的终态，立即返回 `query_sent` 和当前账本快照。`query_sent: true` 表示查询已发出，回执到达后通过 `device get` 检查结果；处理函数仍在执行、实例已退出或历史已淘汰时，查询不会获得终态，也不会释放占用。迟到终态和查询结果都按原会话、服务、实例、请求及 operation ID 关联，同一请求的首个终态保持不变。查询只读取服务历史；实际控制器状态查询仍由适配器负责。

`device_tasks.yaml` 的 `late_device_stop_receipt` 模拟停止确认预算为 20ms、设备确认延迟为 1200ms 的场景。阶段先失败并保留占用，原处理函数随后返回停止回执并释放设备。原 Task 保持失败，后续业务步骤不会重新启动。Daemon 重启后只有持久化设备记录保留，内存中的原服务关联不恢复，此时使用控制器回执核对。

声明 `devices` 的步骤采用单次执行，不支持自动重试、竞速、循环、后台运行、独立执行超时或 operations 管道。可在可中断阶段中使用此声明，由 `interrupt.timeout_ms` 限制停止确认预算，结果未知时继续保留设备占用。设备所有者和调用者目前须位于同一个 Daemon 权威内；多 Daemon、独立 Workflow 原型和框架外的设备客户端尚未共享该账本，跨这些边界的排他性需由同一个设备网关和控制器实施。
