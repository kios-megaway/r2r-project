# 流程管理（Job 层）设计：P0 + P1

状态：P0 + P1 已实施（2026-10-14），V0.6.0 与 V0.5.0 两个分支同一份实现。用户文档见 `docs/developer-guide/system/jobs.md`。

实施与本文的差异（v1 简化，均写进了用户文档的「当前限制」）：
- `ready` 只支持 `delay_s`（运行满 N 秒算就绪），`{signal: ...}` 未做：journal 里没有信号事件。
- `scope: node` 只决定触发者，任务照常竞价，没有注入 `requirements.name`。
- 事件只走 daemon 日志与 WebSocket 日志流（`source: "job"`），未发布到 pub/sub topic。
- 计时线程每秒一个 tick（没有用最小堆）。

实施中额外修的两个问题：
- Worker 忽略 SIGTERM / SIGINT（fork 后 execve 前 SIG_IGN）。否则 Ctrl-C、systemd、timeout 发给整个进程组的信号会让 Worker 先于 daemon 退出，常驻任务跳过协作式取消与逆序关停。
- 逆序关停等「会话终态 + 本机无 Worker 在跑该会话」两个条件：`cancel_session` 同步记下终态时原语还在收尾。

验证：`r2r_core/tests/test_job_manager.cpp`（15 例）、`tests/worker_refork_e2e/`、`tests/job_e2e/`（真实 daemon）。

## 1. 问题与边界

R2R 现在能编排**一个任务内部**的步骤（signals、background、步骤级 `retry`），但没有任务之上的一层：谁在什么时候、按什么策略启动任务。所有任务都靠外部调用 `execute_task` / `start_task` 触发，daemon 重启后什么也不会自动跑起来。

已确定的前提：

| 问题 | 结论 | 对设计的影响 |
|---|---|---|
| 现场调度由谁负责 | R2R 自管与外部调度平台都可能 | Job 层要能独立运行，也要提供 RPC，让外部系统只把 R2R 当执行器 |
| 常驻服务由谁守护 | R2R 内部服务由 daemon 管理 | systemd 只守护 daemon 一个进程；常驻任务的启停、重启由 daemon 内的 JobManager 负责 |
| 集群内的 Job | 每节点一份、集群一次都可能 | Job 必须声明 `scope: node` 或 `scope: cluster` |

本文只覆盖 P0（上电自启 + 常驻守护）和 P1（定时 / 周期 + 持久化 + 历史）。事件触发、互斥组与抢占（P2）、集群触发者故障转移（P3）只在 §9 预留接口。

## 2. 概念

- **Job**：一条持久化的「何时、以何种策略运行哪个任务」的声明。Job 不是新的执行单元，每次触发都产生一个普通会话（session），走现有的调度、竞价和执行路径。
- **Run**：Job 的一次触发，对应一个 session_id。
- **JobManager**：daemon 内新组件，负责加载 Job、计算触发时间、提交任务、监视会话终态、执行重启与重叠策略、持久化状态。

## 3. 配置：`jobs.yaml`

放在工程配置目录，与 `tasks.yaml` 同级，按约定自动加载；也可在工程配置里用 `jobs_file:` 指定。路径相对配置文件目录解析，与现有约定一致。

```yaml
jobs:
  # P0：上电自启的常驻服务
  - id: camera
    task: camera_stream            # tasks.yaml 里的任务名
    trigger: { type: boot }
    scope: node                    # 每个匹配节点各跑一份
    ready: { signal: "cam.ready" } # 就绪判据，见 §4.2；缺省 = 所有 background 步骤进入 RUNNING
    restart: { on: failure, backoff_ms: [1000, 30000], max: 10, window_s: 600 }
    stop_grace_s: 5

  - id: perception
    task: detector
    trigger: { type: boot }
    after: [camera]                # 等 camera 就绪后再起
    restart: { on: always }

  # P1：定时与周期
  - id: nightly_upload
    task: upload_logs
    trigger: { type: cron, expr: "0 2 * * *", tz: "Asia/Shanghai" }
    scope: cluster                 # 整个集群只跑一次
    overlap: skip                  # skip | queue | replace
    catchup: once                  # none | once
    timeout_s: 3600

  - id: battery_log
    task: log_battery
    trigger: { type: interval, every_s: 1800, jitter_s: 30 }
    scope: node
    args: { level: "info" }        # 覆盖任务参数，语义同 execute_task 的参数

  # 外部调度平台用：只注册，不自动触发
  - id: pick_place
    task: pick_place
    trigger: { type: manual }
```

