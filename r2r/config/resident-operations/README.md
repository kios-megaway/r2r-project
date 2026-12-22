# 常驻原语：资源 READY + 每次操作结果驱动后续

日期：2026-09-15。
本增量提供可复用的 Python 操作生命周期层及常驻请求/结果桥。
**不修改旧 DAG 的 step 成功定义，不自动把所有 background 步骤变成循环，也不复用前置仓 foreach 协议。**

## 推荐入口：简洁操作任务

应用现在可直接 `start_task()` → `wait_ready()` → `submit_goal()` → `wait()`，不用编写需求入口原语或控制 Stream。
task 写 `operations.steps` 即可，框架自动建立内部协调器/channel，默认业务审计。
原语使用 `self.operation_endpoint()` 保留 execute/while；无需手动传 channel。
详见 [SIMPLE_TASKS.md](SIMPLE_TASKS.md) 与 [simple-tasks.yaml](simple-tasks.yaml)。
以下显式 OperationPipeline 配置继续兼容，定位为高级接入。

## 两层生命周期

```text
原语实例：INITIALIZING → READY → BUSY → READY → BUSY → ... → STOPPED
单次操作：请求 → OPERATION_STARTED → OPERATION_COMPLETED / OPERATION_FAILED / OPERATION_CANCELLED
逻辑步骤：操作成功 → 若有 Milestone 则执行校验 → PASS → STEP_COMPLETED → 下一原语
```

- READY 只能在 initialize 真正完成后发出，不依赖 Worker START 或 background 的启动信号。
- execute() 仍然常驻，循环等待操作请求，不在两次操作之间退出/重新加载资源。
- 动作发出 OPERATION_COMPLETED 是动作完成标志；若配有校验，则先触发校验，不直接触发下游。
- OPERATION_FAILED 终止当前链，不触发成功路径或视觉检查；校验 FAIL/UNCERTAIN/错误不放行。
- 最终请求COMPLETED与daemon session COMPLETED是两回事，一个常驻session可完成多个请求。

## 原语开发：保留自己的 execute()/while 循环

使用 `r2r.operations.OperationEndpoint`：初始化后 `ready()`，循环中 `next_request()`，
本次动作结束后 `complete()` 或 `fail()`。不需要改成 operate 回调。
手动接口与下方 OperationService 共用同一协议实现；相机/关节等连续数据生产者无需改造。

详细 API、取消边界与完整示例见 [MANUAL_LOOP.md](MANUAL_LOOP.md)。

## 原语开发：可选回调封装（加载一次，处理多次）

`r2r.operations.OperationService` 封装原计划中的 while/wait 循环。资源对象由initialize
返回，框架保留并传给每次operation回调。下面是API示意，实际驱动/模型由应用实现：

```python
from r2r.operations import OperationService

def execute(self):
    def initialize():
        # 加载模型/设备、检查资源；失败必须raise，不得伪报READY。
        return load_resources()

    def operate(resources, request):
        result = execute_one_action(resources, request["payload"])
        # 这个return仅结束一次operation，框架随即发出关联成功/失败事件；不是退出原语。
        return {"success": result.ok, "data": result.data, "message": result.message}

    OperationService(
        self, self.params["channel"], initialize, operate,
        cleanup=lambda resources: resources.close(),
    ).run()
    return self.create_result(False, "resident instance stopped")
```

每次请求带session_id、service_id（task step ID）、instance_id（资源实例epoch）、
request_id、operation_id、payload。payload可以是任意有界JSON，不规定商品/航点字段。
请求/结果ID由操作层负责关联，业务原语只解释自己的payload。

资源初始化和操作回调必须协作处理task取消；不能把Python函数返回或操作层CANCELLED
当成电机已经物理停止。初始化部分成功后抛异常的资源清理由initialize自身负责。

## 常驻操作序列的连接

新增 `R2R.Core.OperationPipeline` 原语负责：

- 订阅各操作原语的READY和结果信号，等待所有参与者真实资源就绪。
- 从 `inputs.requests` Stream 收取 `{request_id, payload}`。
- 按简单线性序列触发每次操作，可选在动作和下游之间插入常驻Milestone验证服务。
- 从 `outputs.results` Stream 发布操作、逻辑步骤和整次请求的状态。

