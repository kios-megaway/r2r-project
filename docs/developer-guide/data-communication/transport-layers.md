# 传输层：SHM vs Zenoh

R2R 在共享内存（SHM）和 Zenoh 网络传输之间选择实际链路。部署时可按拓扑判断预计使用的路径，再用 Worker 诊断确认端口实际采用的传输方式。

## 概述

R2R 根据运行时拓扑**自动选择**传输层：同节点单对单使用 SHM，跨节点或扇出使用 Zenoh。理解选择规则有助于：

- **性能调优**: 理解性能瓶颈
- **问题诊断**: 排查传输问题
- **架构设计**: 优化部署拓扑

## 选择规则

```
传输层选择（自动）
│
├─ 同节点？
│  ├─ 是 → 单对单？
│  │        ├─ 是 → SHM（绕过网络，仍需拷贝）
│  │        └─ 否 → Zenoh（扇出）
│  └─ 否 → Zenoh（跨节点）
```

### 选择矩阵

| 场景 | 同节点 | 拓扑 | 传输层 | 原因 |
|-----|-------|-----|--------|------|
| A → B (同机) | ✓ | 1:1 | **SHM** | 绕过网络，但仍需拷入/拷出 |
| A → B,C,D (同机) | ✓ | 1:N | **Zenoh** | SHM 仅支持 SPSC |
| A (机器1) → B (机器2) | ✗ | 1:1 | **Zenoh** | 跨节点必须网络 |
| A → B → C (同机) | ✓ | 链式 | **SHM + SHM** | 每段独立优化 |

## 接收队列与超时配置（Worker Zenoh）

Zenoh 接收缓冲按端口限制：默认最多 **256 帧和 64 MiB**（两个上限同时生效）。
一个帧若大于字节上限会立即丢弃，不会先申请同等大小的缓冲；缺省策略
`drop_oldest`（保留较新的帧），还可选 `drop_newest` 或 `latest`（仅保留最后一帧）。
同一 Worker 各端口独立计数，接收队列在容量内缓冲，超出容量时执行丢帧策略。

- Worker 启动前可设置 `R2R_STREAM_QUEUE_MESSAGES`（正整数，条）、
  `R2R_STREAM_QUEUE_BYTES`（正整数，字节）和 `R2R_STREAM_QUEUE_POLICY`
  （`drop_oldest`/`drop_newest`/`latest`）。非法或零上限回退默认值。
- 自由 `primitive.subscribe(topic, callback, queue_max_messages=8,
  queue_max_bytes=1048576, overflow_policy="latest")` 可单条流覆盖这些默认值。
  DAG 流预声明采用环境变量默认值；配置应在 Worker 启动前设置。
- Python `r2r_worker_stream.get_stats()` 给出当前积压条数/字节数及丢帧数；
  `r2r_worker_stream.input_queue_stats()` 给出每条流的积压、丢弃字节、超大帧、
  峰值和最老帧等待毫秒数。端口释放后统计按该端口生命周期重置。
- 关键命令和要求可靠交付的状态应使用明确应答与重试机制。

SHM SPSC 段使用共享 futex 唤醒；段协议版本为 2，**同一段的所有 Worker 应使用一致的协议版本**。
版本不一致会**拒绝声明流**，不会单侧悄然切换 Zenoh（否则另一侧可能仍在向 SHM 写入造成静默丢帧）；升级后应重启所有本机 Worker。

## SHM（共享内存）

### 适用场景

- ✓ 同节点（生产者和消费者在同一机器）
- ✓ 单对单（SPSC: Single Producer Single Consumer）
- ✓ 同机 SPSC 低延迟目标（延迟依赖负载和消息频率）
- ✓ 高频数据流（吞吐量须在部署环境实测）

### 核心特性

#### 1. 绕过网络，但仍有内存拷贝

```
生产者内存 ──────────────┐
                         │
                    [共享内存区域]
                         │
消费者内存 ──────────────┘
```

当前实现将数据拷入共享环，消费端再拷出到拥有所有权的缓冲区，形成**每帧两次拷贝**。

#### 2. 环形缓冲

```
┌──────────────────────────────────┐
│  [Msg3] [Msg4] [Msg5] [____空___] │
│   ↑                    ↑          │
│  read                write        │
└──────────────────────────────────┘
   ↑循环↓
```

**设计要点**：
- 固定大小（默认 4 MB）
- 单调递增游标，用于区分空环与满环
- 环尾跳转（记录不跨边界）
- 在共享环容量内保留可读取的数据

