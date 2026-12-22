# 在线调试与执行追踪

Studio 使用 Daemon 管理协议控制任务。Python SDK 的 `TaskClient` 与 `SessionClient` 提供相同入口。调试以调度节点为边界，覆盖 Python、Native 和任务服务调用；暂停与单步控制新的执行准入，执行中的原语遵循原有取消和超时语义。

## 会话启动与控制

```python
from r2r import TaskClient, SessionClient

connection = dict(socket_path='/tmp/r2r_daemon.sock')
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)
run_id = 'studio-run-001'  # 在发送前保存，响应丢失后复用
run = tasks.run('reception', run_request_id=run_id, debug={
    'start_paused': True,
    'breakpoints': ['recognize', 'deliver'],
    'capture_inputs': True,
    'capture_blobs': False,
})
sid = run['session_id']
state = sessions.debug(sid)
sessions.step(sid, request_id='step-001', expected=state)
sessions.pause(sid)
sessions.resume(sid)
sessions.breakpoints(sid, ['deliver'])
```

省略 `debug` 时使用普通模式；`debug={}` 显式开启调试并立即执行。调试选项只接受上例中的四个字段。`capture_inputs` 和 `capture_blobs` 默认关闭，完整定义及编译结构在调试模式保存。普通执行不创建调试器，不复制绑定输入，不采集 Blob，也不镜像流。

| 状态 | 含义 |
| --- | --- |
| `RUNNING` | 可启动满足依赖的节点 |
| `PAUSING` | 停止新节点准入，已准入节点尚未结束 |
| `PAUSED` | 无在途可执行节点，可单步 |
| `STEPPING` | 已授予一个可执行节点名额，等待该节点结算 |
| `CLOSED` | 会话结束或 Daemon 重启，保留历史供查看 |
| `UNAVAILABLE` | 普通会话未启用调试，且日志中没有可用调试状态；`enabled=false` |

断点匹配运行时 `step_id`，也匹配编译记录中的 `definition_id`。组合内部节点生成新实例 ID，定义断点可命中每次实例化。直接仲裁决策的定义 ID 为 `arbitration:<scope>`，例如根作用域的 `arbitration:task`。断点在节点启动前触发。多个并发节点已在途时，命中断点进入 `PAUSING`，待在途节点结束才进入 `PAUSED`。

单步默认选择当前就绪队列中字典序最小的可执行节点，可用 `step_id` 指定就绪节点。单步包含该节点原有的重试。组合与分组负责展开结构，不消耗叶节点的单步名额；服务拥有者继续初始化和维持心跳，其业务请求仍受调试准入控制。组合结构本身的断点暂停展开，继续或单步跨过该结构后，再控制内部叶节点。

暂停期间，组合、仲裁和 foreach 的会话级调度预算停止计时；已启动原语与服务请求的超时继续有效。暂停不会冻结 Python 指令或硬件动作。需要终止在途动作时使用 `cancel()`，设备是否停止继续以控制器回执和 `stop_confirmation` 为准。

启用调试时，控制响应携带单调递增的 `revision`。需要并发保护时传入 `expected`，冲突返回 `DEBUG_REVISION_CONFLICT`。SDK 为每次控制生成 `request_id`；响应丢失后可以复用自己保存的 ID 和原参数。调试器保留最近 128 个控制回执，相同 ID 的不同内容返回 `DEBUG_REQUEST_CONFLICT`。这是一项有界会话内去重能力，超出窗口后应重新查询状态，再使用新 ID。断点最多 1024 个，每个 ID 的 UTF-8 编码最多 256 字节。调试控制的 `params.request_id` 接受最多 128 个 ASCII 字母、数字、下划线或连字符；原始协议省略或传空串时不保存控制去重回执，SDK 默认自动生成非空 ID。

## 状态快照与断线恢复

```python
snapshot = sessions.snapshot(sid, include_runtime=True)
cursor = snapshot['cursor']
collections = {key: list(snapshot[key]) for key in ('steps', 'structure', 'details')}
while snapshot['has_more']:
    snapshot = sessions.snapshot(sid, offset=snapshot['next_offset'],
                                 expected_cursor=cursor)
    for key in collections:
        collections[key].extend(snapshot[key])
# 如遇 SNAPSHOT_CHANGED，重新收集快照；收集完毕后从同一水位继续。
for page in sessions.watch(sid, after=cursor):
    for event in page['events']:
        print(event['journal_cursor'], event['step_id'], event['status'])
```

`snapshot()` 返回同一 journal 锁内的状态和游标，包含不可变执行定义、计划摘要、注册表 revision、步骤状态、编译结构、最近绑定输入与数据引用、调试状态。实际就绪队列、未满足信号和运行中节点位于可选 `runtime` 中，该字段是随后读取的运行时观测，使用独立的 `observed_at_us`。

快照的 `steps`、`structure`、`details` 三个集合共用 `offset`、`limit`（1..1000）以及 `expected_cursor` 分页，每页各取对应区间，集合结束后返回空数组。`total_steps`、`total_structure`、`total_details` 分别给出集合总数。后续页应固定首次游标；状态变化时返回 `SNAPSHOT_CHANGED`，调用方重新取页。默认每个集合每页最多 100 条记录；应持续读取到 `has_more=false`。超过响应预算时返回 `PAGE_TOO_LARGE`。正常任务在查询时重建状态，调试任务维护独立投影，最近 2000 条事件的内存淘汰不会删除早期步骤状态。开启 journal 持久化时，旧事件按需从 JSONL 回读；文件损坏或未持久化的淘汰区间明确返回 `gap=true`。