字段规则：

| 字段 | 必填 | 说明 |
|---|---|---|
| `id` | 是 | 工程内唯一，`[a-z0-9_]+` |
| `task` | 是 | 必须在任务注册表里存在，加载时校验，不存在即该 Job 加载失败并报错 |
| `trigger.type` | 是 | `boot` / `cron` / `interval` / `manual`；P2 加 `event` |
| `scope` | 否 | `node`（缺省）或 `cluster` |
| `nodes` | 否 | 节点选择器，复用 `requirements` 的 `group` / `name` 语义；缺省 = 全部节点（node scope）或不限（cluster scope） |
| `enabled` | 否 | 缺省 true；运行时可被 `job disable` 覆盖并持久化 |
| `after` | 否 | 仅 boot Job 之间，表示启动顺序，构成 DAG，加载时查环 |
| `ready` | 否 | 见 §4.2 |
| `restart` | 否 | 仅对常驻 Job 有意义，见 §4.3；缺省 `on: never` |
| `overlap` / `catchup` / `timeout_s` | 否 | 见 §5 |
| `args` | 否 | 任务参数覆盖 |

`r2r lint` 增加对 `jobs.yaml` 的离线校验：引用的任务存在、`after` 无环、cron 表达式合法、`restart` 只出现在包含 background 步骤的任务上（否则告警）。

## 4. P0：上电自启与常驻守护

### 4.1 daemon 自启：systemd

systemd 只负责 daemon 一个进程。新增 `r2r service install|uninstall|status`，生成 unit：

```ini
[Service]
ExecStart=<包根>/run.sh <工程配置>
Environment=LANG=C.UTF-8 R2R_STATE_FILE=<状态目录>/state.json
UnsetEnvironment=PYTHONPATH PYTHONHOME   # 防 ROS 等宿主环境泄漏进 Worker
Restart=on-failure
RestartSec=3
KillSignal=SIGTERM
TimeoutStopSec=30                        # 须大于所有 Job 的 stop_grace_s 之和的上界
```

- 支持 `--user`（用户级 unit）与系统级两种，系统级需要 root。
- unit 里不写 `cluster_secret` 等密钥，密钥仍从工程配置和 0600 密钥文件读。
- 打包时把 unit 模板放进 `packaging/templates/`。

### 4.2 boot Job 的启动顺序与就绪

工程加载完成后（含 daemon 启动时的首次加载和 `project reload`），JobManager 按 `after` 的拓扑序启动 boot Job。一个 Job 只有在它 `after` 的全部 Job **就绪**后才提交。

就绪判据（`ready`）：

- `{signal: "<名>"}`：该会话发出指定信号即就绪。操作型原语（`--operation`）本来就有 READY 状态，建议它们 emit 这个信号。
- 缺省：会话内所有 background 步骤进入 RUNNING。只表示进程起来了，不保证服务可用，文档里要写清。
- `{timeout_s: N}`：超时未就绪视为启动失败，按 restart 策略处理；下游 Job 保持等待并在状态里标 `blocked_by`。

集群条件（如等待某节点在线、时间同步完成）放到 P2 的 `when` 条件里，P0 不做。

### 4.3 重启策略

会话进入终态后，JobManager 按 `restart` 决定是否重新提交：

| `on` | 行为 |
|---|---|
| `never`（缺省） | 不重启 |
| `failure` | 状态为 FAILED 时重启；COMPLETED / CANCELLED 不重启 |
| `always` | 除用户主动 `job stop` / `disable` 引起的 CANCELLED 外都重启 |

- **退避**：`backoff_ms: [初值, 上限]`，指数增长，会话连续正常运行超过 `window_s` 后重置。
- **熔断**：`window_s` 内重启超过 `max` 次，Job 进入 `CRASHLOOP`，停止重启，发告警事件（§6.3）。需要 `job reset` 或 `job enable` 才恢复。
- 重启时下游 `after` 依赖它的 Job 不会自动重启，P2 再考虑「依赖重启传播」。

**前置依赖：Worker refork。** 目前 Worker 进程死掉后不会重新 fork，池会越用越少（见遗留问题记录）。常驻任务崩溃后重启，最常见的原因就是 Worker 死了；不先修 refork，重启策略在 Worker 崩溃场景下会把池耗光。P0 必须先做这一项：池在回收死 Worker（`PythonWorkerProcess::try_reap`）后按需补 fork，补 fork 走现有的 async-signal-safe 路径。

