# 简洁操作任务：直接提交目标，不编写控制入口原语

2026-09-17。已实现，默认使用本机运行时。**推荐应用接入方式**；原 OperationPipeline/Stream 配置继续作为高级接口兼容。

## 应用方只写三步

复用已有 `llm_agent/daemon_client.py` 的客户端（从该目录运行，或将其加入应用模块路径）：

```python
# client 为已连接、带 daemon 本地访问凭据的 DaemonClient
# simple_pick_pack 已由节点 tasks.config_path 加载

task = await client.start_task("simple_pick_pack")
await task.wait_ready()

request = await task.submit_goal({
    "target": "一瓶矿泉水",
    "destination": "packing_station",
})
result = await request.wait()
print(result["status"])
```

框架生成 request ID、信封、内部协调器、channel 和结果关联。应用不需要创建入口原语、
写 `operation_requests` Stream、监听操作事件或推断 Milestone 何时完成。
下一单继续 `task.submit_goal(...)`，不用重启 task、重载模型。

上面的业务字段由原语解释，框架不要求商品/航点的固定格式；payload 可为任意 JSON，首版上限 32 KiB。
示例 `simple_pick_pack` 的原语为模拟替身，不是可直接驱动机器人的生产任务。
真实业务原语也必须实现目标解释和设备安全控制，不会因调用此接口而自动具备抓取能力。

也可以 `await client.start_task(plan=plan_dict)`，用于 UI/工具动态启动；不能同时传 task_name 和 plan。
`start_task` 返回 session handle，只表示编译/派发成功，资源还可能初始化中；`wait_ready()` 才等待操作服务就绪。

## 任务作者：写真实数据连接与操作顺序

```yaml
tasks:
  - id: my_pick_pack
    type: graph
    operations:
      steps:
        - step_id: pick
          milestone: verify
        - pack
    steps:
      - step_id: camera
        action: My.Camera
        background: true
        outputs:
          frames: head_frames
      - step_id: pick
        action: My.Pick
        inputs:
          image: head_frames
      - step_id: verify
        action: R2R.VLM.ResidentMilestone
        inputs:
          image: head_frames
        params:
          milestone:
            criteria:
              - id: held
                description: 指定商品已正确抓取，无法确认时不通过
      - step_id: pack
        action: My.Pack
```

My.* 是接口示意，需替换为已注册且兼容的真实原语。完整可运行模拟配置在 [simple-tasks.yaml](simple-tasks.yaml)。

- `operations.steps` 使用 task 的 step ID。对应步骤自动成为常驻服务，无须重复写 background/channel。
- 相机、关节状态等非操作参与者仍显式 `background: true`，其真实输入输出继续配置。
- `milestone: verify` 是本次操作成功后的验证服务引用；FAIL/UNCERTAIN/错误不放行下一操作。
- 不写 `R2R.Core.OperationPipeline`，不写入口客户端原语，不写 requests/results 控制流。
- 可选 `operations.ready_timeout_ms`、`operations.operation_timeout_ms`，默认各 30000ms，范围 1..300000ms。
  前者是初次资源就绪期限，后者是**单次动作/校验**期限，不是整单期限。
- 自动模式拒绝混合 DAG waits、嵌套 step.milestone、手工 channel、共享同一 actor、有限叶子、
  foreach/loop/race/role/reinject/步骤 retry 或 re_auction。高级模式仍按既有路径使用，不偷偷改写其语义。
- 用户 manifest 只登记业务原语；内部 `R2R.Core.TaskService` 随 Worker 运行时提供，由编译器本机安排。
  内部服务占一个 Worker，部署仍要为相机/动作/校验及该服务预留足够池容量。

## 原语作者：保留 execute/while，不处理目标入口协议

```python
# 放入自己的 R2RPrimitiveBase 子类。load/perform/close 是设备实现，不是新增框架函数。
# spec 中声明 "operation_protocol": "r2r.operation.v1"

def execute(self):
    resources = None
    try:
        with self.operation_endpoint() as ops:
            resources = load_resources()
            ops.ready()
            while not r2r.is_cancelled():
                request = ops.next_request()
                if request is None:
                    continue
                if r2r.is_cancelled():
                    ops.fail(request, message="cancelled before action")
                    break
                result = perform_action(resources, request["payload"])
                ops.complete(request, success=result.ok, data=result.data)
    finally:
        if resources is not None:
            close_resources(resources)
    return self.create_result(False, "resident service stopped")
```

不需要导入 Endpoint 类或声明/填写 channel 业务参数；控制绑定由 task 自动注入。
原有 `OperationEndpoint(self, channel)` 和 OperationService 回调写法仍可用。
`request` 的关联字段不要修改，业务只解释 payload；数据帧/轨迹仍走原 Stream，不塞入控制消息。
initialize 的真正就绪、动作完成、协作式取消和资源清理仍由设备代码明确报告，框架无法从任意 while 自动猜测。
相机/关节状态等连续生产者不需要改成请求式操作。

## 自动记录与 Milestone 全局配置

