# 对外接口：CLI / 协议 / 配置

需要直接连接 Daemon 时，可在本页查阅传输入口、命令帧和配置字段。使用公共 SDK 的应用则可按开发接口导航接入，并在 SDK 参考中查询方法和返回结构。见[开发者接口](../../../r2r/docs/developer/api.md)和[开发接口导航](../api/README.md)。

部署任务时，可先用任务管理命令加载并选择定义，再按实际需要通过资源与实例接口执行导入、查询、配置和重启。相关流程见[任务管理](../tasks/registry.md)、[统一响应与资源接口](../api/resources.md)和[配置与生命周期](../api/instances.md)。

## 1. 接入方式

daemon 由 `DaemonServer` 提供两个接入点，**两者都收完整命令、回应答**（同一套
`handle_command`），差别在传输与推送能力：

- **WebSocket**（`network.visualization.host:network.visualization.port`，默认 `127.0.0.1:30928`）：`r2r_cli` 的
  **默认通道**。纯 JSON 文本帧 + `request_id` 配对，支持长连接与**服务端主动推送**
  （事件流，如 `probe` 的实时日志）。远程调试时，在节点配置中显式设置监听地址，并向客户端提供管理令牌。
- **Unix socket**（`daemon.socket_path`，如 `/tmp/r2r_daemon.sock`）：仅本机。请求-应答式
  （`[长度][JSON]`，见 §2），实时推送与 `probe` 使用 WebSocket；Unix Socket 提供请求—响应交互。
  同机多 daemon 时用不同 socket_path 区分。CLI 用 `--socket PATH` 显式选它。

---

## 2. 命令帧格式

`r2r_cli` 已封装两种通道的帧格式。直接编程对接时，应按所选通道采用以下封装方式。

### 2a. WebSocket（默认通道）

**纯 JSON 文本帧，无长度前缀**（WebSocket 协议自带分帧）。请求带 `request_id`，
应答原样回传同一 `request_id` 用于配对：

```jsonc
// 请求
{"command": "execute_task", "params": {"task_name": "my_task", "params": {}}, "request_id": "1"}
// 应答
{"schema_version": "r2r.api.response.v1", "success": true, "message": "...", "data": {...}, "request_id": "1", "error": null}
```

WebSocket 协议名 `r2r-protocol`。同一条连接可连发多条命令（长连接复用）。

**服务端主动推送的事件帧**（无 `request_id`，用 `type` 区分）——`probe` 的实时日志走这条：

```jsonc
{"type": "event", "event": "task_log",
 "data": {"level": "INFO", "message": "tick #1", "primitive": "R2R_Test_ProbeDemo",
          "step_id": "s1", "session_id": "sess_dyn_xxxxxxxx", "timestamp_us": 1788...}}
```

客户端据 `type=="event"`（或帧无 `request_id`）把它与命令应答区分开。订阅方按
`data.session_id` 过滤出自己关心的会话。

### 2b. Unix socket

请求与应答都是 **[大端 4 字节长度][UTF-8 JSON]**：

```
┌──────────────┬─────────────────────────┐
│ uint32 (BE)  │ JSON payload            │
│ = len(JSON)  │ {"command":..., ...}    │
└──────────────┴─────────────────────────┘
```

长度用 `htonl`/`ntohl`（网络字节序 = 大端）。Python 侧示例：

```python
import socket, json, struct
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect("/tmp/r2r_daemon.sock")

req = json.dumps({"command": "execute_task",
                  "params": {"task_name": "my_task", "params": {}}}).encode()
s.sendall(struct.pack("!I", len(req)) + req)          # !I = 大端 uint32

ln = struct.unpack("!I", s.recv(4))[0]                 # 读应答长度
resp = b""
while len(resp) < ln:
    resp += s.recv(ln - len(resp))
print(json.loads(resp.decode()))
```

请求结构：`{"schema_version": "r2r.api.request.v1", "command": "<name>", "request_id": "关联ID", "params": {...}}`。旧客户端可省略版本及关联 ID；两个入口共用响应结构。命令名映射到内部
`CommandType`（见 `include/r2r/core/daemon_protocol.hpp`）。

