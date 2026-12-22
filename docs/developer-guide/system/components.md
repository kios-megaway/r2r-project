# 部件组成与职责

Daemon 以进程级单例或长生存对象装配核心部件。下图按 `src/daemon_main.cpp` 的装配顺序排列，后文分别说明各部件的职责、依赖和源码位置。

```
R2RContext → PythonProcessPool → TransportManager
          → CollaborationManager(+STSA) → TaskScheduler → DaemonServer
```

图中的对象随 Daemon 进程维护。具体到一次任务，这些组件按提交、调度和执行阶段协作。见[执行流程](execution-flow.md)。

---

## R2RContext

**职责**：节点的「身份与全局状态」中心。持有节点 UUID、manifest（能力声明）、
原语注册表（`PrimitiveRegistry`）、共享线程池。其它部件都从它取上下文。

**协作**：几乎所有部件构造时都传入 `R2RContext&`。原语工厂在此登记能力。

**源码**：`src/core/r2r_context.cpp`、`include/r2r/core/r2r_context.hpp`
（`ContextConfig` 配置结构 + `R2RContext` 类）。

> `R2RContext` 独立使用时默认 4 线程；daemon 按 Worker 硬上限 32 加 4 个余量创建，
> 以容纳多环境常驻步骤及工程重载后的上限提高。不要在池内任务里再阻塞等待另一个
> 池内任务，否则可能耗尽线程、导致死锁。

---

## TransportManager

**职责**：节点的对外通信层。管理 **Zenoh 会话**（peer 模式，默认端口 7447）、
节点间**心跳**、跨节点 **RPC**（`__dispatch__`/`__bid_request__`/`__blob_push__`
等内置原语）、以及**信号广播**。跨节点的一切都经它。

**协作**：TaskScheduler 派发跨节点单元、CollaborationManager 发竞价请求、
SignalRouter 广播跨节点信号，都通过它。

**源码**：`src/transport/transport_manager.cpp`（实现 `ITransportLayer`）、
底层 `src/transport/zenoh_transport.cpp`、`src/transport/blob_transfer.cpp`。

**深入**：[流子系统](../../architecture/stream-system.md)、
[数据通信 - 传输层](../data-communication/transport-layers.md)。

---

## TaskScheduler

**职责**：任务执行的中枢。把任务 DAG **编译**成分布式执行单元（`compile_dag`）、
解析步骤依赖（signals / `background`）、建立数据隧道（Stream/SHM/Zenoh 或跳过走
RPC）、管理**会话生命周期**（SESSION START → 各 UNIT → COMPLETED/FAILED）、
收集跨步骤 blob。

**协作**：向 CollaborationManager 请求拍卖分配；本地步骤交 PythonProcessPool
执行；跨节点单元经 TransportManager 派发；步骤事件写 TaskJournal；系统信号经
SignalRouter 发出。

**源码**：`src/collab/task_scheduler.cpp`、`include/r2r/collab/task_scheduler.hpp`
（`ExecutionContext` / `RuntimeTask` 等结构）。

