# 流程管理：自启、守护与定时（jobs.yaml）

任务定义描述要运行的业务步骤，Job 则为已有任务配置启动时机与退出后的处理策略。Daemon 按这些策略管理下列触发方式。

- **上电自启**：工程加载后自动拉起常驻任务（相机、底盘驱动、bridge 等），可声明启动顺序。
- **常驻守护**：常驻任务失败后按退避自动重启，连续失败过多时停止并告警。
- **定时 / 周期**：cron 表达式或固定间隔触发，处理重叠、停机补跑和超时。
- **外部调度**：注册为 `manual` 的 Job 只由 `r2r job run` / RPC 触发，统一留历史。

每次触发都是一次普通的任务执行（与 `execute_task` 相同的调度、竞价、日志），`r2r sessions` 里照样能看到。

## 1. 配置

`jobs.yaml` 放在工程配置目录，与 `tasks.yaml` 同级，自动加载。也可以在节点配置里指定：`jobs: { config_path: "my_jobs.yaml" }`（相对配置文件目录）。文件可选，提供后启用其中声明的 Job。

```yaml
jobs:
  # 上电自启的常驻服务
  - id: camera
    task: camera_stream              # tasks.yaml 里的任务 id
    trigger: { type: boot }
    ready: { delay_s: 2 }            # 会话持续运行满 2 秒即视为就绪
    restart: { on: failure, backoff_ms: [1000, 30000], max: 10, window_s: 600 }
    stop_grace_s: 5

  - id: perception
    task: detector
    trigger: { type: boot }
    after: [camera]                  # camera 就绪后才启动；关停时先停 perception
    restart: { on: always }

  # 每天 02:00 上传日志，整个集群只跑一次
  - id: nightly_upload
    task: upload_logs
    trigger: { type: cron, expr: "0 2 * * *", tz: local }
    scope: cluster
    overlap: skip
    catchup: once
    timeout_s: 3600

  # 每 30 分钟记录一次电量
  - id: battery_log
    task: log_battery
    trigger: { type: interval, every_s: 1800, jitter_s: 30 }
    args: { level: "info" }          # 覆盖任务参数

  # 只由外部调度平台触发
  - id: pick_place
    task: pick_place
    trigger: { type: manual }
```

| 字段 | 说明 |
|---|---|
| `id` | 必填，`[a-z0-9_]+`，工程内唯一 |
| `task` | 必填，必须是已注册的任务 |
| `trigger.type` | 必填：`boot` / `cron` / `interval` / `manual` |
| `trigger.expr` / `tz` | cron 5 字段（分 时 日 月 周），支持 `*`、`a-b`、`a,b`、`*/n`；`tz` 只支持 `local`（缺省）或 `UTC` |
| `trigger.every_s` / `jitter_s` | interval 的间隔与随机偏移（秒） |
| `scope` | `node`（缺省，每个节点各自触发）或 `cluster`（只由 CA 节点定时触发） |
| `enabled` | 缺省 `true`；运行时 `job enable/disable` 会覆盖并持久化 |
| `after` | boot Job 的启动依赖，列出先行就绪的 boot Job；依赖图保持无环 |
| `ready.delay_s` | 会话运行这么久还没结束就算就绪，缺省 2 |
| `restart.on` | `never`（缺省）/ `failure` / `always` |
| `restart.backoff_ms` | `[初值, 上限]`，指数退避，缺省 `[1000, 30000]` |
| `restart.max` / `window_s` | 连续重启超过 `max` 次进入 CRASHLOOP；单次运行超过 `window_s` 秒就清零计数 |
| `stop_grace_s` | 关停 / 重载时等它协作退出的时长，缺省 5 |
| `overlap` | 到点时上一次还在跑：`skip`（缺省，跳过并记一条）/ `queue`（结束后再跑一次）/ `replace`（取消旧的再起新的） |
| `catchup` | daemon 停机期间错过的触发：`none`（缺省）/ `once`（只补一次） |
| `timeout_s` | 单次运行超时后协作式取消，结果记 `TIMEOUT` |
| `args` | 覆盖任务参数 |

校验不过的 Job（任务不存在、cron 写错、`after` 成环等）会被丢弃并报错，其余照常加载。`r2r project load` 的返回里有 `job_errors`，daemon 日志里有 `[Job]` 前缀的错误行。

## 2. 行为

