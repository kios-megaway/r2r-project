# 数据通信原语开发指南

原语通过 Stream 端口持续收发数据，也可通过 Blob 端口交付一次执行产生的数据块。先按数据生命周期选择端口，再在 spec 中声明类型，由任务把生产者与消费者连接起来。

## 原语类型

先确定原语在数据路径上负责生产、消费还是转换，再按数据是持续传输还是一次交付选择下表中的模式。

| 类型 | 描述 | 示例 |
|-----|------|------|
| **纯计算** | 无数据输入输出 | 计算密集型任务 |
| **Stream 生产者** | 持续输出数据流 | 传感器、相机 |
| **Stream 消费者** | 持续接收数据流 | 显示、存储 |
| **Stream 转换器** | 输入+输出流 | 编解码、滤波 |
| **Blob 生产者** | 产出大数据块 | 模型加载、文件读取 |
| **Blob 消费者** | 接收大数据块 | 模型部署、文件保存 |
| **混合** | Stream + Blob | 录像（Stream输入+Blob输出） |

## 快速开始

### 模板 1: Stream 生产者

```python
import json
import r2r
from r2r import R2RPrimitiveBase
import time

@r2r.primitive(
    name="R2R.Sensor.MyReader", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "读取传感器数据并持续输出",
        "args": [
            {"name": "rate", "type": "number", "default": 10.0,
             "summary": "采样频率（Hz）"},
            {"name": "duration", "type": "number", "default": 10.0,
             "summary": "持续时间（秒）"}
        ],
        "inputs": [],
        "outputs": [
            {"name": "sensor_data", "type": "r2r_msgs/msg/Json", "summary": "传感器数据流"}
        ],
        "waits": [],
        "emits": []
    }
)
class MySensorReader(R2RPrimitiveBase):
    def execute(self):
        rate = self.params.get("rate", 10.0)
        duration = self.params.get("duration", 10.0)
        
        # 获取输出流（端口名 "sensor_data" 与 spec / 任务配置一致）
        stream = self.get_output_stream("sensor_data")
        
        interval = 1.0 / rate
        end_time = time.time() + duration
        msg_id = 0
        
        print(f"[MySensorReader] 开始采集，频率={rate}Hz", flush=True)
        
        # 持续发送
        while time.time() < end_time and not r2r.is_cancelled():
            # 读取传感器（示例：模拟数据）
            sensor_value = self.read_sensor()  # 你的传感器读取逻辑
            
            # 构造消息
            msg = {
                "id": msg_id,
                "timestamp": time.time(),
                "value": sensor_value
            }
            
            # 发布
            stream.write(msg)
            msg_id += 1
            
            time.sleep(interval)
        
        print(f"[MySensorReader] 采集完成，共 {msg_id} 条", flush=True)
        return self.create_result(True, f"Collected {msg_id} samples")
    
    def read_sensor(self):
        # TODO: 替换为实际传感器读取
        import random
        return random.random() * 100

UserPrimitive = MySensorReader
```

**配置**：
```yaml
- step_id: "sensor"
  action: "R2R.Sensor.MyReader"
  background: true  # 常驻步骤
  params:
    rate: 10.0
    duration: 60.0
  outputs: { sensor_data: "sensor_data" }
```

### 模板 2: Stream 消费者

```python
import json
import r2r
from r2r import R2RPrimitiveBase
import time

@r2r.primitive(
    name="R2R.Processor.MyProcessor", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "接收并处理数据流",
        "args": [
            {"name": "duration", "type": "number", "default": 60.0,
             "summary": "处理时长（秒）"}
        ],
        "inputs": [
            {"name": "data_in", "type": "r2r_msgs/msg/Json", "summary": "输入数据流"}
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }
)
class MyProcessor(R2RPrimitiveBase):
    def execute(self):
        duration = self.params.get("duration", 60.0)
        
        # 获取输入流（端口名 "data_in" 与 spec / 任务配置一致）
        stream = self.get_input_stream("data_in")
        
        received = 0
        end_time = time.time() + duration
        
        print(f"[MyProcessor] 开始处理，时长={duration}s", flush=True)
        
        # 持续接收
        while time.time() < end_time and not r2r.is_cancelled():
            payload = stream.read(timeout_ms=1000)
            if payload is not None:
                msg = json.loads(payload)
                # 处理消息
                self.process_message(msg)
                received += 1
        
        print(f"[MyProcessor] 处理完成，共 {received} 条", flush=True)
        return self.create_result(True, f"Processed {received} messages")
    
    def process_message(self, msg):
        # TODO: 替换为实际处理逻辑
        value = msg.get("value", 0)
        # 处理 value...
        pass

UserPrimitive = MyProcessor
```