**关键概念**：
- **步骤 → 单元**：一个逻辑步骤经 role 展开/loop 可能派生多个物理执行单元。
- **隧道建立（Pass 4）**：`inputs`/`outputs` 端口在此建成 `__tunnels`；端口
  `method: rpc` 则跳过建流隧道，走 blob 依赖通道。见
  [端口 method](../data-communication/overview.md#stream-与-blob)。
- **background 常驻**：下游依赖自动解析到 `__start__`、不计入会话终止条件。见
  [信号与同步](../primitives/signals-and-sync.md#5-background常驻步骤)。

---

## CollaborationManager + STSA

**职责**：**择优分配**。对每个待分配步骤发起 **STSA**（Single-Task 单节点拍卖）：
本地按能力/成本打分（Self-Bid），必要时向邻居 peer 询价，最高分中标。

**协作**：TaskScheduler 在编译后逐步骤调它；跨节点询价经 TransportManager 的
`__bid_request__` RPC。

**源码**：`src/collab/collaboration_manager.cpp`（`handle_bid_request` 打分与
中继决策）、`src/collab/stsa_bidder.cpp`（STSA 评分策略）。

**日志特征**：`[STSA] >>> Single Task Auction Start` → `[Local] Self-Bid: Score=…`
→ `[STSA] >>> Winner: <node> (Score: …)` → `[Scheduler] Assigned 'step' to <node>`。

**深入**：[架构优化](../../architecture/optimization.md)。

---

## PythonProcessPool

**职责**：管理 **Python Worker 子进程**的生命周期 —— fork、派活、回收死 Worker、
定向取消。daemon 与 Worker 间用**二进制管道帧**（JSON 头 + 原始 blob 段）通信。

**协作**：TaskScheduler 把本地 Python 步骤交给它（`execute`）；它选一个空闲 Worker，
经管道帧下发 primitive_id/params/input_blobs，Worker 执行后回传结果帧。取消经
共享内存取消表（fork 前 mmap）。

**源码**：`src/core/python_process_pool.cpp`、管道编解码
`src/core/worker_pipe_codec.cpp`、取消表 `src/core/worker_cancel.cpp`、
Worker 侧 Zenoh 桥接 `src/core/worker_zenoh_bridge.cpp`。

**关键事实**：
- 单例（`PythonProcessPool::instance()`），按 Python 命名环境及 Native 原语包分桶，桶内原语软亲和。
- Native Worker 不初始化 Python，按需借用空闲槽位，与 Python 共用节点总上限。详见 [C++ 原语](../primitives/cpp-primitives.md)。
- 默认按 `worker_pool_min` 启动，按需扩容，所有桶共享 `worker_pool_max` 节点总预算。
  显式 `worker_pool_size` 或池大小环境变量使用固定桶语义。
- 每秒探活并补齐环境基线；超出基线的进程空闲 `worker_idle_timeout_ms` 后回收
  （默认 60 秒，0 禁用）。不会回收忙 Worker。
- 一个原语独占一个 Worker 直到 `execute()` 返回，常驻原语需计入容量预算。
- 工程重载重建 Worker、取消共享内存与亲和性状态；池忙时 `warmup` 拒绝全局清缓存。

配置语义及资源/线程亲和性边界见 [命名环境](environments.md#worker-扩缩与亲和性)。

**深入**：[Worker 池设计](../../architecture/worker-pool.md)、
[原语生命周期](../primitives/primitive-basics.md#5-执行生命周期)。

---

## DaemonServer

**职责**：daemon 的**命令服务端**。监听 Unix socket（`/tmp/r2r_daemon.sock`）
和 WebSocket，解析命令帧，分派给相应部件。

**协作**：CLI 与外部程序经它接入；命令如 `execute_task`/`inject_plan` 转
TaskScheduler，`list_primitives`/`describe_primitive` 转 PrimitiveCatalog，
`ntp_sync` 转 TransportManager/TimeManager。

**源码**：`src/core/daemon_server.cpp`、协议 `include/r2r/core/daemon_protocol.hpp`
（`CommandType` 命令全集）。

**命令集与协议**：见 [interfaces.md](interfaces.md)。

---

## SignalRouter

**职责**：信号的**发布 / 路由 / 订阅**。步骤间协调事件（系统信号 `__start__`/
`__success__`/`__failure__`/`__progress__` 与自定义信号）都经它。本地经共享内存
信号队列，跨节点经 TransportManager 广播。

**协作**：TaskScheduler 在步骤开始/结束时发系统信号；Worker 里原语的
`emit_signal`/`wait_signal` 经 worker 桥接接入。

**源码**：`src/core/signal_router.cpp`、`src/core/signal_waiter.cpp`、
`src/core/signal_compiler.cpp`、SHM 队列 `src/core/shm_signal_queue.cpp`。

**日志特征**：`[Signal] EMIT | <session> | <step>.<signal> | UUID: … | Data: …`。

**深入**：[信号子系统](../../architecture/signal-system.md)、
[信号与同步](../primitives/signals-and-sync.md)。

---

## StreamManager

**职责**：**数据流隧道**管理。为原语的 `inputs`/`outputs` 端口建立流，自动选择
传输：同节点单对单走 **SHM 环形缓冲**旁路，跨节点/扇出回落 **Zenoh** pub/sub。

**协作**：TaskScheduler 编译期决定隧道类型；Worker 里原语经 `get_output_stream`/
`get_input_stream` 读写；实际传输由 `WorkerZenohBridge` 分派。

**源码**：`src/core/stream_manager.cpp`、SHM 环形缓冲 `src/core/shm_ring_buffer.cpp`、
Worker 桥接 `src/core/worker_zenoh_bridge.cpp`。

**深入**：[流子系统](../../architecture/stream-system.md)、
[Stream 通信](../data-communication/stream-communication.md)。

---

## TimeManager

**职责**：**集群时间同步**。维护本节点的时间校正偏移（`offset_us`），提供
`ntp_sync`（局域网，以发起方时钟为基准）和 `ntp_sync_online`（对外部 NTP 校准）
两种模式，一跳星形下发到全集群。校正后的时间经共享内存暴露给 Python 原语
（`self.time_us()`）。

**协作**：DaemonServer 收 `ntp_sync` 命令触发；下发经 TransportManager 的
`__time_probe__`/`__time_apply__` RPC；Worker 经 `worker_time` 读校正时间。

**源码**：`src/core/time_manager.cpp`、`src/core/worker_time.cpp`、
`src/core/time_barrier.cpp`（分布式屏障）。

> 校正只改 r2r 进程内时间视图，**从不碰系统时钟**。

---

## TaskJournal

**职责**：**结构化任务事件**记录。把会话/步骤事件（RUNNING/COMPLETED/FAILED、
六分类错误）聚合成会话摘要，并按会话落盘 JSONL（`logs/sessions/<id>.jsonl`），
支持跨重启复原。给「刚被唤醒的模型/运维」提供「现在什么在跑、上次为什么失败」。

**协作**：TaskScheduler 在会话/步骤状态变化时写事件；DaemonServer 的
`list_sessions`/`session_report` 命令读它。

**源码**：`src/collab/task_journal.cpp`、事件模型 `src/collab/task_event.cpp`。

**深入**：[信号日志设计](../../design/signal-logger.md)（若存在）。

---

## PrimitiveCatalog / Registry

**职责**：**原语发现与能力目录**。daemon 启动时扫描 `python_primitive_dir` 平铺
发现 Python 原语、登记 C++ 原语；提取机器可读 spec（C++ 静态声明 / Python 经
Worker `describe()` 提取）；供计划校验与 `list_primitives`/`describe_primitive`。

**协作**：R2RContext 持有 registry；PythonProcessPool 提供 Python spec 提取；
TaskScheduler/PlanValidator 查 spec 做静态校验。

**源码**：`src/core/primitive_catalog.cpp`、`src/core/primitive_registry.cpp`、
`src/core/primitive_factory.cpp`、spec 结构 `src/core/primitive_spec.cpp`。

**深入**：[原语定义与生命周期](../primitives/primitive-basics.md)、
[Spec 规范](../primitives/primitive-spec.md)。

---

## 部件协作全景

一个任务如何调动这些部件，见 [execution-flow.md](execution-flow.md)。