自动任务默认记录操作审计，无需在 task 写 record_business 或 evidence 路径。
目录优先级：

1. 运行 daemon 环境的 `R2R_OPERATION_AUDIT_DIR`（显式配置必须为绝对路径）；
2. `$XDG_STATE_HOME/r2r/operation-audit`；
3. `$HOME/.local/state/r2r/operation-audit`。

这是管理员级配置，不是每个原语作者的工作。Milestone 的模型/API 配置继续用现有全局配置。
新的自动任务没有改变 VLM API Key、相机输出或证据格式。
可以用 `client.business_report(task.session_id, "r2r_task_service")` 做高级复盘，但正常提交/等待不需要它。

## 重连、重发、忙与未知结果

常规使用由 SDK 生成身份；接入已有订单号时可显式指定：

```python
request = await task.submit_goal(payload, request_id="order_001")
# 重连到现有任务，不要再次 start_task
same_task = client.task(saved_session_id)
result = await same_task.result("order_001")
```

- 一次一个请求，忙时拒绝新请求，暂不排队；同 ID 同内容重发复用当前操作/缓存结果。
- 同 ID 不同内容拒绝。提交异常不自动换 ID 重做。
- `GoalRejected` 表示明确拒绝；`GoalSubmissionUnknown` 表示接纳/应答不确定，异常带 `.request`，
  可查询它或由用户显式重发**同一个 handle**。SDK 不自动重试物理动作。
- 要在网络操作前持有 ID，可 `request = task.goal(payload)` 再 `await request.submit()`，
  适合需要保存请求身份或会取消提交协程的应用。
- start 响应丢失时 `TaskStartUnknown.context_id` 可用于查询 list_sessions 发现原 session；
  不能自动重复 start，避免多套资源实例。不能由 task_name 推断某个旧 session 就是本次启动。
- `request.wait()` 超时只停止客户端观察，不取消动作、不重新派发。
- 请求终态是 COMPLETED/FAILED/CANCELLED/UNKNOWN；任务 session 仍可保持 RUNNING。
- 操作失败、验证非 PASS、资源故障后进入 RECOVERY_REQUIRED，不自动恢复接单。
- NOT_FOUND、已关闭 session 或进程重启不能证明动作未发生；没有持久化控制去重/物理 exactly-once。
- 当前**没有 task.cancel/request.cancel 的假封装**；既有全局 cancel 不是精细取消，不应在共享生产 daemon 随意调用。

## 网页/非 Python 客户端

沿用现有 daemon WebSocket 协议，请求外层仍是 `{command, params, request_id}`。
新命令 `start_task`、`submit_goal`、`goal_status` 都受 daemon local_auth 保护，包括结果查询。
认证使用既有 params.__token；不要把 token 写进 task 或业务 payload。

`submit_goal` params 是 session_id、业务 request_id、payload；外层 RPC request_id 与业务 ID 不同。
网页不需要直接连内部 socket/pubsub。内部采用仅当前 OS 用户可访问的本机 UNIX socket，
不是公开新端口，也不接受客户端传文件路径或 topic。

## 当前边界

- 首版本机自动任务，一个 in-session 协调器、一条线性操作序列，不是新调度器或跨设备事务系统。
- 自动 operations 已支持 Flow 内容锁：作者配置、公开默认值、内部 TaskService 契约和确定性展开摘要一起校验。
  使用 `simple-flow.yaml` 描述入口；见 [FLOW_ASSETS.md](../../llm_agent/FLOW_ASSETS.md)。旧锁版本保持兼容。
- Studio 已可导入简洁示例并展示 pick→verify→pack 及真实数据线，不显示内部控制块；
  当前该模式画布只读，通过 YAML 改 operations；已接通可选 Studio Bridge 的在线启动/提交需求/结果与证据回看，
  启动方法见 [Studio RUNTIME.md](../../studio/RUNTIME.md)。
- 不代表真实 VLA/机械臂/停止安全验收。接口降低通信接入负担，不代替物理控制实现。

### 关于 LLM Sidecar

新增可选 `RequestAgentLoop`：应用选择已运行任务，LLM 只提交业务 payload，观察单次 request，
不等常驻 session 退出、不自动重试。接入与重连示例见 [REQUEST_AGENT.md](../../llm_agent/REQUEST_AGENT.md)。
旧有限任务 `AgentLoop` 保持原行为；内部 TaskService 不作为业务原语推荐给模型。


## CLI 脚手架（2026-09-20 已同步）

```bash
r2r new primitive R2R.Motion.Pick --operation --dir primitives/python
r2r new task --operations --id pick_task --step pick:R2R.Motion.Pick --out-dir config
```

原语模板保留 execute/while，自动使用 self.operation_endpoint()，没有 channel/入口原语配置。
默认 TODO 动作报告失败，不产生虚假成功；仍需作者补初始化、动作、取消和资源清理。
相机/关节等连续生产者继续使用 --resident，一次性原语不加模式选项。
edit primitive 仅改 spec，执行模式锁定并保留 operation_protocol；不要靠改声明迁移循环实现。
