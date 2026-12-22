# Stream 流式数据传输

处理视频、音频或遥测等连续输入时，可以用 Stream 端口连接采集与处理步骤。本页通过一对生产者和消费者说明端口配置、读写接口与排障方法。

## 什么是 Stream？

Stream 传输持续产生的数据，因此生产者和消费者需要在运行时间上重叠，消费者才能在生产端写入时读取数据。

### 典型场景

- **传感器数据流**: LiDAR 点云、相机图像帧
- **音频流**: 麦克风输入、语音识别
- **遥测数据**: 机器人状态、系统指标
- **实时控制**: 控制指令、反馈信号

### 与 Blob 的区别

| 特性 | Stream | Blob |
|-----|--------|------|
| 数据模式 | 连续流 | 一次性块 |
| 生产者 | 持续运行（background） | 执行完即退出 |
| 消费者 | 实时接收 | 等待完整数据 |
| 典型大小 | 持续、中等 | 一次性、大 |
| 延迟 | 低（μs - ms） | 取决于大小 |

## 快速开始

### 最简单的 Stream 示例

**生产者原语**：

```python
import json
import r2r
from r2r import R2RPrimitiveBase
import time

@r2r.primitive(
    name="R2R.Example.StreamProducer", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "Stream 生产者示例",
        "args": [
            {"name": "rate", "type": "number", "default": 10.0,
             "summary": "发送频率（Hz）"},
            {"name": "duration", "type": "number", "default": 5.0,
             "summary": "持续时间（秒）"}
        ],
        "inputs": [],
        "outputs": [
            {"name": "data_out", "type": "r2r_msgs/msg/Json", "summary": "数据输出流"}
        ],
        "waits": [],
        "emits": []
    }
)
class StreamProducer(R2RPrimitiveBase):
    def execute(self):
        rate = self.params.get("rate", 10.0)
        duration = self.params.get("duration", 5.0)
        
        # 获取输出流（端口名 "data_out" 与 spec outputs 声明一致）
        stream = self.get_output_stream("data_out")
        
        interval = 1.0 / rate
        end_time = time.time() + duration
        msg_id = 0
        
        # 持续发送
        while time.time() < end_time and not r2r.is_cancelled():
            msg = {
                "id": msg_id,
                "timestamp": time.time(),
                "value": msg_id * 10
            }
            stream.write(msg)
            msg_id += 1
            time.sleep(interval)
        
        print(f"[Producer] 发送了 {msg_id} 条消息", flush=True)
        return self.create_result(True, f"Sent {msg_id} messages")

UserPrimitive = StreamProducer
```

**消费者原语**：

```python
import r2r
from r2r import R2RPrimitiveBase
import time

@r2r.primitive(
    name="R2R.Example.StreamConsumer", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "Stream 消费者示例",
        "args": [
            {"name": "duration", "type": "number", "default": 6.0,
             "summary": "接收时长（秒）"}
        ],
        "inputs": [
            {"name": "data_in", "type": "r2r_msgs/msg/Json", "summary": "数据输入流"}
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }
)
class StreamConsumer(R2RPrimitiveBase):
    def execute(self):
        duration = self.params.get("duration", 6.0)
        
        # 获取输入流
        stream = self.get_input_stream("data_in")
        
        received = 0
        end_time = time.time() + duration
        
        # 持续接收
        while time.time() < end_time and not r2r.is_cancelled():
            payload = stream.read(timeout_ms=1000)
            if payload is not None:
                msg = json.loads(payload)
                # 处理消息
                print(f"[Consumer] 收到: id={msg['id']}, value={msg['value']}", flush=True)
                received += 1
        
        print(f"[Consumer] 共接收 {received} 条消息", flush=True)
        return self.create_result(True, f"Received {received} messages")

UserPrimitive = StreamConsumer
```

**任务配置**：

