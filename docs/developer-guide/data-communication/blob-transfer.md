# Blob 大数据块传输

如果下游需要完整读取一次执行产生的二进制结果，可把数据绑定到 Blob 端口，让任务通过端口连线和执行依赖交付产物。

## 什么是 Blob？

Blob（Binary Large Object）承载一次执行产生的大数据块。消费者在产物完整传输后再处理，而 Stream 的消费者会在生产期间持续读取数据。

### 典型场景

- **小型模型文件**: 图像识别模型、NLP 模型（< 100 MB）
- **高分辨率图像**: 相机拍摄的完整图像
- **录音文件**: 完整的音频记录
- **日志归档**: 完整的日志文件
- **数据集**: 训练数据、测试数据

### 大小限制

| 限制项 | 值 |
|-------|---|
| 单个 Blob 最大 | 512 MB |
| 推荐范围 | 1-100 MB |
| 超大文件（> 100 MB） | 见 [超大数据传输](large-data-transfer.md) |

**重要**：对于超大文件（如 VLA 模型权重），请使用 [分批传输机制](large-data-transfer.md)。

### 与 Stream 的区别

| 特性 | Blob | Stream |
|-----|------|--------|
| 数据模式 | 一次性完整块 | 连续流 |
| 传输时机 | 步骤完成后 | 步骤运行中 |
| 大小范围 | 1 MB - 100 MB | 持续、中等 |
| 分片 | 自动分片（512 KiB） | 不分片 |
| 完整性 | 保证完整 | 可能丢帧 |
| 跨节点 | ✓ 支持 | ✓ 支持 |

### 与端口 method 的关系

Blob 是 `method: "rpc"` 端口的底层传输通道，**与 stream 端口对称**：同一套
`inputs`/`outputs` 端口声明、同一套隧道名撮合，`method` 只决定传输语义——
`stream`（两端同时在世的活通道）还是 `rpc`（生产者完成后的产物）。

当端口在 spec 里声明 `method: "rpc"` 时，调度器**不建 stream 隧道**，数据改由 blob
承载：生产者用 `add_return_blob(data, port="model")` 把产出**绑定到输出端口**，
消费者用 `get_blob(port="weights")` **按自己声明的输入端口取**（经隧道名翻译到上游
输出端口）。