#### 3. SPSC 同步与唤醒

单个生产者和消费者分别维护共享游标，通过原子操作协调可读、可写位置。当前 SHM 实现使用共享 futex 唤醒等待方，减少低频数据等待中的持续轮询；实际延迟仍受线程调度、帧大小与负载影响。

#### 4. 段命名与生命周期

**段名生成**：
```cpp
// 确定性哈希：topic → 段名
segment_name = "r2r.spsc_" + fnv1a_hash(topic)
```

**生命周期**：
```
生产者 declare() → 创建段
    ↓
消费者 declare() → 打开段（已存在）
    ↓
数据传输
    ↓
任一方 close() → 标记可删除
    ↓
双方都 close() → 删除段
```

**清理机制**：
- 启动时扫描 `/dev/shm`
- 检查段内记录的双方 PID
- 双方都不存在 → 删除僵尸段

### 性能特征

该 SHM 环默认容量 4 MiB，保留容量内历史，SPSC 的生产者和消费者分别在各自
进程里读写。持续发送和周期发送的延迟不同，CPU 与吞吐量依处理器、消息大小和
调度状态共同决定，容量评估应记录测试拓扑与负载。详见 [性能探针与测试限制](../../../r2r/tests/performance/README.md)。

### 配置参数

在节点配置中设置共享内存环容量：

```yaml
extensions:
  shm_capacity_mb: 16         # 每个 SHM 环的容量，单位 MiB
```

**调优建议**：
- 高频小消息：先使用默认容量
- 低频大消息：按最大帧大小增大 `extensions.shm_capacity_mb`
- 慢消费者：检查消费速度、写入超时与丢帧统计，调整发送频率

### 限制

| 限制 | 值 |
|-----|---|
| 最大消息 | 消息记录（帧头与对齐后的载荷）应在环容量内，默认环容量 4 MiB |
| 拓扑 | 仅 1:1（SPSC） |
| 跨节点 | 使用 Zenoh 网络传输 |
| 持久化 | ✗ 进程退出即清空 |

### 实现文件

- `r2r_core/src/core/shm_ring_buffer.{hpp,cpp}` - 环形缓冲实现
- `r2r_core/src/core/worker_zenoh_bridge.cpp` - SHM/Zenoh 选择逻辑
- `r2r_core/tests/test_shm_ring_buffer.cpp` - 单元测试

## Zenoh（网络传输）

### 适用场景

- ✓ 跨节点（不同机器）
- ✓ 扇出（1:N，一个生产者多个消费者）
- ✓ SHM 建立失败时回落到网络传输
- ✓ 动态拓扑（节点上下线）

### 核心特性

#### 1. Pub/Sub 模型

```
Publisher (节点 A)
    │
    ├──→ Subscriber 1 (节点 A)
    ├──→ Subscriber 2 (节点 B)
    └──→ Subscriber 3 (节点 C)
```

**特点**：
- 解耦：发布者不知道谁在订阅
- 扇出：支持多订阅者
- 动态：订阅者可随时加入/退出

#### 2. Peer 模式

R2R 使用 **Peer 模式**：

```
节点 A (Peer)  ←→  节点 B (Peer)
     ↕               ↕
节点 C (Peer)  ←→  节点 D (Peer)
```

**优点**：
- 无中心节点（无单点故障）
- 直连通信（低延迟）
- 自动发现（Zenoh 协议）

**配置**：
```json
{
  "mode": "peer",
  "listen": ["tcp/0.0.0.0:7447"],
  "connect": ["tcp/192.0.2.100:7447"]
}
```

#### 3. Topic 命名

```
r2r/<session_id>/<step_id>/<stream_id>
```

**示例**：
```
r2r/sess_a1b2c3/camera_capture/video_stream
```

**作用**：
- 隔离会话
- 命名空间清晰
- 支持通配符订阅

#### 4. QoS 策略

当前使用 **Best Effort**（尽力而为）：

| QoS | 可靠性 | 延迟 | 开销 |
|-----|-------|-----|------|
| Best Effort | 可能丢包 | 低 | 低 |
| Reliable | ✓ 保证送达 | 高 | 高 |

**权衡**：
- Best Effort：适合实时数据流（传感器）
- Reliable：适合控制指令（未来支持）

### 性能特征

