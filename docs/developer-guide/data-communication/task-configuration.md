# 数据通信任务配置指南

原语在 spec 中声明端口后，任务通过隧道名连接生产者和消费者，再用信号或其他依赖控制执行时机。配置可以从同节点单对单连接开始，再按需要扩展到 Blob、流水线或跨节点拓扑。

## 基础概念

### 端口 vs 隧道 vs 信号

| 概念 | 定义位置 | 作用 |
|-----|---------|------|
| **端口（Port）** | 原语 spec | 原语的抽象接口 |
| **隧道（Tunnel）** | 任务配置 | 连接两个端口的数据通道 |
| **信号（Signal）** | 任务配置 | 步骤间的同步事件 |

**关系**：
```
原语 A                              原语 B
  ├─ 输出端口 out                    ├─ 输入端口 in
  │                                 │
  └─ outputs: {out: "data"} ─┐      │
                             [隧道 data]
             inputs: {in: "data"} ──┘
```

## 基础配置

### 单对单 Stream

```yaml
tasks:
  - id: "simple_stream"
    type: "graph"
    steps:
      # 生产者
      - step_id: "producer"
        action: "R2R.Data.Producer"
        background: true
        params:
          rate: 10.0
          duration: 10.0
        outputs: { out: "data_stream" }
      
      # 消费者
      - step_id: "consumer"
        action: "R2R.Data.Consumer"
        waits:
          start: "producer"
        params:
          duration: 12.0
        inputs: { in: "data_stream" }
```

这个任务把生产者的 `out` 和消费者的 `in` 都绑定到 `data_stream`，由同一个隧道连接两端。生产者通过 `background: true` 常驻，消费者的 `waits: {start: "producer"}` 声明对生产者的启动依赖。

### Blob 传输

Blob 端口（`method: "rpc"`）与 Stream 端口都按隧道名撮合；Blob 数据在步骤**完成后**
才作为产物惰性传递。生产/消费端口都要在原语 spec 里声明 `method: "rpc"`。

```yaml
tasks:
  - id: "blob_transfer"
    type: "graph"
    steps:
      # 生产者：add_return_blob(data, port="model")
      - step_id: "loader"
        action: "R2R.Model.Loader"
        params:
          model_path: "/models/model.pth"
        outputs: { model: "model_blob" }   # 输出端口 model → 隧道 model_blob

      # 消费者：get_blob(port="weights")
      - step_id: "deployer"
        action: "R2R.Model.Deployer"
        waits:
          start: "loader"                   # 等生产者完成后惰性拉取
        inputs: { weights: "model_blob" }   # 输入端口 weights ← 同名隧道
```

**关键点**：
- Blob 端口须在原语 spec 的 `outputs`/`inputs` 中声明（`method: "rpc"`），并在
  tasks.yaml 里按隧道名撮合——**与 stream 端口一样**。
- `waits: {start: "loader"}` 建立依赖：消费者在生产者完成后才跑（blob 是完成产物）。
- 端口名两端相互独立，只看隧道名 `model_blob` 是否一致。

## 配置语法详解

`outputs` / `inputs` 都是**对象**，形如 `{ <端口名>: "<隧道名>" }`：

- **key（端口名）** = 原语 spec 里 `outputs`/`inputs` 声明的端口 `name`，也是原语
  内 `get_output_stream("<端口名>")` / `get_input_stream("<端口名>")` 的实参。
- **value（隧道名）** = 任务配置层的连接变量。生产者与消费者写**同一个隧道名**
  即建立连接；两端的端口名互不相干，只看隧道名是否一致。

### outputs 配置

```yaml
outputs:
  video: "video_stream"     # 端口 video → 隧道 video_stream
  audio: "audio_stream"     # 端口 audio → 隧道 audio_stream
```

**原语中访问**（实参 = 端口名，即上面的 key）：
```python
video_stream = self.get_output_stream("video")
audio_stream = self.get_output_stream("audio")
```

### inputs 配置

语法与 `outputs` 完全相同（value 写上游用过的隧道名即连上）：

