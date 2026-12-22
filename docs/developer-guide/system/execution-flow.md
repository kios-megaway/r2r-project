# 协作全流程：一个任务的一生

按任务提交、调度和执行的顺序，可以对照 `daemon.log` 追踪各部件在哪一步接手。下文先跟踪单节点过程，再说明步骤被派发到远端节点时增加的环节。
与**日志特征**（对照 daemon.log 排查）。分单节点、跨节点两条路径。

> 前置：部件职责见 [components.md](components.md)；命令/协议见 [interfaces.md](interfaces.md)。

---

## 单节点路径

```
CLI ─(Unix socket)─▶ DaemonServer ─▶ TaskScheduler ─▶ CollaborationManager(STSA)
                                                    └▶ PythonProcessPool ─▶ Worker ─▶ 原语
```

### 时序

**① 提交** — CLI 经 Unix socket 发命令帧（大端 4 字节长度 + JSON）：
```json
{"command":"execute_task","params":{"task_name":"my_task","params":{}}}
```
- 部件：DaemonServer 收帧、解析成 `CommandType::EXECUTE_TASK`。

**② 建会话** — DaemonServer 把任务交给 TaskScheduler，开一个会话。
- 日志：`SESSION START: sess_xxxx | Task: my_task`

**③ 编译 DAG** — TaskScheduler `compile_dag`：把步骤展开成执行单元、解析步骤
依赖（`waits` / `background`）、按 `inputs`/`outputs` 建数据隧道（`__tunnels`；
端口 `method: rpc` 则跳过、走 blob 依赖通道）。
- 部件：TaskScheduler（+ TaskConfigEnhancer 解析连接）。

**④ 拍卖分配** — 逐步骤 STSA 竞价，本地打分（单节点只有自己），最高分中标。
- 部件：CollaborationManager + STSA。
- 日志：`[STSA] >>> Single Task Auction Start` → `[Local] Self-Bid: Score=…`
  → `[STSA] >>> Winner: <node> (Score: …)` → `[Scheduler] Assigned 'step_x' to <node>`

**⑤ 派发** — 中标步骤派发到执行节点（本地即本机）。
- 日志：`[Scheduler] Dispatching N units to Node <node>`

**⑥ 启动步骤** — 步骤开始，调度器自动发系统信号 `__start__`；本地 Python 步骤
交 PythonProcessPool，选一个空闲 Worker，经管道帧下发 primitive_id/params/
input_blobs。
- 部件：TaskScheduler、SignalRouter、PythonProcessPool。
- 日志：`[Signal] EMIT | sess_xxxx | step_x.__start__` → `UNIT START: R2R.X [step_x]`
  → `[ProcessPool] 绑定 R2R.X -> Worker N`

**⑦ 执行原语** — Worker 的 `execute_wrapper` 校验 spec、注入信号/流/blob/取消
API、调用原语 `execute()`。原语从 `self.params` 取参数，读写流、收发信号、产出
blob，最后返回 `create_result(...)`。
- 部件：Worker 进程（`r2r_worker_stream` 注入的 API）。

**⑧ 步骤间协作** — 执行期间：
- **信号**：`emit_signal`/`wait_signal` 经 SignalRouter（本地 SHM 信号队列）。
- **数据流**：`get_output_stream`/`get_input_stream`，同机单对单走 SHM 环形缓冲，
  否则回落 Zenoh。
- **blob**：`add_return_blob` 产出，下游沿依赖边 `get_blob` 收集（RPC 通道）。
- 日志：`[Signal] EMIT | … | step.<signal>`

**⑨ 收尾** — 原语返回：成功 → 调度器自动发 `__success__`；失败（抛异常/返回
失败）→ 发 `__failure__`。步骤事件写 TaskJournal。全部非 background 步骤完成 →
会话结束。
- 部件：TaskScheduler、SignalRouter、TaskJournal。
- 日志：`UNIT DONE: R2R.X` → `[Signal] EMIT | … | step.__success__`
  → `[Scheduler] Session sess_xxxx COMPLETED.`