Zenoh 延迟、吞吐和 CPU 开销与消息大小、频率、队列、网络和加密配置有关。容量评估应记录这些条件，并核对实际收发与丢弃统计。持续有效载荷应控制在链路实际可用带宽内；可复现的对照方法见[性能探针说明](../../../r2r/tests/performance/README.md)。

### 首帧丢失问题

**根因**：

```
时间线：
T0: 发布者 declare_publisher()
T1: 发布者 publish(msg_0)        ← 发送首帧
T2: 订阅者 declare_subscriber()  ← 订阅建立
T3: 发布者 publish(msg_1)        ← 第二帧
T4: 订阅者收到 msg_1             ✓ 收到
    订阅者未收到 msg_0            ✗ 丢失
```

**原因**：Zenoh 订阅建立需要时间（~几 ms），首帧可能在订阅建立前发送。

关键首帧应通过消费者就绪握手、发布端保留／重发或共享快照保留。消费者应及时建立订阅，并通过就绪应答协调发送时机。对允许丢帧的连续流，可按新鲜度策略消费后续帧。

### 配置参数

```yaml
# Daemon 配置
transport:
  zenoh:
    mode: "peer"
    listen: ["tcp/0.0.0.0:7447"]
    connect: []  # 发现模式
```

**跨节点配置**：
```yaml
# 节点 A
transport:
  zenoh:
    listen: ["tcp/0.0.0.0:7447"]
    connect: []

# 节点 B
transport:
  zenoh:
    listen: ["tcp/0.0.0.0:7448"]
    connect: ["tcp/192.0.2.100:7447"]  # 连接到 A
```

### 限制

| 限制 | 值/说明 |
|-----|--------|
| 首帧丢失 | 可能丢失（订阅建立延迟） |
| 网络依赖 | ✓ 需要网络可达 |
| 延迟 | ms 级（取决于网络） |
| 带宽 | 取决于物理网络 |

### 实现文件

- `r2r_core/src/transport/zenoh_transport.{hpp,cpp}` - Zenoh 传输层
- `r2r_core/src/core/worker_zenoh_bridge.cpp` - Worker Zenoh 桥接
- `r2r_core/tests/test_worker_zenoh_bridge.cpp` - 单元测试

## 自动选择机制

### 决策流程

```cpp
// WorkerZenohBridge::declare_output()

bool is_same_node = /* 检查生产者和消费者节点 UUID */;
bool is_spsc = /* 检查是否单对单 */;

if (is_same_node && is_spsc) {
    // 尝试 SHM
    if (shm_ring_buffer_->open(...) == SUCCESS) {
        transport = TransportType::SHM;
    } else {
        // SHM 失败，回落 Zenoh
        transport = TransportType::ZENOH;
    }
} else {
    // 跨节点或扇出，直接 Zenoh
    transport = TransportType::ZENOH;
}
```

### 回落场景

SHM → Zenoh 自动回落的情况：

1. **扇出检测到**
   ```
   生产者 A → 消费者 B（SHM）
   生产者 A → 消费者 C（检测到第二个订阅者，触发回落）
   ```

2. **SHM 资源不足**
   - `/dev/shm` 空间不足
   - 段创建失败

3. **权限问题**
   - 无法访问 `/dev/shm`

### 查询传输方式