> CLI 已封装连接与请求：`r2r_cli execute_task <task_name>`。命令的完整
> 用法（一次性模式、lint、run --wait、脚本化）见 [r2r_cli 使用指南](cli.md)。

---

## 3. 命令全集速查

以下列出现有命令，参数在 `params` 对象里。资源和步骤生命周期命令见 [统一 API 与资源管理](../api/resources.md)。

### 任务执行

| 命令 | 用途 | 关键 params |
|------|------|-------------|
| `execute_task` | 执行已注册任务 | `task_name`（必需）, `params` |
| `warmup_task` | 预热任务（预加载原语等） | `task_name`（必需）, `params` |
| `inject_plan` | 直接注入一个计划（不经 tasks.yaml） | `plan`（必需）, `force`（跳过校验，排查校验器误判用） |
| `validate_plan` | 静态校验计划（不执行） | `plan`（必需） |
| `cancel` | 定向协作取消；省略目标时全量取消 | `session_id` 或 `task_name`；可选 `force` |

### 查询

| 命令 | 用途 | 关键 params |
|------|------|-------------|
| `status` | 节点状态（时间、能力、cluster_synced 等） | — |
| `list_tasks` | 已注册任务列表 | — |
| `list_peers` | 已知邻居节点 | — |
| `list_nodes` | 集群节点 | — |
| `list_sessions` | 最近会话摘要 | `limit`（默认 20） |
| `session_report` | 单会话摘要 + 事件序列 | `session_id`（必需）, `include_events` |
| `session_debug` | 查询状态、断点、暂停、单步、继续 | `session_id`、`action`、可选 `expected_revision` / `request_id` |
| `session_snapshot` | 同一游标水位的状态快照 | `session_id`、`offset`、`limit`、可选 `expected_cursor` |
| `session_payload` / `session_artifact` | 事件或二进制数据分段 | 游标或 artifact ID、`offset`、`limit` |
| `session_stream` | 旁路采集新流样本 | `session_id`、`step_id`、`port` |
| `task_run_lookup` | 查询持久化启动回执 | `run_request_id` |
| `session_events` | 有界日志游标页，供轮询与断线恢复 | `session_id`, `after=0`, `limit=100`（1—1000） |
| `session_inspect` | 事件源、服务、仲裁上下文和步骤快照 | `session_id` |
| `list_primitives` | 能力目录（原语列表） | — |
| `describe_primitive` | 单个原语 spec | `primitive_id`（必需） |

### 信号与同步

| 命令 | 用途 | 关键 params |
|------|------|-------------|
| `signal` | 手动广播信号 | `uuid`（必需，信号名/标识）, `status`（默认 true） |
| `trigger` | 广播时间同步信号（延迟后集群对齐触发） | `name`（必需）, `delay_ms`（默认 500） |
| `wait_for` | 等待某命名信号 | `name`/`signal`（必需）, `timeout_s`/`timeout_us` |
| `wait_until` | 等待某时刻 | `at_us`/`at`（绝对）或 `in`（相对时长，如 `"5s"`） |
| `distributed_barrier` | 集群屏障同步 | `name`（默认 default）, `expected`/`nodes`（期望节点数）, `timeout_s`/`timeout_us` |

### 时间与传输

| 命令 | 用途 | 关键 params |
|------|------|-------------|
| `ntp_sync` | 局域网时间同步（发起方时钟为基准） | — |
| `ntp_sync_online` | 对外部 NTP 校准后同步全集群 | `server`, `timeout_ms` |
| `call_remote_blob` | 触发跨节点 blob 传输（测试/支撑用） | `target_uuid`, `primitive`, `blob_count`, `blob_size`, `seed` |

### 跨节点文件传输

文件内容由 Daemon 分块读写并经 Zenoh 传输，CLI 提交路径和控制请求，不将完整文件放入命令帧。实际文件大小和资源约束应按部署环境核对。CLI 侧封装见 [CLI §6](cli.md)。

