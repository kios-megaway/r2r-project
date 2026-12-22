# 跨网段协作与链路诊断

R2R 使用 Zenoh 传递发现、竞价、任务派发、信号、数据流、Blob 和文件。节点身份由 UUID 确定。原语继续使用已有的端口和调用接口，网络部署由 daemon 配置完成。

Daemon 内部的 Python Worker 使用 Zenoh `client` 会话，经所属 Daemon 路由通信，独立于工程的节点 `peer/client` 选择。Worker 通过显式端点接入，关闭独立的组播与 gossip 发现；跨节点发现和路由继续由 Daemon 负责，原语的 pub/sub 和数据流接口保持不变。

## 网络接入

不同子网已有 IP 路由时，在 `network.zenoh.connect` 填入对端可达地址，并开放对应 TCP 监听端口。跨网段和多网卡部署使用显式连接。

机器人只有本地私网时，可采用以下拓扑：

```text
机器人 A(client) → 算力 B(peer) ↔ 算力 C(peer) ← 机器人 D(client)
10.10.1.2        10.10.1.1       10.10.1.1        10.10.1.2
                 192.168.50.2    192.168.50.3
```

机器人连接本地算力设备的有线地址，算力设备监听有线、无线两个地址，并通过无线侧显式连接。两侧机器人可以使用相同私网 IP；两台算力设备之间需要可达的连接。这个拓扑通过应用层转发工作，无需开启机器人私网之间的 IP 转发。

机器人配置：

```yaml
network:
  interface_ip: "10.10.1.2"
  zenoh:
    mode: "client"
    connect: ["tcp/10.10.1.1:7447"]
```

算力 B 配置：

```yaml
network:
  interface_ip: "192.168.50.2"
  zenoh:
    mode: "peer"
    listen: ["10.10.1.1", "192.168.50.2"]
    connect: ["tcp/192.168.50.3:7447"]
```

算力 C 的地址对应改为 `192.168.50.3`，同样监听两个网口。B 已主动连接 C 时，C 的 `connect` 可以为空。显式监听列表需要包含 `interface_ip`，本机 Worker 通过该地址连接所属 daemon。同机、单生产者单消费者的数据通道继续使用共享内存。

跨公网可使用 VPN 提供可达地址，或让各站点主动连接独立部署的 Zenoh router。使用与运行时兼容的 Zenoh 版本；当前依赖为 0.11 系列。一个共享 router 可以承接各站点的出向 TCP 连接，因此机器人侧无需配置入向端口映射。独立 router 的配置示意：

```json5
{
  mode: "router",
  listen: { endpoints: ["tcp/0.0.0.0:7447"] },
  scouting: { multicast: { enabled: false } }
}
```

各站点 daemon 配置 `mode: client`，`connect` 指向该 router 的可达地址。router 是独立进程，R2R daemon 的模式为 `peer` 或 `client`；填写 `router` 会在配置加载时明确报错。R2R 没有 STUN/TURN 打洞和自动公网中继服务。实际部署沿用集群共享密钥、RPC 认证和载荷加密配置。

这里的转发覆盖 R2R/Zenoh 业务。原语自行建立的 HTTP、裸 TCP 和原生 ROS/DDS 连接需要对应路由或桥接。单网关停机时，其下游设备保留本地任务能力，跨网关调用等待连接恢复。外部 router、跨公网和实际无线漫游需要按现场网络单独验证。

## 查询接口

```bash
r2r network
r2r network status --json
r2r list peers
```

`network_status` 命令通过 daemon 的 Unix Socket 和 WebSocket 返回相同的 `r2r.network.v1` 快照。Studio 的 runtime bridge 提供 `network` 命令，参数为空对象。启用本地接入认证时，查询需要相应 token。

```python
from r2r.management import DaemonClient

client = DaemonClient(socket_path="/tmp/r2r_daemon.sock")
status = client.network_status()
for peer in status["peers"]:
    print(peer["uuid"], peer["probe_supported"], peer["link"])
```

异步 WebSocket 客户端同样提供 `network_status()`。查询读取缓存，重复刷新不会触发新的探测。