```yaml
tasks:
  - id: "stream_demo"
    type: "graph"
    steps:
      - step_id: "producer"
        action: "R2R.Example.StreamProducer"
        background: true  # 常驻步骤
        params:
          rate: 10.0
          duration: 5.0
        outputs: { data_out: "data_stream" }
      
      - step_id: "consumer"
        action: "R2R.Example.StreamConsumer"
        waits:
          start: "producer"  # 等生产者启动
        params:
          duration: 6.0
        inputs: { data_in: "data_stream" }
```

## Stream API 参考

### 获取 Stream

```python
# 获取输出流
output_stream = self.get_output_stream(port_name)

# 获取输入流
input_stream = self.get_input_stream(port_name)
```

**参数**：
- `port_name`: 端口名（字符串）
  - 数组形式 `outputs: ["stream"]` → 端口名为 `"0"`
  - 对象形式 `outputs: {video: "stream"}` → 端口名为 `"video"`

**返回**：Stream 对象，提供 `write()`（输出流）或 `read()`（输入流）方法

### 发布消息

```python
stream.write(data)
```

`write()` 按端口声明处理传入的值。消息对象和结构化端口的字典按声明类型编码，`r2r_msgs/msg/Json` 上的普通字典和列表编码为 UTF-8 JSON 文本。字符串与字节沿用原始格式并接受端口校验，标量则需先构造成对应的消息或通过 `json.dumps()` 转为 JSON 文本。

调用返回发送接口报告的布尔结果。为了确认消费情况，应同时检查接收端的处理结果以及队列拥塞与丢弃统计。类型错误、单帧超出 SHM 容量等情况会抛出异常。见[传输层](transport-layers.md)。

### 接收消息

```python
payload = stream.read(timeout_ms=1000)
```

`timeout_ms` 是读取等待时间，默认 1000 毫秒，0 表示只取当前可用数据。循环读取时使用有限超时，以便检查取消和业务截止时间。

返回值取决于帧格式：

- R2RM 类型帧返回消息对象，可使用字段属性或 `to_dict()`。
- 旧格式的 JSON、文本或裸字节返回 `bytes`。本节 JSON 示例需先 `json.loads(payload)`，再访问业务字段。
- 超时或流关闭后无可读数据时返回 `None`。使用 `is not None` 判断，保留空消息等有效值。

需要统一按声明类型读取时可用 `read_msg()`；线上原始帧使用 `read_raw()`。方法和类型检查规则见[端口类型](port-types.md)。

### 查询传输方式

`transport_of` 是 Worker 环境提供的模块级诊断函数，用于已绑定端口；应从 `r2r_worker_stream` 导入。本地 SDK 测试通过替身提供这一依赖。

```python
from r2r_worker_stream import transport_of

transport = transport_of(port_name)
```

**参数**：
- `port_name`: 端口名

**返回**：
- `"shm"`: 共享内存传输
- `"zenoh"`: 网络传输
- `"unknown"`: 未知（流未建立）

**用途**：
- 测试验证
- 性能调优
- 调试诊断

### 查询统计信息

`get_stats()` 返回当前 Worker 进程的汇总统计，包含其已创建的端口，计数不按单个端口隔离。该接口同样由 Worker 运行环境提供。

```python
from r2r_worker_stream import get_stats

# SHM 发布者数量
pub_count = get_stats()["shm_publishers"]

# SHM 订阅者数量
sub_count = get_stats()["shm_subscribers"]

# SHM 丢帧计数
dropped = get_stats()["shm_dropped"]
```

**返回**：整数，无统计信息时返回 0

## 使用模式

### 模式 1: 生产者-消费者（1:1）

适合单个生产者向单个消费者持续传递数据，同节点部署时自动选择 SHM。

```yaml
steps:
  - step_id: "sensor"
    action: "R2R.Sensor.Reader"
    background: true
    outputs: { out: "sensor_data" }
  
  - step_id: "processor"
    action: "R2R.Data.Processor"
    waits: {start: "sensor"}
    inputs: { in: "sensor_data" }
```

