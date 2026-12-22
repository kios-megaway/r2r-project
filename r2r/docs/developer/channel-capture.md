# 数据通道抓包

数据通道抓包用于调试会话中的一个或多个输出流。采集端独立订阅 Zenoh 流，SHM 流由调试 Worker 按通道镜像，不消费业务输入队列。普通会话不能开启抓包，运行时不会为其创建镜像队列、发送线程或采集文件。

## SDK

```python
from r2r import SessionClient
from r2r.capture import align_records

sessions = SessionClient(socket_path='/tmp/r2r_daemon.sock', timeout=30)
available = sessions.capture_channels(session_id)
recording = sessions.capture_start(
    session_id,
    [{'step_id': 'camera', 'port': 'frames'},
     {'step_id': 'detector', 'port': 'objects'}],
    duration_ms=10000, max_hz=30,
    max_sample_bytes=1048576, max_storage_bytes=64 * 1024 * 1024,
)
capture_id = recording['capture_id']
# 任务继续执行；如果先以 start_paused 启动，应在订阅建立后继续任务。
sessions.resume(session_id)
state = sessions.capture_status(capture_id)
state = sessions.capture_stop(capture_id)  # 停止接收并排空已入队帧，可重复调用

records, cursor = [], 0
while True:
    page = sessions.capture_read(capture_id, after=cursor)
    records.extend(page['records'])
    cursor = page['next_cursor']
    if not page['has_more']:
        break
aligned = align_records(records, reference_channel=0, tolerance_ns=5_000_000,
                        channel_ids=range(len(recording['channels'])))
sessions.capture_export(capture_id, 'capture.tar')
```

`capture_list(session_id=...)` 查询历史记录，`capture_data(capture_id, offset=..., limit=...)` 读取数据文件分段，`capture_delete(capture_id)` 删除已结束的记录及导出文件。启用本地鉴权时必须传入 Daemon token。同步 SDK 的 `capture_export` 支持路径或二进制 writer：路径采用同目录临时文件，完成大小与 SHA-256 校验后安装，不覆盖已有文件；writer 由调用方管理，失败时可能已收到部分字节。

异步 WebSocket 客户端 `llm_agent.daemon_client.DaemonClient.channel_capture(action, **params)` 使用相同协议。启动请求不自动重试；响应丢失时先按会话查询 `list`，不要直接重启抓取。

## 命令与 Studio

```bash
r2r capture channels SESSION
r2r capture start SESSION --channel camera:frames --channel detector:objects \
  --duration-ms 10000 --max-hz 30 --sample-bytes 1048576 --max-bytes 67108864
r2r capture list --session SESSION
r2r capture status CAPTURE_ID
r2r capture read CAPTURE_ID --after 0 --limit 100
r2r capture stop CAPTURE_ID
r2r capture export CAPTURE_ID --out capture.tar
r2r capture delete CAPTURE_ID
```

这些命令支持 CLI 现有的 Unix Socket、WebSocket 和 `--json` 选项。导出按最多 128 KiB 的二进制分段传输，文件在客户端创建，不能通过接口指定 Daemon 写入任意目录。

Studio 在「运行状态 → 通道抓包」提供会话和多通道选择、时长／频率／容量限制、历史记录、停止落盘、样本分页、hex 预览、当前页时间对齐和 TAR 导出。面板不轮询；点击读取记录刷新，关闭面板不结束抓包，Daemon 仍按上限自动停止。可关联从 SDK 以调试模式启动的会话，现有普通启动入口不会隐式启用调试。浏览器下载限制为 64 MiB，较大记录使用 CLI 或 SDK 流式下载。

## 时间对齐

每个抓取记录只有一个采集端。所有通道记录同一 `steady_clock` 的 `received_offset_ns`，相对起点不会受系统校时影响。`started_unix_ns` 用于关联日历时间，`options` 记录采集节点和启动时的集群／NTP 同步状态。源端 R2RM 帧的 `source_sequence`、`source_stamp_ns` 和 SHM 镜像的 `producer_unix_ns` 独立保留；对应 `_decimal` 字段保存十进制字符串，供 JavaScript 等环境避免 64 位纳秒时间戳精度损失。

SDK `align_records` 按参考通道逐帧选择容差内最近且尚未使用的其他通道帧，返回带符号 `delta_ns` 和明确的缺失值，不插值、不复用帧。对齐依据是接收时间，网络延迟、调度延迟和 SHM 异步镜像延迟仍然存在，不能把它当成跨设备曝光同步。需要采集时间对齐时，应由生产者提供可验证的公共时间基准。跨记录、跨 Daemon 的单调时间不能直接比较。

`cursor` 标记采集文件顺序，`received_offset_ns` 表示回调入口时间；并发到达的帧可能按不同顺序入队，分析时按时间与游标排序。先建立全部订阅，再公布公共起点；动态发现和镜像租约传播期间仍可能错过最初帧。