端口完成绑定后，原语可通过 `r2r_worker_stream` 的模块函数 `transport_of()` 查询实际链路。本地 SDK 测试需提供该 Worker 依赖的替身。接口见[查询传输方式](stream-communication.md#查询传输方式)。
```python
from r2r_worker_stream import transport_of

transport = transport_of("out")
print(f"Using transport: {transport}")  # "shm" 或 "zenoh"
```

**在日志中**：
```bash
grep "transport\|SHM\|Zenoh" daemon.log
```

**在系统中**：
```bash
# 检查 SHM 段
ls -lh /dev/shm/r2r.*

# 检查 Zenoh 端口
lsof -i :7447
```

## 性能对比

性能结论应附带当前版本、硬件与运行条件，
[探针复现说明](../../../r2r/tests/performance/README.md)提供复现方法。
比较结果时，应匹配持续或稀疏负载、同机或跨进程通信等部署条件。

## 优化建议

### 同节点优化

**目标**：最大化 SHM 使用

1. **采用单生产者、单消费者拓扑**
   ```yaml
   # ✗ 触发回落
   - step_id: "sensor"
     outputs: { "out": "data" }
   - step_id: "display"
     inputs: { "in": "data" }
   - step_id: "logger"
     inputs: { "in": "data" }  # 第二个订阅者（同一隧道 data）
   
   # ✓ 用中继分离
   - step_id: "sensor"
     outputs: { "out": "data" }
   - step_id: "splitter"
     inputs: { "in": "data" }
     # 内部分发到 display 和 logger
   ```

2. **确保单对单**
   - 每个流只有一个生产者和一个消费者
   - 使用不同的流名区分

3. **调整 SHM 参数**
   ```yaml
   shm_capacity: 8388608  # 8 MB（大消息）
   shm_write_timeout_ms: 200  # 慢消费者
   ```

### 跨节点优化

**目标**：减少网络开销

1. **减小消息大小**
   ```python
from r2r_worker_stream import transport_of, get_stats

   # ✗ 冗余数据
   msg = {
       "timestamp": time.time(),
       "sensor_id": "lidar_front_left",
       "frame_id": 12345,
       "description": "3D point cloud data",
       "points": points  # 大数组
   }
   
   # ✓ 精简数据
   msg = {
       "t": int(time.time() * 1000),
       "pts": points
   }
   ```

2. **降低频率**
   ```python
   # 从 100 Hz 降到 30 Hz
   rate = 30.0
   ```

3. **使用压缩**
   ```python
   import gzip
   compressed = gzip.compress(json.dumps(msg).encode())
   stream.write(compressed)
   ```

4. **批量传输**
   ```python
   batch = []
   for i in range(100):
       batch.append(generate_data(i))
   stream.write({"batch": batch})
   ```

## 常见问题

### Q1: 为什么用了 SHM 还这么慢？

**检查项**：

1. **确认真的用了 SHM**
   ```python
   transport = transport_of("out")
   assert transport == "shm"
   ```

2. **检查 CPU 占用**
   ```bash
   top -p $(pgrep r2r_daemon)
   ```
   - CPU 占用低 → 瓶颈不在传输
   - CPU 占用高 → 序列化开销或业务逻辑

3. **检查消息大小**
   - 太小：序列化开销占比高
   - 太大：接近容量上限，频繁等待

4. **检查丢帧**
   ```python
   dropped = get_stats()["shm_dropped"]
   if dropped > 0:
       print(f"丢帧 {dropped} 条")
   ```

### Q2: Zenoh 首帧总是丢？

**原因**：订阅建立延迟

**解决方案**（按优先级）：

1. **使用 `waits: {start: "producer"}`**（最简单）
   ```yaml
   - step_id: "consumer"
     waits: {start: "producer"}
   ```

2. **生产者延迟**（不推荐，固定延迟不适应网络波动）
   ```python
   time.sleep(0.5)
   ```

3. **重新设计**（最健壮）
   - 不依赖首帧
   - 或使用 Blob 传输初始状态

### Q3: 跨节点通信不通？

**检查清单**：

1. **网络可达性**
   ```bash
   ping 192.0.2.100
   telnet 192.0.2.100 7447
   ```

2. **防火墙**
   ```bash
   sudo ufw allow 7447/tcp
   ```

3. **Zenoh 配置**
   ```yaml
   # 节点 B 必须 connect 到节点 A
   connect: ["tcp/192.0.2.100:7447"]
   ```

4. **日志排查**
   ```bash
   grep "Zenoh\|Session\|connect" daemon.log
   ```

### Q4: 如何强制使用特定传输层？

传输层由运行时按拓扑自动选择。调试时可构造对应拓扑来观察传输路径：

- SHM：同节点、单生产者与单消费者。
- Zenoh：跨节点或扇出。

实际路径可通过 `transport_of()` 查询，结合收发统计评估部署效果。

### Q5: SHM 段残留怎么办？

**原因**：进程崩溃未清理

**手动清理**：
```bash
# 列出所有 R2R SHM 段
ls -lh /dev/shm/r2r.*

# 删除僵尸段
rm /dev/shm/r2r.spsc_*
```

**自动清理**：
- Daemon 启动时自动扫描
- 检查 PID 是否存活
- 删除僵尸段

## 相关文档

- [通信机制概览](overview.md) - 高层视图
- [Stream 通信](stream-communication.md) - Stream API
- [Blob 传输](blob-transfer.md) - Blob API
- [原语开发指南](primitive-guide.md) - 开发指南

## 版本历史

- v1.0 (2026-09-07): 初始版本

---

**下一步**: [原语开发指南](primitive-guide.md) →