```yaml
inputs:
  video: "video_stream"     # 端口 video ← 隧道 video_stream
  audio: "audio_stream"     # 端口 audio ← 隧道 audio_stream
```

### 端口名最佳实践

端口名（key）取**语义化短名**（如 `video`/`depth`/`in`/`out`），不要用无意义的
`"0"`/`"1"`。语义名让原语代码里的 `get_*_stream("video")` 一眼可读，增删端口也
不会因位置错位。

> **遗留数组简写**：`outputs: ["video_stream"]` 这种数组写法仍被运行时支持——它把
> 数组第 i 项当**隧道名**、端口名隐式取下标 `"0"`/`"1"`…（原语侧要 `get_output_stream("0")`）。
> 多端口时下标易错位、代码里的 `"0"` 也难读，**新配置一律用对象形式**，数组简写仅
> 用于读懂旧配置。另有 `[{port: "video", var: "video_stream"}]` 的显式数组形式，
> 等价于对象形式，不推荐新写。

## 常见拓扑配置

### 拓扑 1: 流水线 (A → B → C)

```yaml
steps:
  - step_id: "capture"
    action: "R2R.Camera.Capture"
    background: true
    outputs: { video: "raw_video" }
  
  - step_id: "decode"
    action: "R2R.Video.Decode"
    waits: {start: "capture"}
    background: true
    inputs: { video: "raw_video" }
    outputs: { frames: "frames" }
  
  - step_id: "detect"
    action: "R2R.Vision.Detect"
    waits: {start: "decode"}
    inputs: { frames: "frames" }
    outputs: { detections: "detections" }
```

**数据流**：
```
capture → raw_video → decode → frames → detect → detections
```

### 拓扑 2: 扇出 (A → B, C, D)

```yaml
steps:
  - step_id: "sensor"
    action: "R2R.Sensor.Reader"
    background: true
    outputs: { out: "sensor_data" }
  
  - step_id: "display"
    action: "R2R.UI.Display"
    waits: {start: "sensor"}
    inputs: { in: "sensor_data" }
  
  - step_id: "logger"
    action: "R2R.Storage.Logger"
    waits: {start: "sensor"}
    inputs: { in: "sensor_data" }
  
  - step_id: "analyzer"
    action: "R2R.Analysis.Analyzer"
    waits: {start: "sensor"}
    inputs: { in: "sensor_data" }
```

**数据流**：
```
        ┌→ display
sensor ─┼→ logger
        └→ analyzer
```

**自动优化**：扇出自动回落 Zenoh

### 拓扑 3: 聚合 (A, B, C → D)

```yaml
steps:
  - step_id: "sensor_1"
    action: "R2R.Sensor.Reader"
    background: true
    params: {sensor_id: "left"}
    outputs: { out: "data_1" }
  
  - step_id: "sensor_2"
    action: "R2R.Sensor.Reader"
    background: true
    params: {sensor_id: "right"}
    outputs: { out: "data_2" }
  
  - step_id: "sensor_3"
    action: "R2R.Sensor.Reader"
    background: true
    params: {sensor_id: "center"}
    outputs: { out: "data_3" }
  
  - step_id: "fusion"
    action: "R2R.Fusion.SensorFusion"
    waits:
      start:
        and: ["sensor_1", "sensor_2", "sensor_3"]
    inputs: { left: "data_1", right: "data_2", center: "data_3" }
```

**数据流**：
```
sensor_1 ─┐
sensor_2 ─┼→ fusion
sensor_3 ─┘
```

**原语中访问**（实参 = 上面 inputs 的端口名 key）：
```python
stream1 = self.get_input_stream("left")    # 隧道 data_1
stream2 = self.get_input_stream("right")   # 隧道 data_2
stream3 = self.get_input_stream("center")  # 隧道 data_3
```

### 拓扑 4: 转换 (A → T → B)