| 命令 | 用途 | 关键 params |
|------|------|-------------|
| `transfer_file` | 推送本地文件/目录到远端 | `local_file`, `remote_uuid`, `remote_path`, `force`, `recursive` |
| `pull_file` | 从远端拉文件/目录到本地 | `remote_uuid`, `remote_path`, `local_file`, `force`, `recursive` |
| `list_remote_dir` | 列远端单层目录（tab 补全用） | `remote_uuid`, `path` |
| `list_remote_tree` | 递归列远端目录（`-r` pull 拿清单，跳符号链接） | `remote_uuid`, `path` |

> 流式命令在同一连接上先回若干进度帧（`data.is_final==false`），再回终帧
> （`is_final==true`）——**unix socket 与 WebSocket 两种后端均支持**多帧应答。WebSocket 侧
> 把流式命令转到独立 worker 线程执行（不阻塞 lws service 线程），进度帧经会话发送队列 +
> `lws_cancel_service` 跨线程唤醒 service 线程回传；客户端断开（Ctrl+C/杀 CLI）令 emit 返回
> false → daemon 中止传输并清理临时文件。WS 客户端无固定命令超时，改用帧间空闲超时。

### 生命周期

| 命令 | 用途 |
|------|------|
| `shutdown` | 关闭 daemon |

> 权威实现见 `src/core/daemon_server.cpp` 的命令分派及各管理模块。部分命令沿用 `CommandType`，新增管理命令直接按 command 字符串分派。

---

## 4. 配置文件

daemon 启动读一个 YAML 配置。核心字段：

```yaml
node:
  manifest_path: "manifest.yaml"       # 能力声明（capabilities）；节点 UUID 从 manifest 读
  log_level: "info"

network:
  interface_ip: "auto"                 # 本机绑定 IP，四种写法（见下）
  interface_name: ""                   # 指定网卡名取 IP（interface_ip=auto 时生效）
  zenoh:
    mode: "peer"                       # peer（默认）| client（只连 connect 里的节点，不做组播发现）
    listen_port: 7447                  # Zenoh 监听端口（整数；同机多 daemon 需改）
    listen: []                         # 可选：显式监听端点（多网卡转发节点用，见下）
    connect: []                        # 主动连接的对端（跨节点填对方地址）
  link_monitor:
    enabled: true                     # 后台小包探测，全局最多每秒一次
    interval_ms: 5000                  # 同一对端最小探测间隔
    timeout_ms: 300                    # 单次超时
  file_transfer:
    window: 1                         # 默认串行；可设 2–8，旧节点自动使用 1
  visualization:
    port: 8080                         # WebSocket 可视化端口

tasks:
  config_path: "tasks.yaml"            # 任务 DAG 定义
  journal_dir: "logs/sessions"         # 会话事件落盘目录（相对配置目录解析；空串=纯内存不落盘）

extensions:
  python_primitive_dir: "primitives/python"   # Python 原语平铺目录
  cpp_primitive_dir: "primitives/cpp"          # C++ 原语（.so）目录
  primitive_distribution:
    enabled: false                    # 缺失实现时从集群获取，见 primitive-distribution.md
    max_bytes: 67108864
    max_files: 1024
    max_peers: 3
  python_home: ""
  worker_pool_size: 0                  # 0 = 动态扩容（基线 min，按需扩到 max）；>0 = 固定该数不扩容
  worker_pool_min: 1                   # 动态模式的启动基线；固定模式的 clamp 下界
  worker_pool_max: 16                  # Worker 数上限（动态扩容的天花板）
  plugins: []                          # 显式指定的 .so 插件路径列表
  environments: []                     # 命名环境（多 Python 版本/venv），见 environments.md

collaboration:                         # STSA 竞价调度（影响步骤分配到哪个节点）
  stsa_weights:                        # 五项打分权重（越大越看重该维度）
    latency: 0.3
    energy: 0.2
    semantic: 0.2
    mobility: 0.2
    reliability: 0.1
  safety:
    min_battery_soc: 0.15              # 低于此电量不接活
  bidding_window_ms: 200               # 竞价收集窗口
  silent_threshold: 0.0                # 低于此分不出价（静默）

security:                              # 集群认证（多节点部署需配）
  cluster_secret: "<your-cluster-secret>"  # 集群共享密钥；生产环境必须设置，勿用默认值
  token_ttl_seconds: 3600              # 令牌有效期
  ca_cert: "../certs/ca.crt"           # CA 证书（相对配置目录解析）
  node_cert: "../certs/node.crt"
  node_key: "../certs/node.key"

time_sync:                             # 自动定时时间同步（区别于手动 ntp_sync 命令）
  enabled: false
  ntp_server: "pool.ntp.org"
  sync_interval_s: 300                 # 同步周期
  request_timeout_ms: 3000             # 单次授时超时

daemon:
  socket_path: "/tmp/r2r_daemon.sock"  # Unix socket 路径

logging:
  level: "info"
  file: "daemon.log"

hardware:
  cpu_limit: 80.0
  memory_limit: 4096
```