## 存储与导出格式

记录位于 `tasks.journal_dir/captures/<capture_id>/`，目录权限为 0700，ID 为随机 128 位十六进制字符串。记录包含：

- `manifest.json`：版本 `r2r.capture.v1`、会话、通道、时钟口径、限制、状态、计数及数据文件 SHA-256。
- `index.jsonl`：每帧游标、通道、时间戳、原始／保存长度、截断标记、数据文件偏移、样本 SHA-256 和 Blob 可用性。
- `data.bin`：按索引偏移拼接的原始帧字节，不做隐式解码或有损转换。
- `blobs/<sha256>.bin`：成功拉取并校验的外置 R2RM Blob，内容寻址去重。默认启用，`capture_blobs=False` 可关闭。

外置 Blob 在后台读取，单个最多 8 MiB、每帧引用的总等待预算 200 ms，并受总存储上限约束。来源过期、超限、截断导致引用表不完整或校验失败时，索引记录原因，不把未获取的数据标成可用。停止阶段不再启动新的 Blob 拉取。

`capture_export` 为已结束的记录生成标准 TAR，包含上述文件及 Blob。TAR 本身的 SHA-256 通过导出响应提供，SDK、CLI 和 Studio 校验后才把文件作为完整下载交付。导出不会把整个记录加载进 Daemon 内存。原始文件和 TAR 分别占磁盘空间，删除记录时一并清理。

## 限制与故障处理

默认每次 10 秒、每通道最多 30 Hz、每帧保存 64 KiB、数据与索引及 Blob 合计 64 MiB。可配置范围：1–16 个通道、时长 1 ms–1 小时、1–1000 Hz、每帧最多 1 MiB、存储最多 1 GiB、最多 100 万帧。每个 Daemon 同时最多四次抓取；接收队列最多 512 帧且受字节预算约束，默认 4 MiB、最大 16 MiB。SHM 镜像发送队列每通道最多八帧／2 MiB。

采集目录使用 4 GiB 的准入预算，并为正在采集的记录和 TAR 预留上限空间；空间不足拒绝新抓取，不自动删除历史记录。其他进程消耗磁盘仍可能使写入失败，此时记录转为 `FAILED`，业务任务继续。

达到时长或存储／帧数上限后停止；`STOPPED` 表示排空队列、关闭并同步数据文件、完成清单。后台收尾期间状态为 `FINALIZING`。Daemon 异常退出后，首次读取旧 `RUNNING` 或 `FINALIZING` 记录时会校验完整索引行及其数据范围，裁掉不完整索引与未被引用的数据尾部，重算帧数、各通道记录数和文件校验和，再标记为 `INTERRUPTED`。已保存的有效部分可以继续读取、导出；采集不会自动恢复，异常退出前尚未写入检查点的丢弃计数可能无法恢复。

`rate_limited`、`queue_dropped`、`callback_contention_dropped`、`storage_limit_dropped` 和 `mirror_sequence_gaps` 区分已观测的限流和丢弃。镜像序列重置计数 `mirror_sequence_resets` 标记生产者重启或序列回退。序列缺口不覆盖首次订阅前或最后一个样本后的损失，Zenoh 也可能在到达采集回调前丢帧，计数不是端到端无损保证。抓包是有界的尽力采集，不是全帧录像协议。

## 执行开销

普通 Writer 和 Native 普通 host 回调保留原路径，无逐帧抓包分支。调试 SHM Writer 只将启用租约的通道样本放入有界队列；加密和 Zenoh 发布由独立发送线程执行，落盘、Blob 拉取、校验与导出在采集端后台执行。队列拥塞优先丢弃抓包样本，不等待磁盘或慢客户端。租约定期续期，停止后撤销，采集端失联则自动过期。

启用采集仍有必要的有界复制、后台 CPU、网络和磁盘开销，不承诺绝对零开销。验证脚本为 `tests/performance/benchmark_channel_capture.py`，可对比普通、调试未抓取、调试抓取三种模式。

## 验证记录

本地双 Worker、双 SHM 通道基准以 4 KiB 帧执行每步 400 次写入，穿插固定 CPU 工作。每种模式预热两轮，再交错测量 12 轮，主动采集上限为每通道 30 Hz。普通／调试未抓取／调试抓取的原语中位耗时分别为 451.60／447.15／449.47 ms，观测总耗时分别为 632.41／624.68／635.44 ms。每轮抓取保存 18–23 帧。该样本未出现可辨识的执行退化，仅代表当前主机和负载；不是所有吞吐、帧大小及存储设备的性能保证。观测总耗时包含完成状态查询和抓取收尾，各模式不用于精确比较调度启动延迟。