### 依赖如何驱动下一步

步骤 B 的 `waits: {start: "A"}` 表示等 A 的 `__success__`（A 若 `background:
true` 则等 `__start__`）。AND 依赖 `waits: {start: {and: [X, Y]}}` 等多个都满足。
调度器在依赖满足后派发 B，任务配置由此集中管理步骤间的启动顺序。详见 [信号与同步](../primitives/signals-and-sync.md)。

---

## 跨节点路径

多节点时，STSA 可能把某步骤判给邻居节点，此时经 Zenoh 派发：

```
节点A: TaskScheduler ─(Zenoh __dispatch__)─▶ 节点B: TaskScheduler ─▶ 本地 Worker
        │                                            │
        └── 竞价 __bid_request__ ───────────────────┘
        跨节点信号/数据流/blob 均经 Zenoh
```

### 与单节点的差异

- **询价**：STSA 经 TransportManager 的 `__bid_request__` RPC 问邻居分数。
- **派发**：中标在远端时，`dispatch_plan` 把执行单元序列化经 Zenoh 送到目标节点，
  目标节点 `PLAN RECEIVED` 后本地执行。
  - 日志：A 侧 `Dispatching N units to Node <B>`；B 侧 `PLAN RECEIVED` /
    `[Scheduler] Received unit`。
- **信号跨节点**：SignalRouter 经 TransportManager 广播，远端订阅方收到。
- **数据跨节点**：流走 Zenoh pub/sub（SHM 仅同机）；blob 分片经 `__blob_push__`
  推到远端暂存区、按元数据信封重组。
- **首帧丢失**：跨节点 Zenoh 流订阅建立有窗口，首帧可能丢；用 `background` +
  `waits: {start: producer}` 让消费者晚启动规避。详见
  [传输层](../data-communication/transport-layers.md)。

---

## 失败与恢复

- **步骤失败**：原语抛异常或返回 `create_result(False, ...)` → `UNIT FAILED` →
  发 `__failure__`（带 `error_class` 分类）→ 视配置触发恢复/重分配或全局中止。
  `error_class` 取值：`PRECONDITION`（前置条件不满足）、`TIMEOUT`（超时）、
  `PRIMITIVE_ERROR`（原语执行出错）、`NODE_LOST`（节点失联）、`CANCELLED`（被取消）、
  `RESOURCE_MISSING`（依赖资源缺失）。会话报告（`session_report`）里按它归因。
- **Worker 崩溃**：只损失该 Worker，被回收、池容量减一（无自动 refork）；不带垮
  daemon。
- **取消**：协作式 —— 框架置共享内存取消标志，原语循环里 `r2r.is_cancelled()`
  查到后优雅退出。`while True` 不查会占死 Worker。
- **查因**：`session_report <session_id>` 读 TaskJournal 拿到步骤级失败原因与
  首个错误分类。

---

## 排查用日志串速查

| 阶段 | 日志特征 |
|------|---------|
| 会话开始 | `SESSION START: sess_… \| Task: …` |
| 拍卖 | `[STSA] >>> Single Task Auction Start` / `Self-Bid: Score=` / `Winner:` |
| 分配 | `[Scheduler] Assigned 'step' to <node>` |
| 派发 | `[Scheduler] Dispatching N units to Node <node>` |
| 跨节点接收 | `PLAN RECEIVED` / `Received unit` |
| 步骤启动 | `UNIT START: R2R.X [step]` / `[ProcessPool] 绑定 … -> Worker N` |
| 信号 | `[Signal] EMIT \| sess \| step.<signal>` |
| 步骤完成 | `UNIT DONE: R2R.X` / `UNIT FAILED: R2R.X \| Failed: …` |
| 会话结束 | `Session sess_… COMPLETED.` |

---

**下一步**：[interfaces.md](interfaces.md) — 用命令/协议对接 daemon。