**配置**：
```yaml
- step_id: "processor"
  action: "R2R.Processor.MyProcessor"
  waits: {start: "sensor"}  # 等传感器启动
  params:
    duration: 65.0
  inputs: { data_in: "sensor_data" }
```

### 模板 3: Stream 转换器

```python
import json
import r2r
from r2r import R2RPrimitiveBase
import time

@r2r.primitive(
    name="R2R.Transform.MyFilter", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "数据流滤波器",
        "args": [
            {"name": "threshold", "type": "number", "default": 50.0,
             "summary": "阈值"}
        ],
        "inputs": [
            {"name": "raw", "type": "r2r_msgs/msg/Json", "summary": "原始数据"}
        ],
        "outputs": [
            {"name": "filtered", "type": "r2r_msgs/msg/Json", "summary": "过滤后数据"}
        ],
        "waits": [],
        "emits": []
    }
)
class MyFilter(R2RPrimitiveBase):
    def execute(self):
        threshold = self.params.get("threshold", 50.0)
        
        # 获取输入和输出流（端口名与 spec 声明一致）
        input_stream = self.get_input_stream("raw")
        output_stream = self.get_output_stream("filtered")
        
        processed = 0
        passed = 0
        
        print(f"[MyFilter] 开始过滤，阈值={threshold}", flush=True)
        
        # 转换循环
        while not r2r.is_cancelled():
            payload = input_stream.read(timeout_ms=1000)
            if payload is not None:
                msg = json.loads(payload)
                processed += 1
                
                # 过滤逻辑
                value = msg.get("value", 0)
                if value >= threshold:
                    # 通过阈值，输出
                    output_stream.write({
                        "id": passed,
                        "original_id": msg.get("id"),
                        "value": value
                    })
                    passed += 1
        
        print(f"[MyFilter] 完成，处理 {processed} 条，通过 {passed} 条", flush=True)
        return self.create_result(True, f"{passed}/{processed} passed")

UserPrimitive = MyFilter
```

**配置**：
```yaml
steps:
  - step_id: "sensor"
    action: "R2R.Sensor.MyReader"
    background: true
    outputs: { sensor_data: "raw_data" }
  
  - step_id: "filter"
    action: "R2R.Transform.MyFilter"
    waits: {start: "sensor"}
    background: true
    params:
      threshold: 50.0
    inputs: { raw: "raw_data" }
    outputs: { filtered: "filtered_data" }
  
  - step_id: "logger"
    action: "R2R.Storage.Logger"
    waits: {start: "filter"}
    inputs: { in: "filtered_data" }
```

### 模板 4: Blob 生产者

```python
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Model.Loader", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "加载模型文件",
        "args": [
            {"name": "model_path", "type": "string",
             "summary": "模型文件路径"}
        ],
        "inputs": [],
        "outputs": [
            {"name": "model", "type": "r2r_msgs/msg/Bytes", "method": "rpc",
             "summary": "模型权重字节"}
        ],
        "waits": [],
        "emits": []
    }
)
class ModelLoader(R2RPrimitiveBase):
    def execute(self):
        model_path = self.params.get("model_path")
        
        if not model_path:
            return self.create_result(False, "model_path is required")
        
        # 读取模型文件
        try:
            with open(model_path, "rb") as f:
                model_data = f.read()
        except Exception as e:
            return self.create_result(False, f"Failed to load: {e}")
        
        # 计算校验和（约定编码进 name，API 无任意 metadata 参数）
        import hashlib
        checksum = hashlib.sha256(model_data).hexdigest()[:16]
        filename = model_path.split("/")[-1]
        
        # 产出 Blob 并绑定到输出端口 model
        self.add_return_blob(model_data, name=f"{filename}#{checksum}",
                             mime_type="application/octet-stream", port="model")
        
        print(f"[ModelLoader] 加载模型: {model_path}, {len(model_data)} 字节", flush=True)
        return self.create_result(True, f"Loaded {len(model_data)} bytes")

UserPrimitive = ModelLoader
```

**配置**：
```yaml
- step_id: "load_model"
  action: "R2R.Model.Loader"
  params:
    model_path: "/models/resnet50.pth"
  outputs: { model: "model_blob" }   # rpc 输出端口 → 隧道
```

### 模板 5: Blob 消费者