### 4.4 关停顺序

daemon 收到 SIGTERM（systemd stop）时，JobManager 先按 `after` 的**逆拓扑序**协作式取消 boot Job，每个最多等 `stop_grace_s`，到时再走现有的取消硬上限。这一步要放在现有关停流程之前，复用已修好的「信号处理只置标志、关停在主线程」路径。

## 5. P1：定时与周期

### 5.1 触发

- `cron`：5 字段表达式，`tz` 缺省取节点本地时区。下次触发时间用墙上时钟计算。
- `interval`：`every_s` 间隔，用单调时钟计算，不受墙上时钟跳变影响；`jitter_s` 在 [0, jitter_s] 内随机偏移，避免多节点同时触发。
- `manual`：只能由 `job run` / RPC 触发。

### 5.2 策略

| 字段 | 取值 | 说明 |
|---|---|---|
| `overlap` | `skip`（缺省）/ `queue` / `replace` | 到点时上一次还在跑：跳过本次并记一条 `skipped`；排队（队列长度上限 1）；取消旧的再起新的 |
| `catchup` | `none`（缺省）/ `once` | daemon 停机期间错过的触发：不补；只补跑一次（不论错过多少次） |
| `timeout_s` | 秒 | 超时后协作式取消该次 Run，记为 `timeout` |

### 5.3 时钟跳变

集群有 `ntp_sync`，墙上时钟可能跳变。JobManager 每次 tick 比较墙上时钟与单调时钟的偏差，偏差超过 2 s 视为跳变：

- 向前跳：跨过的 cron 触发点按 `catchup` 处理，不会一次触发多次。
- 向后跳：重新计算下次触发时间，不会重复触发已经跑过的点（以持久化的 `last_fire_wall` 为准）。

## 6. 运行时、持久化与可观测

### 6.1 组件位置

- `r2r_core/include/r2r/core/job_manager.hpp` + `src/core/job_manager.cpp`，由 `daemon_main.cpp` 创建，持有 `TaskScheduler` 和 `TaskRegistry` 的引用。
- 提交任务复用 `execute_task` 的内部路径，Run 的 session 在 `TaskJournal` 里与普通会话一样可查，`SessionSummary` 增加 `job_id` 字段。
- 会话终态需要一个回调：现在 `TaskScheduler::set_monitor_callback` 是**步骤级**的，需要在 `TaskJournal` 上加会话级终态通知（RUNNING → COMPLETED / FAILED / CANCELLED），JobManager 订阅它。
- 计时用一个线程 + 最小堆（按下次触发时间），每次唤醒最多 1 s，便于检测时钟跳变和停止信号。

### 6.2 持久化

状态文件放在 daemon 状态目录（与 `R2R_STATE_FILE` 同目录），按工程区分：`jobs_state.<工程哈希>.json`，原子写（写临时文件再 rename）。

保存：每个 Job 的 `enabled` 覆盖值、`last_fire_wall`、`next_fire`、重启计数与窗口起点、`CRASHLOOP` 标记，以及最近 N 次（缺省 50）Run 的历史：`run_id`、session_id、触发原因（boot / cron / interval / manual / restart / catchup）、开始结束时间、结果、首个失败步骤。

`jobs.yaml` 是声明的权威来源；状态文件只存运行时状态。`jobs.yaml` 删掉的 Job，状态在下次加载时清理。

### 6.3 事件

每次状态变化（fired / skipped / started / ready / completed / failed / restarting / crashloop / timeout）：

- 写 daemon 日志，前缀 `[Job]`。
- 发到自由 pub/sub topic `r2r/jobs/<job_id>`，载荷类型 `r2r_msgs/msg/Json`。外部系统和 ROS（经 bridge）都能订阅，告警由订阅方实现，R2R 不内置 webhook。

## 7. 接口

### 7.1 RPC（daemon socket）

| 命令 | 参数 | 说明 |
|---|---|---|
| `job_list` | — | 全部 Job 的声明、状态、下次触发时间 |
| `job_status` | `id` | 单个 Job 详情 + 当前 Run |
| `job_run` | `id`, `args?` | 立即触发一次（受 `overlap` 约束，返回 run_id / session_id） |
| `job_stop` | `id` | 取消当前 Run，常驻 Job 不再重启，直到 `job_run` 或 `enable` |
| `job_enable` / `job_disable` | `id` | 持久化开关 |
| `job_reset` | `id` | 清 CRASHLOOP 与重启计数 |
| `job_history` | `id`, `limit?` | Run 历史 |