- **启动顺序**：boot Job 按 `after` 拓扑序启动，下游等上游就绪。上游被停用或进入 CRASHLOOP 时，下游显示 `blocked`。
- **重启**：`failure` 在会话 FAILED / TIMEOUT 时重启；`always` 在任何结束后都重启，只有 `job stop` / `job disable` 例外。Worker 进程崩溃（包括 `kill -9`）也会让会话 FAILED，进程池会自动补回 Worker。
- **CRASHLOOP**：停止重启并发 `crashloop` 事件，`job reset` 或 `job enable` 恢复。
- **关停**：daemon 收到 SIGTERM / Ctrl-C 后，先按 `after` 的逆序逐个取消 Job 会话，每个等原语真正退出（最多 `stop_grace_s`），再全局取消兜底。Worker 不直接响应 SIGTERM / SIGINT，由 daemon 统一停。
- **工程重载**：`project reload` 不会被 Job 自己的会话挡住。重载前 Job 会话按逆序停掉，重载后按新的 `jobs.yaml` 重新拉起。用户手动跑的会话照旧会挡住重载（除非 `--force`）。
- **时钟**：interval / 退避 / 超时用单调时钟；cron 用墙上时钟。检测到墙上时钟跳变（NTP 校时）时，向后跳不会重复触发，向前跳过的触发点按 `catchup` 处理。
- **持久化**：`enabled` 覆盖值、最近 50 次运行历史、CRASHLOOP 标记存在 daemon 状态目录（与 `R2R_STATE_FILE` 同目录，按工程分文件），daemon 重启后保留。

## 3. 命令

```bash
r2r job list                      # 全部 Job：状态、下次触发、上次结果
r2r job status <id>               # 详情 + 最近 5 次运行
r2r job run <id> [key=value ...]  # 立即触发一次（受 overlap 约束），可覆盖参数
r2r job stop <id>                 # 取消当前运行，常驻 Job 不再自动重启
r2r job enable|disable <id>       # 持久化开关
r2r job reset <id>                # 清 CRASHLOOP 与重启计数
r2r job history <id> [--limit N]
```

状态取值：`waiting`（等依赖）、`blocked`、`starting`、`running`、`ready`、`backoff`（等待重启）、`crashloop`、`disabled`、`standby`（cluster Job 在非 CA 节点上）、`idle`。

停 Job 请用 `job stop`，不要用 `cancel <session_id>`：后者对 Job 的会话会被拒绝，否则重启策略会立刻把它拉起来。见 [CLI · 取消任务](cli.md#取消任务)。

同名 RPC：`job_list`、`job_status`、`job_run`、`job_stop`、`job_enable`、`job_disable`、`job_reset`、`job_history`（参数 `id`、`args`、`limit`）。开了 `local_auth` 时，会改变状态的命令需要 token。外部调度平台可以用 `manual` Job + `job_run`，也可以照旧直接 `execute_task`。

Job 事件（fired / started / ready / ended / skipped / queued / restarting / crashloop / timeout）写进 daemon 日志，并通过 WebSocket 日志流推送（`source: "job"`）。

## 4. 开机自启 daemon

systemd 只守护 daemon 一个进程，常驻任务交给上面的 Job 层：

```bash
./r2r service install                    # 用户级（缺省），用包内 config/r2r_config.yaml
./r2r service install --config /path/node.yaml --name r2r-arm
sudo ./r2r service install --system      # 系统级，以当前用户运行
./r2r service status | uninstall
./r2r service install --print            # 只打印 unit，不安装
```

生成的 unit 清掉 `PYTHONPATH` 等宿主 Python 变量，设 `KillMode=mixed`（SIGTERM 只给 daemon，超时后整组 SIGKILL）和 `TimeoutStopSec=30`。`TimeoutStopSec` 要大于各 Job `stop_grace_s` 之和，Job 多时请改大。用户级服务在用户未登录时也要运行，需要 `loginctl enable-linger <用户>`。

## 5. 触发与运行规则

- `scope: node` 只决定由哪个节点触发，任务照常竞价，可能在别的节点执行。要固定在本机，请在任务里写 `requirements.name`。
- 就绪采用持续运行时间判据：Job 会话持续运行满 `ready.delay_s` 秒即标记就绪。
- `scope: cluster` 只由 CA 节点触发；CA 离线时不触发，运行历史只留在 CA 上。
- Job 事件通过日志和 WebSocket 提供给观察端。
- Job 的触发类型为 `boot`、`manual`、`interval` 和 `cron`；任务内部的依赖与事件处理在 Task 中配置。

设计与后续规划见 `docs/design/job-management.md`。