**传输层**：同节点自动使用 SHM

### 模式 2: 扇出（1:N）

**一个生产者，多个消费者**

```yaml
steps:
  - step_id: "camera"
    action: "R2R.Camera.Capture"
    background: true
    outputs: { video: "video" }
  
  - step_id: "display"
    action: "R2R.Display.Show"
    waits: {start: "camera"}
    inputs: { video: "video" }
  
  - step_id: "recorder"
    action: "R2R.Video.Record"
    waits: {start: "camera"}
    inputs: { video: "video" }
  
  - step_id: "detector"
    action: "R2R.Vision.Detect"
    waits: {start: "camera"}
    inputs: { video: "video" }
```

**传输层**：自动回落到 Zenoh

### 模式 3: 流水线（A → B → C）

**链式处理**

```yaml
steps:
  - step_id: "capture"
    action: "R2R.Camera.Capture"
    background: true
    outputs: { raw: "raw" }
  
  - step_id: "decode"
    action: "R2R.Video.Decode"
    waits: {start: "capture"}
    background: true
    inputs: { raw: "raw" }
    outputs: { frames: "frames" }
  
  - step_id: "detect"
    action: "R2R.Vision.Detect"
    waits: {start: "decode"}
    inputs: { frames: "frames" }
    outputs: { detections: "detections" }
```

**传输层**：每段独立优化

### 模式 4: 聚合（N:1）

**多个生产者，一个消费者**

```python
@r2r.primitive(
    name="R2R.Example.Aggregator", version="0.1.0", author="R2R",
    spec={
        "inputs": [
            {"name": "source_1", "type": "r2r_msgs/msg/Json"},
            {"name": "source_2", "type": "r2r_msgs/msg/Json"},
            {"name": "source_3", "type": "r2r_msgs/msg/Json"}
        ],
        # ...
    }
)
class Aggregator(R2RPrimitiveBase):
    def execute(self):
        stream1 = self.get_input_stream("source_1")
        stream2 = self.get_input_stream("source_2")
        stream3 = self.get_input_stream("source_3")
        
        # 轮询读取
        while not r2r.is_cancelled():
            msg1 = stream1.read(timeout_ms=100)
            msg2 = stream2.read(timeout_ms=100)
            msg3 = stream3.read(timeout_ms=100)
            
            if msg1:
                process(msg1, source=1)
            if msg2:
                process(msg2, source=2)
            if msg3:
                process(msg3, source=3)
```

```yaml
steps:
  - step_id: "sensor_1"
    action: "R2R.Sensor.Reader"
    background: true
    outputs: { out: "data_1" }
  
  - step_id: "sensor_2"
    action: "R2R.Sensor.Reader"
    background: true
    outputs: { out: "data_2" }
  
  - step_id: "sensor_3"
    action: "R2R.Sensor.Reader"
    background: true
    outputs: { out: "data_3" }
  
  - step_id: "aggregator"
    action: "R2R.Example.Aggregator"
    waits:
      start:
        and: ["sensor_1", "sensor_2", "sensor_3"]
    inputs: { source_1: "data_1", source_2: "data_2", source_3: "data_3" }
```

## 最佳实践

### DO（推荐）

#### 1. 生产者使用 `background: true`

```yaml
- step_id: "producer"
  background: true  # 常驻，不阻塞会话完成
  outputs: { out: "stream" }
```

**原因**：
- 生产者需要持续运行
- 不阻塞会话完成条件
- 会话结束时自动取消

#### 2. 消费者等待生产者启动

```yaml
- step_id: "consumer"
  waits: {start: "producer"}  # 等生产者启动
  inputs: { in: "stream" }
```

该依赖表达生产者与消费者的启动关系，订阅就绪由应用级握手确认。关键首帧采用就绪握手、保留／重发或快照策略。

#### 3. 检查 `is_cancelled()` 退出