```yaml
steps:
  - step_id: "source"
    action: "R2R.Data.Source"
    background: true
    outputs: { out: "raw" }
  
  - step_id: "transform"
    action: "R2R.Data.Filter"
    waits: {start: "source"}
    background: true
    inputs: { in: "raw" }
    outputs: { out: "filtered" }
  
  - step_id: "sink"
    action: "R2R.Data.Sink"
    waits: {start: "transform"}
    inputs: { in: "filtered" }
```

**数据流**：
```
source → raw → transform → filtered → sink
```

### 拓扑 5: 混合 (Stream + Blob)

```yaml
steps:
  # Stream: 视频流
  - step_id: "camera"
    action: "R2R.Camera.Capture"
    background: true
    outputs: { video: "video_stream" }
  
  # Stream: 实时显示
  - step_id: "display"
    action: "R2R.UI.Display"
    waits: {start: "camera"}
    inputs: { video: "video_stream" }
  
  # Blob: 保存录像（rpc 端口 clip → 隧道 clip_blob）
  - step_id: "recorder"
    action: "R2R.Storage.SaveVideo"
    waits: {start: "camera"}
    params:
      duration: 10.0
    outputs: { clip: "clip_blob" }
  
  # Blob: 后续处理（rpc 端口 clip ← 同名隧道）
  - step_id: "analyzer"
    action: "R2R.Analysis.VideoAnalyzer"
    waits: {start: "recorder"}
    inputs: { clip: "clip_blob" }
```

**数据流**：
```
camera ─┬→ (Stream) → display
        └→ (Stream) → recorder → (Blob) → analyzer
```

## 最佳实践

### 1. background 标记常驻步骤

```yaml
# 正确
- step_id: "sensor"
  action: "R2R.Sensor.Reader"
  background: true  # 常驻
  outputs: { out: "data" }

# 错误：生产者会阻塞会话
- step_id: "sensor"
  action: "R2R.Sensor.Reader"
  outputs: { out: "data" }
```

### 2. 采集与消费的生命周期

Stream 两端的运行时间需要重叠。既有 `waits: {start: producer}` 表达启动关系，消费者订阅状态则通过应用级就绪机制确认。

需要保留关键首帧时，应通过应用级就绪握手、重发或数据源快照组织；允许丢帧的传感器流则按新鲜度消费后续帧。新建图应按版本 2 的规则显式表达依赖，由依赖关系决定启动时机。

### 3. 使用语义化的隧道名

```yaml
# 正确（value 是隧道名，取有含义的名字）
outputs: { video: "video_stream", audio: "audio_stream" }

# 不好
outputs: { out1: "output1", out2: "output2" }
```

### 4. 端口名取语义名

```yaml
# 正确（key 是端口名，语义化）
outputs:
  video: "video_stream"
  audio: "audio_stream"
  metadata: "meta_stream"

# 不推荐（端口名无意义）
outputs: { p0: "stream0", p1: "stream1", p2: "stream2" }
```

### 5. 转换器标记 background

```yaml
# 正确：转换器常驻
- step_id: "filter"
  action: "R2R.Data.Filter"
  background: true
  inputs: { in: "raw" }
  outputs: { out: "filtered" }
```

### 6. 聚合器等待所有输入

```yaml
# 正确：AND 等待
- step_id: "fusion"
  waits:
    start:
      and: ["sensor_1", "sensor_2", "sensor_3"]
  inputs: { left: "data_1", right: "data_2", center: "data_3" }
```

## 常见错误

### 错误 1: 隧道名不匹配

```yaml
# 错误：两端隧道名（value）不一致，连不上
- step_id: "producer"
  outputs: { out: "data_stream" }   # 隧道名: data_stream

- step_id: "consumer"
  inputs: { in: "stream_data" }     # 隧道名: stream_data ← 不匹配！

# 正确：value 用同一个隧道名
- step_id: "producer"
  outputs: { out: "data_stream" }

- step_id: "consumer"
  inputs: { in: "data_stream" }     # 匹配
```

### 错误 2: 忘记 background

```yaml
# 错误：生产者阻塞会话
- step_id: "camera"
  action: "R2R.Camera.Capture"
  outputs: { video: "video" }

# 正确
- step_id: "camera"
  action: "R2R.Camera.Capture"
  background: true
  outputs: { video: "video" }
```

