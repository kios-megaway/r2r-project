# 运行资源监控

Daemon 的 `resource_snapshot` 返回节点、Daemon 进程、Worker 和活动会话步骤的资源快照，包含 CPU、RSS、线程数、磁盘 I/O，以及驱动支持的 GPU 和显存指标。只有收到请求才进行采集。同一节点的采样间隔至少为 1 秒，Studio、CLI 和 SDK 共享采样结果。

```bash
r2r top
r2r top --once --json
r2r top --steps --session SESSION_ID --sort memory
r2r top --node NODE_UID --gpu
```

按 `s` 切换 Worker 和步骤视图。`c` 和 `m` 分别按 CPU 和 RSS 排序，`g` 切换 GPU 指标，`j/k` 滚动，`n/p` 翻页。`q` 和 `Ctrl-C` 退出监控，任务继续执行。`htop` 是 `top` 的别名。输出重定向到文件或管道时，CLI 返回一次快照。

Studio 在「运行状态 → 连接运行时 → 资源监控」中提供同样的指标。支持按会话、步骤、节点筛选，面板可见时每 1.5 秒刷新。收起面板、断开连接或离开浏览器标签页会暂停请求。

## SDK 与管理协议

```python
from r2r import DaemonClient

client = DaemonClient(socket_path='/tmp/r2r_daemon.sock')
snapshot = client.resource_snapshot(session_id='session-id', limit=100)
```

同一命令可通过 Unix Socket 和 WebSocket 调用。请求参数 `session_id`、`step_id`、`node_uid` 均可省略。`offset` 和 `limit` 用于翻页查看步骤，默认返回最多 256 步，每页最多 1000 步。启用 Daemon 本地鉴权后，管理调用需要有效令牌。使用 `node_uid` 通过 Zenoh 查询开启了本地鉴权的远端节点时，该节点还需要启用集群鉴权。

响应数据的 `schema_version` 为 `r2r.runtime.resources.v1`。`sampled_at_us`、`sequence`、`age_ms` 和 `cached` 标明进程采样的时间与缓存状态。`steps_total`、`steps_offset`、`steps_limit` 和 `steps_truncated` 用于翻页。步骤状态来自查询时的调度状态，资源来自附有采样时间的进程快照。

## 指标口径

- 进程 CPU 以单核 100% 计，节点 CPU 以整机 100% 计。CPU 和 I/O 速率基于连续采样的计数差。首次采样、PID 复用或采样间隔过长时，这些字段为 `null`。
- RSS 是 Worker 进程的驻留内存，包含解释器、模型缓存及共享映射。磁盘 I/O 为内核按进程记账的读写数据量。
- 步骤以 session/step 归属关联 Worker。归属发生变化的采样区间不计算步骤级速率。内置步骤和控制步骤共享 Daemon 进程，步骤级指标为 `null`。驻留式模型与外部进程的资源按其所在进程统计。短步骤可能在两个样本之间完成。
- GPU 指标使用可选 NVIDIA NVML，构建机需要 NVML 头文件，部署机需要对应驱动。驱动未提供的指标为 `null`。多 GPU 的 Worker GPU 利用率和显存按设备累加。

## 执行开销

进程和 GPU 数据读取在调度锁之外执行。资源样本保存在内存，监控关闭时任务执行路径无需调用采样器。快照不会增加任务事件日志或集群心跳内容。

```bash
python3 tests/performance/benchmark_runtime_resources.py --build build-e2e
```

脚本启动隔离 Daemon 和一个真实 Worker，执行单步 CPU 任务。每种模式执行 16 次。监控关闭和开启时，原语中位耗时分别为 528.3 ms 和 529.4 ms，端到端中位耗时分别为 536.9 ms 和 536.6 ms。新样本采集耗时 206–247 μs。测试环境未提供可用 NVML GPU 指标。