```python
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Model.Deployer", version="0.1.0", author="R2R",
    cost=0.1,
    spec={
        "summary": "部署模型到 GPU",
        "args": [],
        "inputs": [
            {"name": "weights", "type": "r2r_msgs/msg/Bytes", "method": "rpc",
             "summary": "模型权重字节"}
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }
)
class ModelDeployer(R2RPrimitiveBase):
    def execute(self):
        # 按输入端口取 blob（返回 dict 含 "data"；无则 None）
        blob = self.get_blob(port="weights")
        if blob is None:
            return self.create_result(False, "No model blob received")
        
        data = blob["data"]
        name = blob.get("name", "")
        
        # 验证校验和（生产者把校验和编码进了 name）
        if "#" in name:
            import hashlib
            expected = name.rsplit("#", 1)[1]
            actual = hashlib.sha256(data).hexdigest()[:16]
            if actual != expected:
                return self.create_result(False, "校验和不匹配")
        
        # 部署到 GPU
        success = self.deploy_to_gpu(data, blob)
        if success:
            print(f"✓ 模型已部署: {name}", flush=True)
        
        return self.create_result(success, "Deployed" if success else "Deploy failed")
    
    def deploy_to_gpu(self, data, meta):
        # TODO: 实际部署逻辑
        import torch
        import io
        
        try:
            buffer = io.BytesIO(data)
            state_dict = torch.load(buffer)
            # 加载到模型...
            return True
        except Exception as e:
            print(f"部署失败: {e}", flush=True)
            return False

UserPrimitive = ModelDeployer
```

**配置**：
```yaml
steps:
  - step_id: "load_model"
    action: "R2R.Model.Loader"
    params:
      model_path: "/models/resnet50.pth"
    outputs: { model: "model_blob" }    # rpc 输出端口 → 隧道
  
  - step_id: "deploy_model"
    action: "R2R.Model.Deployer"
    waits: {start: "load_model"}
    inputs: { weights: "model_blob" }   # rpc 输入端口 ← 同名隧道
```

## API 详细说明

### Stream API

#### 获取 Stream

```python
# 输出流
stream = self.get_output_stream(port_name)

# 输入流
stream = self.get_input_stream(port_name)
```

**端口名规则**：
- 数组形式：`outputs: ["stream"]` → 端口名 `"0"`
- 对象形式：`outputs: {video: "stream"}` → 端口名 `"video"`

#### 发布消息

```python
stream.write(data)
```

接受消息对象、`dict`、`list`、`str` 和字节数据，并按端口声明校验。结构化端口优先传消息对象或符合字段的字典；JSON 端口的字典和列表沿用 UTF-8 JSON 文本。标量值应先构造成声明的消息或序列化为文本。返回布尔结果，类型错误等情况会抛出异常。

#### 接收消息

```python
msg = stream.read(timeout_ms=1000)
```

**返回值**：
- R2RM 帧：消息对象。
- 旧格式文本或字节：`bytes`；本节 JSON 端口示例通过 `json.loads()` 解码。
- 超时或关闭后无数据：`None`。

完整编码规则及 `read_msg()`、`read_raw()` 见[端口类型](port-types.md)。

#### 查询信息