**Blob 与 Stream 均按声明端口路由**。每个 blob 全程携带它
属于哪个输出端口（`source_port`），消费端据此精确取用。语义模型是「一个输出端口 →
一个 blob」。端口 method 的完整说明见
[通信机制与端口 method](overview.md#stream-与-blob)，
底层路由设计见 [Blob 按端口路由](../../design/blob-port-routing.md)。

> **兼容下标取法**：`get_blob(index)` 不带 `port=` 时按下标取全部入参 blob 的
> 扁平列表，是向后兼容的旧行为。多上游时下标含义脆弱，**推荐用 `port=`**。分批传输
> 单端口多块的场景仍会用到下标，见 [超大数据传输](large-data-transfer.md)。

## 快速开始

### 最简单的 Blob 示例（按端口路由）

**生产者原语（产出 Blob 并绑定到输出端口）**：

```python
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Example.BlobProducer", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "生成并产出 Blob",
        "args": [
            {"name": "size", "type": "int", "default": 1024,
             "summary": "Blob 大小（字节）"}
        ],
        "inputs": [],
        "outputs": [
            # rpc 端口：数据走 blob 通道，不建 stream 隧道
            {"name": "model", "type": "r2r_msgs/msg/Bytes", "method": "rpc",
             "summary": "产出的二进制块"}
        ],
        "waits": [],
        "emits": []
    }
)
class BlobProducer(R2RPrimitiveBase):
    def execute(self):
        size = self.params.get("size", 1024)

        # 生成数据（示例：重复模式）
        data = bytes([(i % 256) for i in range(size)])

        # 产出 blob 并绑定到输出端口名 "model"
        # 可选带 name（自由标签）/ mime_type / shape
        self.add_return_blob(data, name="data.bin", mime_type="application/octet-stream",
                             port="model")

        print(f"[Producer] 产出 Blob: {size} 字节 → 端口 model", flush=True)
        return self.create_result(True, f"Generated blob of {size} bytes")

UserPrimitive = BlobProducer
```

**消费者原语（按输入端口取 Blob）**：

```python
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Example.BlobConsumer", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "接收并处理 Blob",
        "args": [],
        "inputs": [
            # rpc 输入端口：从此端口取上游产出的 blob
            {"name": "weights", "type": "r2r_msgs/msg/Bytes", "method": "rpc",
             "summary": "上游产出的二进制块"}
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }
)
class BlobConsumer(R2RPrimitiveBase):
    def execute(self):
        # 按输入端口名取 blob（返回 dict：含元数据 + "data" 键；无则 None）
        blob = self.get_blob(port="weights")
        if blob is None:
            return self.create_result(False, "端口 weights 没有 blob")

        data = blob["data"]            # bytes
        print(f"[Consumer] 收到 blob: {len(data)} 字节, "
              f"name={blob.get('name')!r}, port={blob.get('port')!r}", flush=True)

        # 大数据可只取字节、不取元数据：self.get_blob_data(port="weights")
        # 保存到文件
        with open("/tmp/received.bin", "wb") as f:
            f.write(data)

        return self.create_result(True, f"Received {len(data)} bytes")

UserPrimitive = BlobConsumer
```

**任务配置**：

```yaml
tasks:
  - id: "blob_demo"
    type: "graph"
    steps:
      - step_id: "producer"
        action: "R2R.Example.BlobProducer"
        params:
          size: 2097152  # 2 MB
        # 输出端口 model → 隧道名 model_link
        outputs:
          model: "model_link"

      - step_id: "consumer"
        action: "R2R.Example.BlobConsumer"
        waits:
          start: "producer"  # 等生产者完成（blob 惰性拉取）
        # 输入端口 weights ← 隧道名 model_link
        inputs:
          weights: "model_link"
```

示例先在两端 spec 的 `outputs` 和 `inputs` 声明 `method: "rpc"`，再在任务中把生产者的 `model` 和消费者的 `weights` 都连接到 `model_link`。生产者调用 `add_return_blob(data, port="model")` 绑定产物。由于 `waits` 让消费者等生产者完成后才运行，消费者此时可通过自己的 `weights` 端口调用 `get_blob()`，由运行时按隧道连线找到上游产物并按需拉取。

## Blob API 参考

以下方法在多进程 Worker 下由运行时注入到 `R2RPrimitiveBase`，原语内用 `self.` 调用。

### 生产者端 API

#### 产出返回 Blob

```python
self.add_return_blob(data, name="", mime_type="", shape=None, timestamp_us=0, port="")
```

**参数**：
- `data`：`bytes` / `bytearray` / `str`（必需）。`str` 按 UTF-8 编码。
  - 限制：单个 Blob 最大 512 MB；单个步骤最多 4096 个 Blob。
- `name`：`str`，自由标签（可选）。全程保留、随元数据回传，供消费端辨识；不参与路由。
- `mime_type`：`str`，内容类型（可选，如 `"application/octet-stream"`、`"image/jpeg"`）。
- `shape`：`list[int]`，张量/数组维度（可选，如 `[3, 224, 224]`）。
- `timestamp_us`：`int`，微秒时间戳（可选）。
- `port`：`str`，该 blob 绑定的**输出端口名**（须在 `spec.outputs` 中以 `method: "rpc"`
  声明）。用于 blob 按端口路由。留空 = 未声明端口，回落旧的按下标语义。

**返回**：`bool`，是否成功。

**语义**：一个输出端口对应一个最终 Blob，同一端口多次 `add_return_blob(port=...)` 会覆盖此前结果。多个有限产物应使用不同输出端口，连续产物应使用 Stream。

> **元数据**：通过 `name`（短标签）、`mime_type`、`shape` 等固定字段描述产物；
> 自定义结构化信息可编码进 `data`，例如使用自定义头部。

**示例**：

```python
# 从文件读取并产出到端口
with open("model.pth", "rb") as f:
    data = f.read()

self.add_return_blob(data, name="model.pth",
                     mime_type="application/octet-stream", port="model")
```

### 消费者端 API

#### 取单个 Blob（元数据 + 数据）

```python
blob = self.get_blob(port="weights")   # 按输入端口取（推荐）
blob = self.get_blob(index=0)          # 按下标取（兜底）
```

**参数**：`port`（输入端口名，推荐）或 `index`（下标，从 0 开始，兜底）。
**返回**：
- 成功：`dict`，含元数据字段 `name` / `mime_type` / `shape` / `timestamp_us` /
  `size` / `port`，外加一个 `"data"` 键（`bytes`）。
- 失败：`None`（端口无 blob / 下标越界）。

#### 取 Blob 元数据（不含数据）

```python
meta = self.get_blob_meta(port="weights")   # 或 index=0
```

**返回**：`dict`（上表中的元数据字段）或 `None`。该方法只读取元数据，适合在读取大载荷之前检查类型与大小。

#### 取 Blob 数据（仅字节）

```python
data = self.get_blob_data(port="weights")   # 或 index=0
```

**返回**：`bytes` 或 `None`。返回字节是数据副本。

#### 取全部 Blob

```python
blobs = self.get_blobs()   # list，每项同 get_blob()
```

**返回**：`list[dict]`，覆盖本步骤全部入参 blob（按下标顺序）。用于遍历所有上游产物。

#### 获取 Blob 数量

```python
count = self.blob_count()
```

**返回**：整数，当前可用的入参 Blob 数量。

## 使用模式

### 模式 1: 文件传输

**场景**：传输完整文件

```python
# 生产者：读取文件并产出到端口
with open("/path/to/file.dat", "rb") as f:
    data = f.read()

self.add_return_blob(data, name="file.dat",
                     mime_type="application/octet-stream", port="out")
```

```python
# 消费者：按端口取并保存
blob = self.get_blob(port="in")
if blob is not None:
    name = blob.get("name") or "blob.bin"
    with open(f"/output/{name}", "wb") as f:
        f.write(blob["data"])
    print(f"✓ 保存: /output/{name}")
```

> **完整性校验**：blob 底层分片传输已保证完整（缺片等待、超时失败）。若需业务层
> 校验，可把校验和作为 `name` 的一部分或编码进 `data` 头部——API 无独立 metadata
> 字段可放任意键值。

### 模式 2: 模型权重传输

**场景**：AI 模型部署

```python
# 生产者：序列化模型并产出
import io
import torch

model = torch.load("model.pth")
buffer = io.BytesIO()
torch.save(model.state_dict(), buffer)
data = buffer.getvalue()

self.add_return_blob(data, name="resnet50_state_dict",
                     mime_type="application/x-pytorch", port="model")
```

```python
# 消费者：按端口取并加载到 GPU
import io
import torch

blob = self.get_blob(port="weights")
if blob is not None:
    buffer = io.BytesIO(blob["data"])
    state_dict = torch.load(buffer)
    model.load_state_dict(state_dict)
    model.to("cuda")
    print("✓ 模型已加载到 GPU")
```

### 模式 3: 图像传输

**场景**：传输一张编码图像

```python
# 生产者：编码并产出
import cv2

success, encoded = cv2.imencode('.jpg', image, [cv2.IMWRITE_JPEG_QUALITY, 90])
if success:
    self.add_return_blob(encoded.tobytes(), name="frame.jpg",
                         mime_type="image/jpeg",
                         shape=[image.shape[0], image.shape[1]], port="image")
```

```python
# 消费者：按端口取并解码
import cv2
import numpy as np

blob = self.get_blob(port="image")
if blob is not None:
    nparr = np.frombuffer(blob["data"], np.uint8)
    image = cv2.imdecode(nparr, cv2.IMREAD_COLOR)
    print(f"✓ 解码图像 {image.shape}")
```

> **多张图像 / 分批**：一个端口对应一个 blob。要传多张图像，用多个输出端口，或改用
> 分批下标传输（见 [超大数据传输](large-data-transfer.md)），或打包成一个 blob
> （如 `pickle`/`tar`）再在消费端拆分。

### 模式 4: 压缩传输

**场景**：减少传输大小

```python
# 生产者：压缩后产出
import gzip

compressed = gzip.compress(large_data_bytes, compresslevel=6)
self.add_return_blob(compressed, name="data.gz",
                     mime_type="application/gzip", port="out")
```

```python
# 消费者：取出并解压（约定 name 后缀标识压缩）
import gzip

blob = self.get_blob(port="in")
if blob is not None:
    data = blob["data"]
    if (blob.get("name") or "").endswith(".gz"):
        data = gzip.decompress(data)
    process(data)
```

## 最佳实践

### DO（推荐）

#### 1. 按声明端口读取 Blob

```python
# 推荐：按声明的输入端口取，语义稳定
blob = self.get_blob(port="weights")

# 不推荐：按下标取，多上游时含义脆弱
blob = self.get_blob(index=0)
```

#### 2. 大数据只取字节

```python
# 大 blob 先读取元数据，再按需读取字节数据
meta = self.get_blob_meta(port="weights")
if meta and meta.get("size", 0) < 200 * 1024 * 1024:
    data = self.get_blob_data(port="weights")
```

#### 3. 检查返回值

```python
blob = self.get_blob(port="weights")
if blob is None:
    return self.create_result(False, "端口 weights 没有 blob")
data = blob["data"]
```

#### 4. 用 name / mime_type 携带辨识信息

```python
# 通过固定的 name、mime_type 字段携带元数据
self.add_return_blob(data, name="model_v1.pth",
                     mime_type="application/x-pytorch", port="model")
```

### 大小、传输方式与返回值处理

#### 1. 按单块容量限制组织数据

```python
# 单个 Blob 过大（可能失败）
huge_data = bytes(1024 * 1024 * 1024)  # 1 GB
self.add_return_blob(huge_data, port="out")

# 分批发送，见 large-data-transfer.md
```

**限制**：单个 Blob 最大 512 MB；单步最多 4096 个 Blob；总量建议 < 100 MB。

#### 2. 用 Stream 传输连续帧

```python
# 逐帧当 blob 发（低效，且一个端口只留最后一个）
for frame in video_frames:
    self.add_return_blob(frame, port="out")

# 用 Stream（method: "stream" 端口）
stream = self.get_output_stream("out")
for frame in video_frames:
    stream.send(frame)
```

#### 3. 检查读取结果

```python
# 检查 None
data = self.get_blob_data(port="weights")
if data is None:
    return self.create_result(False, "Missing blob on port weights")
process(data)
```

#### 4. 为多个产物分别声明端口

```python
# 一个输出端口 → 一个 blob。重复产出会覆盖前值，保留最后一个 blob
self.add_return_blob(a, port="model")
self.add_return_blob(b, port="model")  # 覆盖了 a

# 需要多个产物就声明多个端口
self.add_return_blob(a, port="model")
self.add_return_blob(b, port="config")
```

## 底层机制

### 分片传输

Blob 超过 512 KiB 时自动分片传输：

```
原始 Blob (2 MB)
    ↓
分片（512 KiB × 4）
    ↓
分片 0 → 网络传输 → 暂存
分片 1 → 网络传输 → 暂存
分片 2 → 网络传输 → 暂存
分片 3 → 网络传输 → 暂存
    ↓
重组 → 完整 Blob
```

**特点**：
- 框架自动完成分片与重组
- 支持乱序到达
- 缺片时等待
- 超时失败（不重试）

### 传输路径

**同节点**：
```
生产者 → add_return_blob(port=...)
    ↓
Worker 管道（二进制帧，携带 source_port）
    ↓
Daemon 暂存（BlobInbox）
    ↓
Worker 管道
    ↓
消费者 → get_blob(port=...)
```

**跨节点**：
```
生产者 → add_return_blob(port=...)
    ↓
Worker 管道
    ↓
Daemon A 暂存（BlobOutbox）
    ↓
Zenoh 分片传输（__blob_push__，响应携带 source_port）
    ↓
Daemon B 暂存（BlobInbox）
    ↓
Worker 管道
    ↓
消费者 → get_blob(port=...)
```

### 端口路由

每个 blob 全程携带 `source_port`（它属于哪个输出端口）。消费端 `get_blob(port="X")`
先把消费者输入端口名 `X` 经 `__blob_routes` 路由表翻译成上游输出端口名，再按
`source_port` 匹配。无路由表时（如手动引用生产者端口名）直接按 `source_port` 匹配。
详见 [Blob 按端口路由设计](../../design/blob-port-routing.md)。

### 缓冲与复制

Blob 数据会经过 Worker 管道、Daemon 缓冲与消费端解析，跨节点还包含网络传输。各环节按自身缓冲与解析流程管理数据，部署时应统计完整链路的复制和内存占用。选择单次产物大小时应测量实际内存峰值，模型文件部署和大数据处理见[大文件与资源分发](large-data-transfer.md)。

## 常见问题

### Q1: Blob 多大算合适？

单次 Blob 的大小应结合运行时载荷上限、可用内存和步骤超时预算确定。Blob 适合返回有限的二进制产物；连续音视频使用 Stream，模型权重部署使用文件传输与资源安装。

**选择大小时的考虑因素**：
- 内存占用：Blob 全部加载到内存
- 传输时间：大 Blob 阻塞后续步骤
- 失败代价：传输失败需要重传全部

### Q2: 如何传输超大文件（> 100 MB）？

文件部署和权重分发使用 [大文件与资源分发](large-data-transfer.md)中的文件传输或资源安装流程。
采用外部存储（S3/NFS）时，步骤可只传递引用，消费端再按引用读取：

```python
# 只传引用（元数据编码进 data 或用 name 承载路径约定）
import json
ref = json.dumps({"storage": "s3", "bucket": "b", "key": "k"}).encode()
self.add_return_blob(ref, name="external_ref", mime_type="application/json", port="ref")
```

```python
# 消费端解析引用后自行下载
blob = self.get_blob(port="ref")
import json
ref = json.loads(blob["data"])
# boto3.download_file(ref["bucket"], ref["key"], "local.dat")
```

### Q3: Blob 丢失怎么办？

**检查清单**：

1. **检查端口声明**：生产/消费端口都声明了 `method: "rpc"`？tasks.yaml 里隧道名撮合了？
2. **检查返回值**：
   ```python
   blob = self.get_blob(port="weights")
   if blob is None:
       print("端口 weights 没有 blob")
   ```
3. **检查日志**：
   ```bash
   grep -i "blob\|source_port" daemon.log
   ```
4. **检查大小限制**：单个 < 512 MB？单步 < 4096 个？
5. **检查网络**：跨节点时网络可达？防火墙是否阻止？

### Q4: 如何验证 Blob 完整性？

分片传输本身保证完整（缺片等待、超时失败，不会交付半个 blob）。业务层如需额外校验，
把校验和编码进 `data` 头部或放入 `name`：

```python
# 生产者：校验和放进 name
import hashlib
checksum = hashlib.sha256(data).hexdigest()[:16]
self.add_return_blob(data, name=f"file.dat#{checksum}", port="out")

# 消费者：比对
blob = self.get_blob(port="in")
name = blob.get("name", "")
if "#" in name:
    expected = name.rsplit("#", 1)[1]
    actual = hashlib.sha256(blob["data"]).hexdigest()[:16]
    assert actual == expected, "数据损坏"
```

### Q5: Python 和 C++ 原语间能传 Blob 吗？

可以。Blob 传输与原语类型无关，底层都是携带 `source_port` 的二进制数据。

```yaml
steps:
  - step_id: "cpp_producer"
    action: "R2R.Native.BlobProducer"  # C++ 原语
    outputs: {model: "link"}

  - step_id: "python_consumer"
    action: "R2R.Python.BlobConsumer"  # Python 原语
    waits: {start: "cpp_producer"}
    inputs: {weights: "link"}
```

## 性能参考

### 传输时间（跨节点，千兆网）

| Blob 大小 | 分片数 | 传输时间 | 带宽利用率 |
|----------|-------|---------|----------|
| 512 KB | 1 | ~5 ms | ~800 Mbps |
| 2 MB | 4 | ~20 ms | ~800 Mbps |
| 10 MB | 20 | ~100 ms | ~800 Mbps |
| 50 MB | 100 | ~500 ms | ~800 Mbps |
| 100 MB | 200 | ~1 s | ~800 Mbps |

### 内存占用

| 场景 | 内存占用 |
|-----|---------|
| 生产者 add_return_blob | ~1.5× Blob 大小 |
| 传输中（暂存区） | ~2× Blob 大小 |
| 消费者 get_blob_data | ~1.5× Blob 大小 |
| 峰值（生产+传输+消费） | ~5× Blob 大小 |

**建议**：单次传输 Blob 总量 < 可用内存 / 10

## 相关文档

- [通信机制概览](overview.md) - 三种通信方式对比
- [Stream 通信](stream-communication.md) - 流式数据传输
- [传输层机制](transport-layers.md) - 底层实现
- [原语开发指南](primitive-guide.md) - 开发 Blob 原语
- [超大数据分批传输](large-data-transfer.md) - 分片传输大文件
- [Blob 按端口路由设计](../../design/blob-port-routing.md) - 端口路由机制

## 版本历史

- v1.1 (2026-09-09): 按端口路由改造。修正 API（`add_return_blob(port=)` /
  `get_blob(port=)` / `get_blob_meta` / `get_blob_data`），移除不存在的
  `metadata=` 参数与 `blob_api_available()`，端口须在 outputs/inputs 声明。
- v1.0 (2026-09-07): 初始版本

---

**下一步**: [传输层机制详解](transport-layers.md) →