重启后 `list()` 能发现历史 JSONL。没有记录终态的旧运行返回 `INTERRUPTED`，不会自动恢复业务动作。历史调试状态返回 `CLOSED`。`StepClient.get()` 继续表示实例生命周期；任务执行状态以 session snapshot 和调度事件为准。

完整定义是启动时捕获的计划和参数，`plan_digest` 使用排序 JSON 键的 UTF-8 序列化内容计算 SHA-256，`digest_format` 标示其算法。它用于识别执行定义，不是已加载模型或二进制的证明。常见凭据字段在调试结构化载荷中脱敏；自由文本日志和二进制样本由原语作者控制。

## 输入、结果与数据读取

`capture_inputs=True` 时，`INPUT_RESOLVED` 保存调度器绑定后的输入，`TASK_INPUT` 保存进入仲裁队列的事件。`inspect(include_data=True)` 按需返回各数据来源的有界最新样本。`SERVICE_ADMITTED` 记录服务实例和 generation；日志携带调用、父调用、批次、重试次数及可用的实例身份。编译记录包含运行时步骤到定义的映射。

事件页对单条超过 1 MiB 的记录返回 `payload_ref`。快照中超过 64 KiB 的记录也改为引用，定义引用带 `/result` 指针。通过 `payload()` 分段读取完整事件的 UTF-8 JSON：

```python
import json
chunks, offset = [], 0
while True:
    part = sessions.payload(sid, event_cursor, offset=offset)
    chunks.append(bytes.fromhex(part['data']))
    offset = part['next_offset']
    if not part['has_more']:
        break
value = json.loads(b''.join(chunks))
```

分段响应固定使用 hex，每次最多读取 128 KiB 原始字节。`capture_blobs=True` 时输出 Blob 保存到 journal 的内容寻址目录，事件 `ARTIFACTS` 提供 SHA-256、字节数、端口、形状和节点；单个 Blob 最大采集 128 MiB，超限或存储失败返回明确的 `available=false`。`artifact(artifact_id, offset, limit)` 读取二进制分段，历史会话结束后仍可使用。远端引用应连接其 `node_uid` 对应的 Daemon 读取。

`stream_sample(sid, step_id, port, timeout_ms=1000, max_bytes=65536)` 按需旁路采集一条新的输出样本，不消费业务输入队列。超时范围 1..5000 毫秒，大小上限 1 MiB；结果保存为 artifact。Python 与 Native SHM 流仅在调试会话使用镜像 writer，普通 writer 保持原路径。镜像最多发送 1 MiB；达到上限时 `capture_limit_reached=true`，接收截断时 `truncated=true`。无新样本时返回 `no_sample_in_window`。流采样用于实时观测，不承担全帧录制。多个通道的持续有界抓取、公共时间轴、持久化与导出见[数据通道抓包](channel-capture.md)。

## 实时通知与分布式追踪

默认 Daemon 将带 `journal_cursor` 的任务更新通过 WebSocket `task_update` 推送。`task_log` 保持兼容。调试定义、输入及采样等私有载荷的通知只包含引用，完整内容由鉴权查询获取。连接需先用有效令牌发送命令，所有管理命令仍逐次鉴权。

实时通知与原语日志通道采用有界队列。慢客户端可能错过推送，可靠状态恢复使用 `snapshot()` 加游标页。`logs(after, limit)` 从同一 journal 游标页过滤 `LOG`，即使当前页无日志也应推进 `next_cursor`。`coverage=debug_sessions_only` 表示仅显式调试会话收集到达 Daemon 的结构化日志；原语日志的传输通道仍是尽力投递，不能用日志缺失证明某动作未执行。

跨节点调试限于运行时支持的有限 `graph_version: 2` 任务。协调器持有就绪队列并逐个准入远端叶节点；不兼容的图或执行器在启动阶段拒绝；派发前使用 `debug_probe` 确认执行器支持 `session_debug: 1`，仅支持旧 graph-v2 的节点也会被拒绝。远端实际 RUNNING、RETRYING、绑定输入和数据引用经控制 RPC 汇入协调器；终态耗时及 attempt 使用执行器测量值。大载荷返回执行节点的引用。仲裁、组合服务与设备作用域继续遵循现有的本节点部署约束。

## 启动回执与性能边界

`run_request_id` 为可选的持久化启动身份，格式为 1..128 个字母、数字、下划线或连字符。使用它必须配置 journal 目录。SQLite 以 `synchronous=FULL` 在执行前持久化 `RESERVED` 回执，正常完成启动后改为 `STARTED` 或 `FAILED`。相同 ID 和相同任务、参数、调试选项只返回原会话，不再次执行。不同内容返回 `RUN_REQUEST_CONFLICT`。注册表更新不改变原回执。

响应丢失或重启后使用 `tasks.lookup_run(run_id)`。若只保存了 `RESERVED`，表示启动是否发生尚不能确认；该 ID 仍不会重放动作。需要结合原会话历史判断。未提供 `run_request_id` 的普通调用沿用原来的启动路径，无新增 SQLite 写入。

普通会话只承担可空调试器判断和轻量去重计数。完整投影、定义哈希、输入副本、Blob 存储、SHM 镜像与调试事件均按会话显式启用。SDK 不自动重试控制或业务操作。事件追加对照基准及执行方式见 [性能验证记录](debugging-performance.md)。