快照包含本节点 UUID、模式、上报地址、配置的监听/连接端点、文件窗口、后台探测配置及在线节点的链路指标。端点是本地配置，完整的逐跳路径和公网 NAT 状态不在该快照中。`probe_supported` 来自对端心跳声明；旧节点仍可发现、派发和串行传输文件，其链路指标显示为未知。

| 指标 | 含义 |
|---|---|
| `rtt_ms` | Zenoh 小请求的平滑往返耗时，包含转发、排队与对端响应开销 |
| `jitter_ms` | 相邻成功探测 RTT 差值的平滑结果 |
| `probe_loss_rate` | 最近最多 32 次 RPC 探测的失败比例，包含超时和错误应答 |
| `throughput_mbps` | 已完成文件传输及有效应答的大载荷 RPC 的观测吞吐平滑值，包含相应协议处理、业务执行、磁盘和校验开销 |
| `throughput_std_mbps` | 观测吞吐的平滑标准差，与 `throughput_mbps` 使用相同样本 |
| `probe_samples` | 已执行探测的累计次数 |
| `sample_age_ms` / `probe_age_ms` / `throughput_age_ms` | 最近成功 RTT 样本、探测尝试、观测吞吐样本的年龄；无样本为 `-1` |
| `last_error` | 最近一次探测失败原因；成功后清空 |

未测量或已过期的指标返回 `null`。RPC 探测失败比例反映请求可用性，观测吞吐反映一次完整操作的交付速率，二者分别受对端排队、业务执行和存储等因素影响。调用方应将它们作为操作层观测，并通过 `latency_source`、`loss_source` 和 `throughput_source` 展示来源，其中 `throughput_source` 标记最近一次吞吐采样的来源。单播 RPC 在请求与应答合计至少 16 KiB 且收到有效应答时采样；Stream 的本地发布入队速率保持为发送负载信息，当前不计入链路吞吐估计。既有 `list_peers` 数字字段保留兼容性，需结合新增的 `link_measured` 和 `bandwidth_measured` 判断有效性。

## 探测开销与调度

默认启用后台小包探测，单节点全局最多每秒一次、同一对端至少间隔 5 秒，单次超时 300 毫秒。探测使用独立线程，不占用原语 Worker，不扫描数据通道，不发送带宽压测载荷。调度和快照查询只读取缓存；未测量或过期的链路使用保守估值。

节点较多时轮流探测，新一轮需要至少约 `在线节点数 × 1 秒`。RTT 的有效期取探测配置周期与轮询周期较大值的三倍；观测吞吐样本的有效期为 60 秒。该机制提供低频观测，不承诺每秒更新所有链路。

```yaml
network:
  link_monitor:
    enabled: true
    interval_ms: 5000
    timeout_ms: 300
  file_transfer:
    window: 1
```

这些字段均可省略。`enabled: false` 关闭后台探测；文件传输和大载荷 RPC 的观测吞吐仍可在完成后记录。`interval_ms` 范围为 1000–300000，`timeout_ms` 范围为 50–2000 且小于周期。网络配置在 daemon 启动时生效。

## 文件传输

推送与拉取按 1 MiB 分块，默认窗口为 1，保持既有串行策略；部署端可按链路测试结果设置 2–8。延迟注入测试中并发窗口的收益存在波动，默认不为普通传输增加并发线程。窗口按双方能力协商；旧对端未声明窗口能力时自动使用 1。小文件和窗口为 1 时沿用串行调用，不创建流水线线程。并发、队列及缓冲数量均受窗口约束，内存用量不随文件总大小增加。整个 daemon 最多为文件流水线分配 8 个额外线程；预算用尽时，新传输使用串行模式。

并发完成的块按偏移落盘，并按文件顺序计算 SHA-256。乱序块只暂存偏移范围，补齐缺口后读回已写入的数据完成哈希；接收端最多登记 64 个待处理范围。进度回调在发起线程中串行执行，字节数单调增长。对端文件关闭成功且完整摘要匹配后才报告成功；拉取在完整临时文件校验通过后再发布最终文件。

取消或失败会先停止窗口并等待在途调用结束，再关闭远端 token、清理临时文件。等待受单块请求超时限制，不承诺取消瞬间完成。关闭应答丢失时，最终文件可能已在远端发布，调用方应先查询目标状态再决定是否重传。未指定 `force` 时，提交阶段也会保护其他写入方刚创建的目标文件。