端口在 Worker 中绑定后，可调用 `r2r_worker_stream` 模块的 `transport_of()` 查询当前传输方式。本地 SDK 测试需替换这项 Worker 依赖。诊断示例见[查询传输方式](stream-communication.md#查询传输方式)。

```python
from r2r_worker_stream import transport_of, get_stats

# 传输方式
transport = transport_of(port_name)  # "shm" 或 "zenoh"

# SHM 统计
pub_count = get_stats()["shm_publishers"]
sub_count = get_stats()["shm_subscribers"]
dropped = get_stats()["shm_dropped"]
```

### Blob API

Blob 端口须在 spec 声明 `method: "rpc"`，并在 tasks.yaml 按隧道名撮合。完整说明见
[Blob 传输](blob-transfer.md)。

#### 产出返回 Blob（绑定输出端口）

```python
self.add_return_blob(data, name="", mime_type="", shape=None, timestamp_us=0, port="")
```

**参数**：
- `data`：`bytes` / `bytearray` / `str`（必需；str 按 UTF-8 编码）
- `name` / `mime_type` / `shape` / `timestamp_us`：可选固定元数据字段（**无任意 metadata 字典**）
- `port`：绑定的输出端口名（须在 `spec.outputs` 以 `method: "rpc"` 声明）

一个输出端口对应一个 blob；同端口重复产出时，后值覆盖前值。

#### 取单个 Blob（按端口）

```python
blob = self.get_blob(port="weights")   # 返回 dict：元数据 + "data"（bytes）；无则 None
data = blob["data"]
```

#### 取元数据 / 数据（按端口）

```python
meta = self.get_blob_meta(port="weights")   # dict，不含 data；字段 name/mime_type/shape/timestamp_us/size/port
data = self.get_blob_data(port="weights")   # bytes（大数据优先读取字节数据）
```

#### 遍历 / 计数（兜底）

```python
count = self.blob_count()                    # 入参 blob 数量
blobs = self.get_blobs()                      # list，每项同 get_blob()
blob = self.get_blob(index=0)                 # 下标取（兜底，多上游时含义脆弱）
```

### 取消检查

```python
if r2r.is_cancelled():
    # 清理并退出
    break
```

**使用场景**：
- 所有循环中
- 长时间操作前
- 阻塞调用间隙

### 结果创建

```python
# 成功
result = self.create_result(True, "Success message")

# 失败
result = self.create_result(False, "Error message")

# 添加数据
result.add_data("key", "value")
return result
```

## 最佳实践

### 1. Spec 声明完整

```python
spec={
    "summary": "原语功能描述（必需）",
    "args": [
        {"name": "param", "type": "string", "default": "value",
         "summary": "参数说明"}
    ],
    "inputs": [
        {"name": "port", "type": "r2r_msgs/msg/Json", "summary": "输入说明"}
    ],
    "outputs": [
        {"name": "port", "type": "r2r_msgs/msg/Json", "summary": "输出说明"}
    ],
    "waits": [],   # 等待的信号端口
    "emits": []    # 发出的信号端口
}
```

### 2. 检查取消标志

```python
# 正确
while not r2r.is_cancelled():
    # 循环体
    pass

# 错误
while True:
    # 无法取消
    pass
```

### 3. 处理 `None` 返回

```python
# 正确
msg = stream.read(timeout_ms=1000)
if msg:
    process(msg)
# None 是正常的超时，继续

# 错误
msg = stream.read(timeout_ms=1000)
process(msg)  # msg 可能是 None
```

### 4. 使用合理的超时

```python
# 短超时：快速响应取消
msg = stream.read(timeout_ms=100)

# 长超时：减少 CPU 占用
msg = stream.read(timeout_ms=5000)
```

### 5. 写入测试结果文件

```python
from r2r_worker_stream import transport_of

import json

result = {
    "transport": transport_of("out"),
    "sent": sent_count,
    "received": received_count,
    "first_id": first_msg_id,
    "pid": __import__("os").getpid()
}

with open("/tmp/test_result.json", "w") as f:
    json.dump(result, f, indent=2)
```

### 6. 添加清晰的日志

```python
print(f"[MySensor] 开始采集，频率={rate}Hz", flush=True)
print(f"[MySensor] 发送消息 {msg_id}: {msg}", flush=True)
print(f"[MySensor] 完成，共 {msg_id} 条", flush=True)
```

**注意**：
- 使用 `flush=True` 确保立即输出
- 包含原语名称便于识别
- 关键步骤和结果都记录

### 7. 错误处理

```python
try:
    data = process_data(raw)
except Exception as e:
    print(f"处理失败: {e}", flush=True)
    return self.create_result(False, f"Processing failed: {e}")
```

### 8. 参数验证

```python
def execute(self):
    # 验证必需参数
    model_path = self.params.get("model_path")
    if not model_path:
        return self.create_result(False, "model_path is required")
    
    # 检查采样率区间
    rate = self.params.get("rate", 10.0)
    if rate <= 0 or rate > 1000:
        return self.create_result(False, f"rate must be in (0, 1000], got {rate}")
    
    # 正常执行
    # ...
```

## 常见错误

### 错误 1: 端口名与 spec 不一致

```python
# spec: "outputs": [{"name": "out", ...}]   # 端口名是 out

# 错误：实参写成隧道名或别的，找不到端口
stream = self.get_output_stream("data_stream")  # 找不到

# 正确：实参 = spec 里声明的端口名
stream = self.get_output_stream("out")
```

### 错误 2: 忘记 `background: true`

```yaml
# 错误：生产者会阻塞会话
- step_id: "sensor"
  action: "R2R.Sensor.Reader"
  outputs: { out: "data" }

# 正确
- step_id: "sensor"
  action: "R2R.Sensor.Reader"
  background: true  # 常驻
  outputs: { out: "data" }
```

### 错误 3: 序列化不支持的类型

```python
class MyClass:
    pass

# 错误
stream.write(MyClass())  # 无法序列化

# 正确
stream.write({
    "type": "MyClass",
    "data": {...}
})
```

### 错误 4: Blob 没检查返回值

```python
# 错误：按下标取且不检查（多上游时下标含义脆弱，且可能为 None）
data = self.blob_data(0)  # 方法名也错：应为 get_blob_data

# 正确：按输入端口取，并检查 None
data = self.get_blob_data(port="weights")
if data is not None:
    process(data)
```

### 错误 5: 忘记 UserPrimitive 别名

```python
@r2r.primitive(...)
class MySensor(R2RPrimitiveBase):
    # ...

# 错误：Worker 找不到
# （缺少别名）

# 正确：添加别名
UserPrimitive = MySensor
```

## 相关文档

- [Stream 通信详解](stream-communication.md)
- [Blob 传输详解](blob-transfer.md)
- [任务配置指南](task-configuration.md)
- [完整示例](examples/simple-stream.md)

## 版本历史

- v1.0 (2026-09-07): 初始版本

---

**下一步**: [任务配置指南](task-configuration.md) →