```python
while not r2r.is_cancelled():
    # 循环体
    time.sleep(interval)
```

**原因**：
- 允许优雅取消
- 退出后释放 Worker 执行槽位

#### 4. 处理 `read()` 返回 `None`

```python
msg = stream.read(timeout_ms=1000)
if msg:
    process(msg)
# 超时返回 None 是正常的，继续循环
```

**原因**：
- 读取超时可返回 `None`
- 超时后可继续等待，并按业务期限决定后续操作

#### 5. 使用合理的超时

```python
# 短超时，快速响应取消
msg = stream.read(timeout_ms=100)

# 长超时，减少 CPU 开销
msg = stream.read(timeout_ms=5000)
```

**权衡**：
- 短超时：快速响应取消，但 CPU 占用高
- 长超时：CPU 友好，但取消响应慢

#### 6. 写入结果文件供验证

```python
from r2r_worker_stream import transport_of, get_stats

import json
result = {
    "transport": transport_of("out"),
    "sent": sent_count,
    "received": received_count,
    "first_id": first_msg_id,
    "shm_dropped": get_stats()["shm_dropped"]
}
with open("/tmp/result.json", "w") as f:
    json.dump(result, f)
```

### 超时、取消与序列化检查

#### 1. 在循环中检查取消状态

```python
# 无法取消
while True:
    stream.write(data)

# 可以取消
while not r2r.is_cancelled():
    stream.write(data)
```

#### 2. 按订阅时序处理起始帧

```python
# Zenoh 首帧可能丢失
first = stream.read()
assert first["id"] == 0

# 不依赖特定帧号
while not r2r.is_cancelled():
    msg = stream.read()
    if msg:
        process(msg)
```

#### 3. 按载荷大小选择 Stream 或 Blob

```python
# Stream 不适合大文件
with open("model.bin", "rb") as f:
    data = f.read()  # 100 MB
    stream.write(data)  # 会失败

# 大文件用 Blob（rpc 端口，绑定端口名）
with open("model.bin", "rb") as f:
    data = f.read()
    self.add_return_blob(data, name="model.bin", port="model")
```

**限制**：
- SHM 消息记录（帧头与对齐后的载荷）应在环容量内；节点通过 `extensions.shm_capacity_mb` 配置容量，默认 4 MiB
- JSON 序列化开销大

#### 4. 为持续生产步骤配置 background

```python
# 会话等不到完成
def execute(self):
    stream = self.get_output_stream("out")
    while True:  # 永不退出
        stream.write(data)
    # 永远到不了这里
    return self.create_result(True, "Done")

# 使用 background: true
# 任务配置中标记为 background
```

#### 5. 检查载荷的序列化类型

```python
# 无法序列化的对象
class MyClass:
    pass
stream.write(MyClass())  # 会失败

# 只发送可序列化对象
stream.write({
    "type": "MyClass",
    "data": {...}
})
```

**可序列化类型**：
- dict, list, str, int, float, bool, None
- 嵌套组合

**不可序列化**：
- 自定义类实例
- bytes（用 Blob）
- 函数、lambda

## 常见问题

### Q1: 消费者收不到消息？

**检查清单**：

1. **生产者是否 `background: true`？**
   ```yaml
   - step_id: "producer"
     background: true  # 必须！
   ```

2. **消费者是否等待生产者启动？**
   ```yaml
   - step_id: "consumer"
     waits: {start: "producer"}  # 必须！
   ```

3. **端口名是否正确？**
   ```python
   # outputs: { out: "stream" } → 端口名 "out"
   stream = self.get_output_stream("out")  # 实参是端口名字符串
   ```

4. **日志中是否有错误？**
   ```bash
   grep "ERROR\|FAILED" daemon.log
   ```

### Q2: 首帧为什么丢失？

Zenoh 消费者从订阅建立后接收数据；订阅建立前已发送的帧可能丢失。SHM 则从有限容量的环形缓冲中读取仍保留的数据。