配置片段（不是旧step.milestone语法）：

```yaml
- step_id: coordinator
  action: R2R.Core.OperationPipeline
  background: true
  params:
    channel: demo
    ready_timeout_ms: 30000
    operation_timeout_ms: 30000
    steps:
      - step_id: pick
        milestone: verify
      - step_id: pack
  inputs:
    requests: operation_requests
  outputs:
    results: operation_results
```

`pick/verify/pack` 是同一task里的常驻step；它们接入 OperationEndpoint 或 OperationService，且 channel 相同。
这里milestone值是验证服务step ID，不是自动展开的原DAG milestone对象。
`R2R.VLM.ResidentMilestone` 提供现成视觉验证服务，inputs.image绑定已有相机Stream，
params.milestone填写既有criteria/observation/evaluator配置，API/key沿用全局配置。

```text
相机（常驻，显式输出frames） ─── Stream ──→ verify（常驻）
请求源 ── requests Stream ──→ coordinator
                              │ 等待 pick/verify/pack READY
                              ├─ 请求pick
                              │     └─ OPERATION_COMPLETED
                              ├─ 请求verify（含同一request及action_result）
                              │     └─ OPERATION_COMPLETED + verdict=PASS
                              └─ 请求pack → 请求COMPLETED
```

校验本身成功执行但判定FAIL时，验证服务报告OPERATION_COMPLETED + verdict=FAIL；
协调器据此终止请求，而不是把视觉FAIL混成模型HTTP故障。action_result只是上下文，不是
视觉正确性的证明；模型请求明确把业务输入和结果视为不可信内容，不允许覆盖criteria。

原操作在当前步骤返回的数据用于该步骤Milestone；后续动作当前收到的是同一原始payload，
不是隐式merge上一动作的data。若需传递大量传感数据仍使用已有Stream，不在控制事件里塞图片。

## 就绪与失败行为

- 服务READY以短心跳重复发布，支持协调器稍晚订阅；协调器3秒没有收到就绪心跳时不接新请求。
- 操作在执行时可不发READY，协调器用operation_timeout判断，不把正在工作的服务误判未初始化。
- 一条链一次处理一个请求，新请求忙时拒绝；不是无限排队。
- 同request_id/同payload的客户端重发不会重复执行；同ID不同payload拒绝。
- 同operation_id的网络重复命令返回缓存结果，不重复进入动作回调。缓存不会自动淘汰以避免重放；
  当前每实例/协调器历史上限256条，达到上限需排空后显式重启，尚无持久化长期去重存储。
- 错session、错实例、错request/operation的结果不推进流程；实例epoch改变停止自动推进。
- 动作失败、Milestone非PASS、超时或取消后，协调器进入RECOVERY_REQUIRED，保留资源但不接受新动作。
  第一版没有“自动恢复/继续”按钮；需人工确认实物并显式取消旧task、重新启动。
- 超时是UNKNOWN，不假装动作没执行；迟到PASS不会放行。没有自动命令重传或物理exactly-once承诺。
- 外部显式task取消会停止服务；Python层pipeline.cancel只阻止后续，**不等于远端动作停止**。

请求/结果通道为既有session范围pubsub/Stream，不改其可靠性基础，丢包可能导致UNKNOWN。
控制信号使用独立operations命名空间，不复用只适合一次性依赖的DAG成功信号。

## 证据与现有限制

`R2R_OPERATION_AUDIT_DIR` 必须配置为绝对目录。协调器将每次操作状态写入
`<dir>/<session_id>/<coordinator-step>.jsonl`，结果同时发到results Stream。
资源READY、操作完成、Milestone顺序以及请求终态均可追溯。
常驻验证服务在初始化时读取并固定全局profile，检查证据目录可写；修改API配置后需要
显式重启该实例，旧的有限step校验仍保持每次加载profile的行为。视觉证据仍保存在全局
Milestone artifact_dir，报告附request_id/verification operation_id/原始请求与动作结果，以及原动作的operation_id/instance_id。
操作日志可能包含业务结果，生产环境需配置访问和保留策略，不应把凭据作为payload发送。

**操作事件目前不自动合并进TaskJournal的step/session计数，也未接入LLM训练数据导出。**
不要把驻留actor的RUNNING当成操作未完成，也不要把测试driver的session成功当成业务请求均成功。

