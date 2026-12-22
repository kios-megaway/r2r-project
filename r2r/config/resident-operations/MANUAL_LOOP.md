# 保留 execute() 中的 while：OperationEndpoint

2026-09-17。已实现的 Python Worker API。适用于等待请求、反复执行动作的常驻原语。
相机采集/关节状态发布等持续生产 Stream 的原语无需转换成操作服务。

## 推荐简写（后续补齐）

使用自动 operations 任务时，可以直接 `with self.operation_endpoint() as ops:`，
不再导入类或手工传 channel；下文显式 Endpoint 写法继续兼容。
需求入口与控制线也由运行时管理，见 [SIMPLE_TASKS.md](SIMPLE_TASKS.md)。

## 1. 两种写法，同一协议

| 写法 | 开发者维护 | 框架维护 |
|---|---|---|
| `OperationEndpoint` | execute 内的初始化、while、动作、异常分类和资源清理 | 订阅、READY 心跳、请求校验、操作身份、结果缓存与发布 |
| `OperationService` | initialize / execute / cleanup 回调 | 复用 OperationEndpoint，再提供一个便利循环 |

R2R 启动入口始终是 `execute()`。不新增强制 `operate()` 方法，也不要求旧原语改用回调。
`OperationEndpoint` 不新开后台线程、不执行用户动作；接收线程只写入有界队列。

## 2. 接入骨架

下面是放进实际原语类的示意；`load_resources`、`run_one_action`、`close_resources` 由驱动实现。
可执行的纯模拟版本见 [R2R_Test_ManualResidentAction.py](../../primitives/python/R2R_Test_ManualResidentAction.py)。

```python
import copy
import r2r
from r2r.operations import OperationEndpoint

# 原语 spec 还需声明：
# "operation_protocol": "r2r.operation.v1"
# args 中声明 channel；其他输入输出保持原有定义。

def execute(self):
    resources = None
    try:
        with OperationEndpoint(self, self.params["channel"]) as ops:
            resources = load_resources()  # 不要在 while 中重复加载
            ops.ready()                  # 初始化真正完成后才能发 READY

            while not r2r.is_cancelled():
                request = ops.next_request(timeout_ms=100)
                if request is None:
                    continue
                if r2r.is_cancelled():
                    # 此时 complete/fail 自动发 OPERATION_CANCELLED。
                    ops.fail(request, message="cancelled before action")
                    break

                # 如果业务代码会修改目标，复制 payload；不要改 request 的关联字段。
                goal = copy.deepcopy(request["payload"])
                outcome = run_one_action(resources, goal)

                # 动作/控制反馈完成后，明确报告本次结果，而非等待 execute() 返回。
                ops.complete(
                    request,
                    success=outcome.ok,
                    data=outcome.data,
                    message=outcome.message,
                )
    finally:
        if resources is not None:
            close_resources(resources)

    return self.create_result(False, "resident service stopped")
```

`with` 进入时只订阅并发送 INITIALIZING，不替你断言设备就绪。退出时解除订阅。
部分初始化失败的资源要由 `load_resources()` 自己回收；已返回的资源由上述 finally 清理。
**不要直接把 `ops` 当作设备上下文管理器，它只拥有消息接口，不拥有相机、模型或机械臂。**

若现有代码不方便用 `with`，可显式 `ops.start()` / `try ... finally: ops.close()`。
异常导致资源失效时可先 `ops.fault("device unavailable")`，但日志里不要放凭据或原始异常全文。

## 3. 方法契约

| 方法 | 含义与约束 |
|---|---|
| `start()` / `with ...` | 创建一次服务实例订阅、报告 INITIALIZING；实例不能重复 start/复活 |
| `ready()` | 声明资源已初始化并可接单；带 `operation_protocol`；不能在 BUSY/FAULT 状态调用 |
| `next_request(timeout_ms=100)` | 返回一个新的合法请求；超时、取消或处理了重复/无效消息时返回 None |
| `complete(request, success=True, data=..., message="")` | 关联本次结果；success 必须为 bool；成功/失败按现有协议发布 |
| `fail(request, message="operation failed", data=...)` | `complete(..., success=False)` 的简写 |
| `fault(message=...)` | 资源级不可用，不是业务失败；停止本实例继续接单，协调器进入保守处理 |
| `close()` | 幂等退订、释放消息队列；不关闭业务资源，不伪造操作成功/设备停止 |