- **Worker 池支持运行时动态扩容**。为什么需要：并发步骤是真并发派发的，每个执行中的
  步骤占用一个 Worker；而**常驻步骤（任务里标 `background`，`execute()` 不返回）会永久
  占用一个 Worker 直到被取消**。若一个任务并发的（常驻）步骤数超过池大小，超出的步骤
  会拿不到 Worker（既非报错也非降级，表现为静默卡住）。三个字段决定池的伸缩行为：
  - `worker_pool_size = 0`（默认）→ **动态模式**：启动只 fork `worker_pool_min` 个
    （基线），运行时某步骤取不到空闲 Worker 且未达上限时**按需 fork** 到
    `worker_pool_max`。进程按并发需求扩容，超出基线的空闲 Worker 按回收策略释放，
    使实际进程数量随任务负载调整。
  - `worker_pool_size > 0`（或环境变量 `R2R_WORKER_COUNT`/`R2R_PROCESS_POOL_SIZE`）→
    **固定池**：启动 fork 该数、运行期恒定、不扩容（clamp 到 `[min, max]`）。用户明确
    要固定池大小时用它，行为与旧版一致。

  说明：动态扩容**只扩不缩**（v1）——扩上去的 Worker 用完留在池里复用，不做空闲回收，
  故内存峰值仍可能达到 max，但只在真正高并发时才发生。Worker 崩溃后不自动补（池会缩水
  直到工程重载重建）；运行时 fork 已做 async-signal-safe 改造（子进程 exec 前不碰 malloc），
  故多线程运行期扩容安全。

  **`worker_pool_max` 必须 ≥ 单个任务可能并发的（常驻）步骤数**，否则超出的步骤会饥饿
  （无限等待 Worker）。它是「并发上限」，也决定内存峰值（每个 Worker 常驻一个 Python
  解释器，约 30 MB）。要在**多节点**分摊并发压力，用 role/requirements 把步骤分散到不同
  节点——注意**跨节点竞价不感知目标节点的池余量**，故每个节点都要按自己可能承接的并发
  常驻步骤数各自配足 `worker_pool_max`。
- `network.interface_ip` 决定本机绑定 IP，**四种写法**：
  - `"auto"` / `"0.0.0.0"` / 空 → 自动探测（按网卡名 eth/en 优先、docker 降权打分选）。
    此时若配了 `interface_name`，优先按该网卡取 IP，取不到再回落自动探测。
  - 具体 IP（如 `"192.0.2.10"`）→ 原样用。**DHCP 环境慎用**：租约变了 IP 就失效。
  - **CIDR 网段**（如 `"192.0.2.0/24"`）→ 在该网段内挑本机 IP。**DHCP 推荐**：IP 会变
    但网段不变，配置稳定。**未匹配到本机 IP 或格式非法时 daemon 拒绝启动**（不静默回落，
    确保多机集群绑定正确网段并保持节点连通）。