这是可选择使用的新模式：

- 旧有限DAG/foreach/step.milestone不变，现有编译器仍拒绝直接background+step.milestone组合。
- 新模式通过 OperationEndpoint（显式循环）或 OperationService（回调封装）与 OperationPipeline 接入，不自动改写用户原有 while。
- 配置在coordinator.params中；参与者缺失/未实现OperationService在运行时READY截止时间发现，
  尚无task编译层对该params子结构的跨步骤静态检查。
- 当前线性链、单一协调器、同session控制范围；没有分支、请求队列、跨任务设备租约或崩溃恢复。
- READY表示本地资源初始化成功，不保证未来硬件/远端VLM一直可用；远端服务错误仍按操作错误处理。
- 初版每个常驻actor及协调器占用Worker，样例相机+pick+verify+pack+coordinator+客户端共需6个。

## 复现

从r2r目录：

```bash
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 llm_agent/tests/e2e/run_resident_operations.py \
  --report-dir ../test_reports/2026-09-15_resident-operations/new-run
```

沿用已有Python 3.10 build-e2e，驱动依赖websockets和PyYAML（见config/fulfillment/requirements.txt）。脚本创建独立端口、配置、状态、
审计目录与进程组。测试动作是替身：模拟加载耗时，验证同PID/epoch资源复用，不接机器人。
视觉用真实HTTP请求与Stream图像，模型响应是确定性替身，不进行真实视觉准确率评测。

- tasks.yaml：有限测试driver直接使用OperationPipeline API。
- pipeline-tasks.yaml：真实常驻R2R.Core.OperationPipeline与请求/结果Stream客户端。
- manifest.yaml：两个测试配置所需能力。

测试客户端最后返回以便收尾整个测试session；真实应用可使用常驻WebSocket/其他请求源，
并由外部显式停止task。现有FC.Goal.WebSocket单目标/批次协议未自动迁移到这一通用请求入口。

## 结果事件对订阅者的语义

所有已关联的操作结果都发布到 `<session>/operations/<channel>/events`，协调器不是唯一
消费者。`OPERATION_COMPLETED`、`OPERATION_FAILED`、`OPERATION_CANCELLED` 和 `REJECTED`
是操作层终态事件；订阅者可按 `request_id`/`operation_id` 处理成功、失败或人工介入。

协调器另外发布请求层结果：`COMPLETED`、`FAILED`、`CANCELLED`、`UNKNOWN`、`REJECTED`，
以及步骤层 `STEP_COMPLETED`、`STEP_FAILED`、`STEP_CANCELLED`、`STEP_UNKNOWN`。后两层
表示协调器对操作链的判断，不会覆盖原始操作结果。

重复操作结果仍然会被重新发布，但带 `disposition: duplicate`、`duplicate: true`，不再
执行动作回调。迟到的已知结果仍可被审计/订阅；若对应请求已超时或取消，带
`disposition: late`、`late: true`，不重新触发下一步。矛盾的同 operation_id 结果带
`disposition: conflict`，不改变第一次结果。未关联、错 session、错实例的消息不发布，
以免无关任务伪造推进。

`READY`/`RESOURCE_*` 不是操作终态；`INITIALIZING`/`FAULT` 是资源生命周期事件。
`UNKNOWN` 是观察者无法确认结果，不是物理设备停止证明。失败处理原语可以订阅同一事件
流，决定记录、报警或进入人工恢复；它不应仅依赖协调器是否继续。

## 可选业务记录（2026-09-17，P0 本机实现）

`R2R.Core.OperationPipeline.params.record_business: true` 可启用本机顺序审计、
`session_report` 可选 business 查询与离线 Episode 导出。完整模拟配置见 `business-tasks.yaml`。

参与者需明确声明 `operation_protocol: r2r.operation.v1`，运行时 READY 也会核对协议；旧未开启链保持兼容。
结果不会合并进 TaskJournal 的 step/session 完成计数，而是独立业务视图，仍未自动加入训练正样本。
没有联网写 journal、自动重试、崩溃续跑或跨节点完整性承诺。
详细使用与边界见 [BUSINESS_RECORDS.md](../../llm_agent/BUSINESS_RECORDS.md)。
