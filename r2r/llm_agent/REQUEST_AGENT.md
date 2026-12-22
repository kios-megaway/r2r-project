# 常驻任务的请求级 LLM 接口

2026-09-21。`RequestAgentLoop` 是可选 Python 接口，不替换原有限任务 `AgentLoop`，
也不改变原语的 `execute/while`。它只把自然语言需求转换为**已选定任务**的业务 payload，
提交一次，观察这一个 request 的结果。任务本身继续常驻。

## 应用怎么接

应用负责选择任务和模型客户端、认证、业务权限及需求格式。先启动一次任务：

```python
from flow_assets import prepare_plan, strict_json, read_file, verify_lock
from request_agent import RequestAgentLoop, RequestAgentConfig

# daemon 为已经连接的 DaemonClient；model_client 沿用现有模型客户端配置。
# 锁文件由运营/开发流程选择，不交给模型自行替换。
lock = strict_json(read_file("simple-flow.lock.json"))
task = await daemon.start_task(plan=prepare_plan(lock))
agent = RequestAgentLoop(
    RequestAgentConfig(model="your-goal-model"),
    task,
    model_client,
    goal_instructions="payload.target 是用户要求抓取的商品名称；不明确时不要提交",
    expected_flow_ref=verify_lock(lock),
)

# 应用在调用前保存 session_id 和 request_id。一次业务需求一个稳定 ID。
result = await agent.run("抓取一瓶水", request_id="order-001")
print(result.status, result.request_id, result.flow_ref)
record = result.to_record()  # 由应用按数据权限保存；不是自动训练样本

# 同一 task 可接收下一单，不再次加载动作资源。
next_result = await agent.run("抓取一盒牛奶", request_id="order-002")
```

不要求版本化时，也可以 `daemon.start_task("your-task")`，不提供 `expected_flow_ref`；
记录中的 `flow_ref` 为 null，不补造版本。如果提供了期望 revision，则提交前必须与
运行会话报告一致。内容锁只证明配置/接口一致，不代表审批通过。

只有一个模型工具：`submit_goal({"payload": {...}})`。业务字段按应用的
`goal_instructions` 约定，不要求统一订单格式。这里检查 JSON 对象、重复字段、非有限值
和 32 KiB 上限，不代替业务字段校验、权限判断、工作区/关节安全限制。
如需业务审批，应在应用入口完成，不能只依赖模型遵守提示。

## 返回语义

| status | 含义 | 默认行为 |
|---|---|---|
| `NOT_SUBMITTED` | READY/版本检查失败、模型超时/未调用工具/参数格式错误 | 不提交，不重试 |
| `REJECTED` | 服务明确拒绝接纳，例如 BUSY 或 RECOVERY_REQUIRED | 不算动作执行失败，不重试 |
| `COMPLETED` / `FAILED` / `CANCELLED` | 本次 request 的实际终态 | 返回结果；不等 session 退出 |
| `UNKNOWN` | 提交响应丢失、查询失败、观察超时、结果已不可查询，或服务返回 UNKNOWN | 保留 ID，不推断失败，不自动重发 |

一次 `run` 最多一次模型生成、一次 submit。模型返回多个 tool call 时整次拒绝，
不挑一个执行；不向模型开放内部 Stream、channel、TaskService 或计划修改工具。
失败不自动重规划，取消也不由本接口解释成物理急停。

## 断线后只查询

```python
# daemon 可以是重连后的客户端；不再 start_task，不再次 run 相同业务需求。
agent = RequestAgentLoop(
    RequestAgentConfig(model="your-goal-model"),
    daemon.task(saved_session_id),
    model_client,
    goal_instructions="payload.target 是目标商品名称",
    expected_flow_ref=saved_flow_ref,
)
result = await agent.observe(request_id=saved_request_id)
```

`observe` 不调用模型，不提交目标。NOT_FOUND、进程重启或关闭会话不能证明动作没发生，
需人工核实。调用方取消协程时会传播 `CancelledError`，不会取消机器人、换 ID 重发；
因此应在调用前持久化 ID。同步模型客户端的线程超时不强制终止网络请求，但返回后也
不会再派发该模型结果。

## 记录与范围

- `r2r.goal-run.v1` 独立诊断格式，`auto_reward: null`、`diagnostic_only`；不写旧 transcript.v2，
  不把动作成功自动算作训练正样本。
- Episode 只附加匹配 session / coordinator / request 的记录，带真实会话 Flow 引用。
- 审计缺失写入 diagnostics，不把已观察到的动作成功改成失败；也不靠部分审计把 UNKNOWN 改成成功。
- `messages` 会含用户输入和业务 payload。应用决定保留、脱敏与访问权限，本接口不自动落盘。
- 不包含真实模型效果验证、任务自动选择、Studio 在线界面、审批发布、跨设备恢复或训练闭环。

## 测试

```bash
python3 -m unittest discover -s llm_agent/tests -v
python3 llm_agent/tests/e2e/run_simple_goals.py --lock-flows --request-agent \
  --report-dir /absolute/new/request-agent-report
```

E2E 使用真实 daemon、Worker、Stream、SDK、IPC；LLM tool call、相机、VLA 与 VLM 为明确模拟。