全部走现有的 socket 本地鉴权；跨节点调用走 `require_auth`。外部调度平台有两种用法：用 `manual` Job + `job_run`，得到统一的历史与事件；或者照旧直接 `execute_task`，不经 Job 层。

### 7.2 CLI

```
r2r job list
r2r job status <id>
r2r job run <id> [--arg k=v ...]
r2r job stop|enable|disable|reset <id>
r2r job history <id> [--limit N]
r2r service install|uninstall|status [--user]
```

REPL 里同名命令发给 daemon（注意此前「本地命令误发 daemon」的修复，`job` 是远端命令）。

## 8. scope: cluster 的触发者（P1 的简化做法）

`scope: cluster` 的 Job 在全集群只触发一次。P1 规定**触发者 = 当前 CA 节点**（心跳里 `role=ca`）：

- 只有 CA 节点的 JobManager 为 cluster Job 计时和触发；任务照常竞价，执行可以落在任意节点。
- 非 CA 节点加载 cluster Job，但只展示，不触发。
- 已知限制：CA 离线时 cluster Job 不触发；CA 切换后由新 CA 按 `catchup` 处理，历史只在原 CA 上。故障转移与历史同步放到 P3。

`scope: node` 的 Job 由每个匹配 `nodes` 选择器的节点各自触发，任务固定在本节点执行（提交时注入 `requirements.name = 本节点`）。

## 9. 给 P2 / P3 预留

- `trigger.type: event`：订阅 pub/sub topic 或 ROS topic（经 bridge），带条件表达式与去抖。
- `after` 扩展到非 boot Job：A 结束后触发 B（`after: {job: A, on: [completed]}`）。
- `when`：前置条件（节点在线、时间已同步、电量阈值）。
- `resources` / `priority`：互斥组与抢占，需要先定义资源模型。
- 集群触发者选主与故障转移、跨节点历史同步。

## 10. 验证计划

按「证据优先」：每个用例用标记文件或 pub/sub 事件判断，不信 RPC 返回值。

| 用例 | 判据 |
|---|---|
| boot 顺序 | camera 未 ready 前 perception 不提交（时间戳比较） |
| 常驻崩溃重启 | `kill -9` Worker 后会话 FAILED → 退避后新 session；池大小恢复（refork） |
| crashloop | 每次启动即失败的任务在 `max` 次后停止，状态 CRASHLOOP，有事件 |
| 关停顺序 | SIGTERM 后按逆拓扑序收到取消，daemon 在 TimeoutStopSec 内退出 |
| cron / interval | 可注入时钟（测试接口）快进；overlap 三种策略各一例 |
| catchup | 停 daemon 跨过触发点再启动，`once` 恰好补一次，`none` 不补 |
| 时钟跳变 | 测试时钟向前 / 向后跳，不重复、不漏发 |
| 持久化 | `disable` 后重启 daemon 仍为 disabled；历史保留 |
| cluster scope | 两机，仅 CA 触发；node scope 两机各触发一次 |
| 打包 | 包内 `r2r service install --user` 生成的 unit 能拉起 daemon，`systemctl --user stop` 正常退出 |

## 11. 实施顺序

1. Worker refork（独立可验，先做）。
2. `TaskJournal` 会话终态回调 + `SessionSummary.job_id`。
3. JobManager：`jobs.yaml` 解析与 lint、boot + after + ready、restart、关停顺序、持久化（P0）。
4. `r2r service` 与 unit 模板、打包。
5. cron / interval / overlap / catchup / 时钟跳变（P1）、RPC 与 CLI、事件。
6. cluster scope（CA 触发）、两机验证。

## 12. 待定

- `scope: node` 的 Job 在节点上线晚于触发时间时（例如 cron 02:00 时该节点离线），是否按 `catchup` 处理：建议按节点本地状态处理，即节点自己的停机错过就按 catchup。
- `restart: always` 是否要区分「任务正常 COMPLETED」：常驻任务正常结束通常意味着 `duration` 到期，`always` 会让它无限续跑；这正是期望行为，但要在文档里写明。
- 是否需要「Job 级参数模板」（例如按节点名替换参数），P1 暂不做。