- `request` 是带 session、service、instance、request、operation ID 和 payload 的 JSON。
- `data` 可省略（默认空对象）；显式传 `None` 保留为 JSON null，与旧回调结果一致。
- 同一实例一次只允许一个在途动作；未 complete/fail 就再次 next_request 会报错。
- next_request 的 timeout 是本地取请求等待时间，范围 0..30000ms；不是动作执行期限。
- 空闲 next_request 每隔约 250ms 发 READY 心跳；timeout 较长也分段等待。
  自定义循环在空闲时长时间阻塞，就需要缩短工作片段/继续调用 next_request 或 ready；
  没有后台线程替任意应用循环维持心跳。协调器目前 3 秒未见 READY 不接新请求。
- BUSY 不发 READY。动作期限仍由协调器 `operation_timeout_ms` 控制；不会强行打断 Python/电机。
- 方法由 execute 所在的单一线程调用；只有 receive 是内部传输回调。
  不要在不同线程同时调用 next_request/complete/close，也不要在自己的代码里手工调用 receive。

## 4. 重复、失败与取消

- 同 operation ID + 相同请求重传：框架发布已缓存结果，next_request 不把它当作新动作返回。
- 同 ID + 不同 payload/request 身份：不执行、不覆盖历史；与旧 OperationService 保持保守语义。
- complete 使用原始请求身份；修改后的请求/另一个 operation 的结果会被拒绝。
- 重复 complete 相同结果可重发；冲突结果拒绝。不能用第二次 complete 更改已经确定的结果。
- 缓存先写入再发布；发布失败可能已经送达，因此实例转 FAULT，不能继续执行/盲目重发新动作。
- 明确的业务失败可以 `ops.fail()`；当前协调器仍会停止该请求的成功路径并要求恢复处理。
- 不能确认动作效果的异常不要简单包装成“未执行失败”。异常离开 with 时发布 FAULT，
  未完操作交由协调器报告 UNKNOWN；即使开发者捕获异常后静默退出，close 也不会伪造完成。
- task 取消期间 complete/fail 会发 OPERATION_CANCELLED，但这只说明操作层结束语义，
  **不证明远端电机已经停下**。动作代码必须配合取消并执行驱动所需的停止/状态确认。
- close 时仍有未报告的操作，只发资源 FAULT，不自动发成功或取消终态。

单实例队列 1 条、结果历史 256 条，容量满后拒绝新操作；没有持久化队列、自动重试或 physical exactly-once。
实例 epoch、session 和 channel 仍然隔离；重启不自动恢复旧物理动作。

## 5. 与 task / Milestone / 业务记录的连接

task 的配置不因开发者选择手写 while 而变化：

```yaml
- step_id: pick
  action: R2R.Test.ManualResidentAction
  background: true
  params:
    channel: demo
    evidence_dir: /tmp/r2r-manual-action

# coordinator 的 params.steps 仍引用 pick，而非原语类名：
# steps:
#   - step_id: pick
#     milestone: verify
#   - pack
```

完整模拟任务：[manual-business-tasks.yaml](manual-business-tasks.yaml)，使用同目录 manifest.yaml。
它与回调样例共用现有协调器、`R2R.VLM.ResidentMilestone`、相机 Stream 和结果通道。
开启 `record_business: true` 的新检查只要求协议兼容，不要求一定使用 OperationService 类。

真实 VLA 需要在本次控制执行/反馈完成后再 complete；相机与关节状态仍从已有 Stream 读取。
本示例不引入 Blob、不替换用户 while、不增加新的 task YAML 语法。

## 6. 验证入口

```bash
# 从 r2r 子仓执行
python3 -m unittest discover -s llm_agent/tests -v
# 需安装已有 E2E 依赖；报告目录必须不存在
python3 llm_agent/tests/e2e/run_resident_operations.py \
  --manual-actions --record-business --report-dir /absolute/new/manual-report
python3 llm_agent/tests/e2e/run_operation_results.py \
  --manual-actions --report-dir /absolute/new/manual-result-report
```

动作与模型为替身，通信链路使用真实 daemon/Worker/Stream。不是实机抓取或物理停止验收。