`waits.start` 描述启动依赖，订阅就绪应通过应用级握手确认。关键帧应通过握手、重发或快照保留；允许丢帧的连续流则可以处理后续新帧。机制说明见[传输层](transport-layers.md)。

### Q3: 如何知道用的是 SHM 还是 Zenoh？

**方法 1：在原语中查询**

```python
from r2r_worker_stream import transport_of

transport = transport_of("out")
print(f"Transport: {transport}")  # "shm" 或 "zenoh"
```

**方法 2：查看日志**

```bash
grep "SHM\|Zenoh\|transport" daemon.log
```

**方法 3：检查 `/dev/shm`**

```bash
ls -lh /dev/shm/r2r.*
# 查看本机 SHM 资源；当前端口路径通过 transport_of 查询
```

### Q4: 消息丢失怎么办？

**SHM 丢帧**：

原因：
- 写入超时（消费者慢）
- 环形缓冲满

检查：
```python
from r2r_worker_stream import get_stats

dropped = get_stats()["shm_dropped"]
print(f"Dropped: {dropped}")
```

解决：
- 增大 `shm_capacity`（默认 4 MB）
- 增大 `shm_write_timeout_ms`（默认 100 ms）
- 加快消费者处理速度

**Zenoh 丢帧**：

原因：
- 网络拥塞
- QoS 策略（默认 Best Effort）

解决：
- 检查网络带宽
- 降低发送频率
- 减小消息大小

### Q5: 性能不够怎么优化？

**优化策略**：

1. **减小消息大小**
   ```python
   # ✗ 冗余数据
   msg = {
       "timestamp": time.time(),
       "sensor_id": "lidar_001",
       "description": "3D point cloud",
       "metadata": {...},
       "points": points  # 大数组
   }
   
   # ✓ 精简数据
   msg = {
       "t": int(time.time() * 1000),  # 毫秒时间戳
       "pts": points  # 只保留核心数据
   }
   ```

2. **批量发送**
   ```python
   # ✗ 逐个发送
   for point in points:
       stream.write({"point": point})
   
   # ✓ 批量发送
   batch = []
   for point in points:
       batch.append(point)
       if len(batch) >= 100:
           stream.write({"points": batch})
           batch = []
   ```

3. **降低频率**
   ```python
   # 从 100 Hz 降到 30 Hz
   interval = 1.0 / 30.0
   ```

4. **使用 SHM**
   - 确保同节点部署
   - 采用单生产者、单消费者的 1:1 拓扑

## 性能参考

### SHM 性能（同节点）

| 消息大小 | 频率 | 延迟 | CPU |
|---------|-----|------|-----|
| 128 B | 10 KHz | < 1 μs | < 5% |
| 1 KB | 10 KHz | < 1 μs | < 10% |
| 64 KB | 1 KHz | < 10 μs | < 15% |
| 2 MB | 100 Hz | < 100 μs | < 20% |

### Zenoh 性能（跨节点，千兆网）

| 消息大小 | 频率 | 延迟 | 带宽 |
|---------|-----|------|------|
| 128 B | 1 KHz | ~0.5 ms | ~1 Mbps |
| 1 KB | 1 KHz | ~0.5 ms | ~8 Mbps |
| 64 KB | 100 Hz | ~1 ms | ~51 Mbps |
| 1 MB | 10 Hz | ~10 ms | ~80 Mbps |

**注**：实际性能取决于硬件、网络、负载

## 相关文档

- [通信机制概览](overview.md) - 三种通信方式对比
- [Blob 传输](blob-transfer.md) - 大文件传输
- [传输层机制](transport-layers.md) - SHM/Zenoh 详解
- [原语开发指南](primitive-guide.md) - 开发通信原语
- [完整示例](examples/simple-stream.md) - 可运行的示例

## 版本历史

- v1.0 (2026-09-07): 初始版本

---

**下一步**: [Blob 传输详解](blob-transfer.md) →