- `network.zenoh.listen` 显式列出监听端点，元素写裸 IP（补 `listen_port`）或完整端点
  `tcp/IP:端口`。不写时只在 `interface_ip:listen_port` 一个地址上监听（旧行为）。
  **多网卡转发节点必须用它**：例如算力设备一口接机器人有线网、一口接 WiFi，两口都要监听。
  `interface_ip` 仍决定心跳上报地址和 Worker 回连地址，**必须出现在 `listen` 里**，
  否则 daemon 拒绝启动。拓扑与完整配置见
  [机器人经算力设备接入集群](security-and-grouping.md#4-机器人经算力设备接入集群网关拓扑)。
- `manifest_path` 里声明节点的 capabilities（每个带 `implementations`/`profiles`），
  与原语装饰器 `name`、任务 `action` 三处对应。见
  [原语定义与生命周期](../primitives/primitive-basics.md#4-发现与注册daemon-启动时)。
- `tasks.config_path` 里是任务 DAG（steps + waits + inputs/outputs）。字段全集见
  [任务编排](../tasks/step-graphs.md)；依赖语义见 [信号与同步](../primitives/signals-and-sync.md)，
  数据通道见 [数据通信](../data-communication/README.md)。
- `tasks.journal_dir` 控制会话事件是否落盘——非空则每个会话的事件序列写入该目录
  （供 `session_report` 事后归因），空串则纯内存、daemon 退出即丢。
- `collaboration` 影响分布式调度：`stsa_weights` 调竞价打分偏好，`safety.min_battery_soc`
  设接活的电量门槛。单机跑用默认值即可，多机器人集群按机队特性调。
- `security` 在多节点集群里做节点认证。单机开发可省略此节（走内置默认）；多节点部署
  必须设置 `cluster_secret` 并配好证书，勿用默认密钥。证书路径相对配置目录解析。
- `time_sync.enabled=true` 时 daemon 按 `sync_interval_s` 自动对齐集群时钟（等价于定时跑
  `ntp_sync_online`）；关闭时通过 `ntp_sync` 命令手动执行，见 §3。

### 环境变量（可选，启动前设）

Python 原语一律在 Worker 子进程执行（无条件，已无单进程模式开关）。以下变量可选：

```bash
export R2R_PROCESS_POOL_SIZE=4                         # 固定 Worker 数、不扩容（覆盖 worker_pool_size；不设则默认动态扩容 min→max）
export R2R_PYTHON_SDK_DIR="<repo>/r2r/python_sdk/r2r"  # 指定 Python SDK 搜索位置
# LD_LIBRARY_PATH 一般不用设（RUNPATH 已烧进二进制）；仅当 ldd 报缺库时再加：
# export LD_LIBRARY_PATH="<repo>/r2r/build/lib:$LD_LIBRARY_PATH"   # libzenohc 等
```

---

## 5. 节点身份与工程加载

### 节点身份 = `<工程 uuid>@<机器后缀>`

节点在集群里的唯一标识由**两部分**组成，各有独立来源：

- **前缀 = 工程 uuid**：来自当前加载工程的 `manifest.uuid`（如 `my_robot_node`）。
- **后缀 = 机器 id**：daemon 首次启动时在**机器本地**生成的 8 位 hex（如 `3348b0f5`），
  存于 `~/.config/r2r/machine_id`（`$XDG_CONFIG_HOME/r2r/machine_id`，可用
  `R2R_MACHINE_ID_FILE` 覆盖），重启不变。

最终身份形如 `my_robot_node@3348b0f5`，出现在 `status`/`list nodes`、Zenoh key、日志里。

**为什么要机器后缀**：工程（含 `manifest.uuid`）会随 `project export/import` 整体迁移，
同一工程部署到多台机器时 uuid 完全相同 —— 若无后缀，心跳自过滤会把对方当自己丢弃，
两机互相隐身、集群组不起来。后缀由每台机器本地生成、**不随工程迁移**，从而保证同一
工程在 N 台机器上各自唯一。后缀稳定（不像 ip 会因换网变），故也不影响跨节点 RPC 寻址。

### 当前工程的记忆与自动加载

daemon **记住上次经 CLI 加载的工程**，下次启动自动恢复：

- `project load <工程>`（运行时，见 [CLI](cli.md)）成功后，把工程 config 路径写入
  **机器全局**状态文件 `~/.local/state/r2r/current_project.json`（`$XDG_STATE_HOME/r2r/…`，
  可用 `R2R_STATE_FILE` 覆盖）。
- 下次 daemon 启动时，**state 记住的工程无条件优先**：无论命令行传了什么 config（包括
  `run.sh` 默认的占位 `r2r_config.yaml`），只要 state 里有有效工程就用它起 —— 身份从该
  工程 manifest 确立。命令行 config 在「state 无有效工程」时作为启动配置；两者均缺省时以空态启动
  （合法零能力节点，提示用 `project load` 挂载工程）。
- **换工程使用 `project load` 更新 state**，后续启动按 state 记录恢复工程。
- **只有运行时 `project load` 才更新 state**；启动时的自动加载与占位配置保持 state 不变，
  当前工程记录由显式加载操作管理。

> 解析优先级一句话：**state 记住的工程 > 命令行 config > 空态**。state 只记 config 路径
> （不记 uuid）—— 身份永远从「要起的那个工程的 manifest + 本机后缀」重新确立，不会被
> 上次运行固化的旧身份锁死。

> 同机多 daemon 是罕见场景：state 与 machine_id 都是**机器全局一份**（单主 daemon 语义）。
> 真要同机跑多个，用 `R2R_STATE_FILE` / `R2R_MACHINE_ID_FILE` 环境变量各自区分。

---

## 6. 路径解析规则

**所有配置中的相对路径均相对配置文件所在目录解析**：

- 相对路径 → 相对该 YAML 所在目录
- 绝对路径 → 原样使用
- `${R2R_ROOT}/…` → 展开该环境变量（未设则回落配置文件目录）

写配置用相对路径，别硬编码 `/home/...`。排查路径问题先看 daemon 启动的
`[Config]` 日志，它打印所有路径解析后的绝对值并对缺失项告警。

---

## 7. 端口与清理约定

- Zenoh 默认 7447；同机跑多个 daemon 要各配不同 `listen` 端口 + 不同
  `socket_path`。
- 每次测试使用独立的端口、Socket 和状态目录，记录本次启动的 Daemon PID。
  结束时在对应终端按 Ctrl+C，自动测试则向自己启动的进程发送 SIGTERM 并等待退出；
  确认退出后再清理本次 Socket。隔离方法见[原语测试与调试](../primitives/testing-and-debugging.md)。

### 通道抓包接口

Daemon `channel_capture` 提供 `channels/start/list/status/stop/read/data/export/download/delete`，Unix Socket 与 WebSocket 使用同一协议并鉴权。SDK `SessionClient.capture_*`、CLI `r2r capture` 和 Studio「运行状态 → 通道抓包」接入同一生命周期，记录不占用业务消费者队列。时间对齐、存储格式、Blob 可用性和分段导出契约见[数据通道抓包](../../../r2r/docs/developer/channel-capture.md)。


---

**返回**：[系统架构总览](README.md) · [部件职责](components.md) · [执行流程](execution-flow.md)

## 跨网段链路快照

`network_status` 返回 `r2r.network.v1` 缓存快照，CLI 使用 `r2r network [status] [--json]`，Python SDK 使用 `DaemonClient.network_status()`。快照包含本地端点配置、后台探测预算、对端支持情况及带来源和时效的 RTT、抖动、RPC 探测失败比例、文件实测吞吐。未知和过期指标为 `null`。启用本地认证时需要 token。查询不触发新的探测。详细配置与部署见 [跨网段协作与链路诊断](../../../r2r/docs/developer/networking.md)。