### 错误 3: 端口数量不匹配

```yaml
# 原语 spec 声明了两个输出端口
spec = {
    "outputs": [
        {"name": "video", "type": "r2r_msgs/msg/Json"},
        {"name": "audio", "type": "r2r_msgs/msg/Json"}
    ]
}

# 错误：只接了一个端口
outputs: { video: "video_stream" }

# 正确：spec 声明的端口都接上
outputs: { video: "video_stream", audio: "audio_stream" }
```

### 错误 4: 端口名取成无意义的下标

```yaml
# 不好：端口名用数字，代码里 get_*_stream("0") 难读
- step_id: "relay"
  action: "R2R.Data.Relay"
  inputs: { "0": "input_stream" }
  outputs: { "0": "output_stream" }

# 正确：端口名取语义名
- step_id: "relay"
  action: "R2R.Data.Relay"
  inputs: { in: "input_stream" }
  outputs: { out: "output_stream" }
```

**注意**：输入和输出的端口名在不同命名空间，即便同名也不冲突；但取语义名（`in`/`out`）比 `"0"` 清晰得多。

### 错误 5: Blob 端口漏声明 outputs/inputs

Blob 端口（`method: "rpc"`）必须像 stream 端口一样在 tasks.yaml 里按隧道名撮合，
否则生产者的 blob 无处可去、消费者 `get_blob(port=)` 取不到。

```yaml
# 错误：rpc 端口没接隧道，blob 传不过去
- step_id: "loader"
  action: "R2R.Model.Loader"
  # 漏了 outputs

# 正确：输出端口 model → 隧道，消费端用同名隧道接收
- step_id: "loader"
  action: "R2R.Model.Loader"
  outputs: { model: "model_blob" }
```

## 调试技巧

### 1. 检查隧道连接

```bash
# 查看日志中的流声明
grep "declare\|Stream\|topic" daemon.log
```

### 2. 检查传输方式

在原语中（实参 = 端口名，与 outputs 的 key 一致）：
```python
from r2r_worker_stream import transport_of

transport = transport_of("out")
print(f"Transport: {transport}")
```

在日志中：
```bash
grep "transport\|SHM\|Zenoh" daemon.log
```

### 3. 检查端口名

```python
# 在原语中打印端口
print(f"Outputs: {self.params.get('outputs', [])}")
print(f"Inputs: {self.params.get('inputs', [])}")
```

### 4. 验证数据流通

可以让生产者和消费者分别写出标记文件，核对发送、实际接收和传输方式。其中 `transport_of()` 是 `r2r_worker_stream` 的模块函数，需在 Worker 中绑定端口后调用，本地 SDK 测试则应替换该依赖。见[查询传输方式](stream-communication.md#查询传输方式)。

```python
from r2r_worker_stream import transport_of

# 生产者
result = {
    "sent": sent_count,
    "transport": transport_of("out")
}
with open("/tmp/producer.json", "w") as f:
    json.dump(result, f)

# 消费者
result = {
    "received": received_count,
    "first_id": first_msg_id
}
with open("/tmp/consumer.json", "w") as f:
    json.dump(result, f)
```

测试脚本：
```bash
SENT=$(python3 -c "import json; print(json.load(open('/tmp/producer.json'))['sent'])")
RECEIVED=$(python3 -c "import json; print(json.load(open('/tmp/consumer.json'))['received'])")

if [ $RECEIVED -eq $SENT ]; then
    echo "✓ 数据完整传输"
else
    echo "✗ 数据丢失: $SENT → $RECEIVED"
fi
```

## 相关文档

- [通信机制概览](overview.md)
- [Stream 通信详解](stream-communication.md)
- [Blob 传输详解](blob-transfer.md)
- [原语开发指南](primitive-guide.md)
- [完整示例](examples/simple-stream.md)

## 版本历史

- v1.0 (2026-09-07): 初始版本

---

**下一步**: [查看完整示例](examples/simple-stream.md) →
