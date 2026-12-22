# 任务配置中Stream/Blob/RPC模式的设计改进建议

## 当前设计问题分析

### 问题1：inputs/outputs 混淆三种模式

**当前设计**：
```yaml
steps:
  - step_id: "producer"
    outputs: ["data"]  # 这是stream？还是blob？还是RPC返回值？
  
  - step_id: "consumer"
    inputs: ["data"]   # 同样不清楚是什么模式
```

**问题**：
- ❌ 无法从配置文件看出数据传输模式
- ❌ Stream、Blob、RPC三种模式混在一起
- ❌ 系统需要通过原语实现来推断传输方式

### 问题2：connections 字段的作用不明确

查看代码发现：
1. **`connections` 是可选的**，系统会自动从 `inputs`/`outputs` 推断连接
2. **当前实现中几乎所有任务配置都不使用 `connections`**
3. `connections` 可能是早期设计遗留，但未被充分使用

---

## 改进建议：显式区分三种传输模式

### 方案A：使用独立字段区分（推荐）

```yaml
tasks:
  - id: "sensor_pipeline"
    name: "传感器处理流水线"
    type: "graph"
    
    steps:
      # Stream模式：使用 stream_outputs
      - step_id: "camera"
        action: "R2R.Sensor.Camera"
        background: true
        params:
          fps: 30
        stream_outputs:
          - port: "frames"
            topic: "camera/raw"  # 可选：显式指定topic
      
      # Stream模式：使用 stream_inputs
      - step_id: "detector"
        action: "R2R.Vision.Detector"
        depends_on: ["camera"]
        stream_inputs:
          - port: "input_frames"
            from: "camera.frames"
        # RPC模式：使用传统的outputs（返回值）
        outputs:
          detection_result: "detections"
      
      # Blob模式：使用 blob_inputs
      - step_id: "model_loader"
        action: "R2R.ML.LoadModel"
        params:
          model_path: "/models/yolo.onnx"
        blob_outputs:
          - port: "model_weights"
      
      - step_id: "inference"
        action: "R2R.ML.Inference"
        blob_inputs:
          - port: "model"
            from: "model_loader.model_weights"
        stream_inputs:
          - port: "frames"
            from: "camera.frames"
```

**优点**：
- ✅ 一目了然区分三种模式
- ✅ 配置文件自解释
- ✅ 易于验证和报错

**缺点**：
- ⚠️ 需要重构现有代码
- ⚠️ 配置文件略显冗长

---

### 方案B：使用类型注解

```yaml
steps:
  - step_id: "camera"
    action: "R2R.Sensor.Camera"
    outputs:
      - name: "frames"
        type: "stream"      # 显式标记类型
        topic: "camera/raw"
  
  - step_id: "detector"
    action: "R2R.Vision.Detector"
    inputs:
      - name: "input_frames"
        type: "stream"
        from: "camera.frames"
    outputs:
      - name: "result"
        type: "rpc"         # RPC返回值
```

**优点**：
- ✅ 兼容现有结构
- ✅ 显式标记类型

**缺点**：
- ⚠️ 仍然混在一起，只是加了标记
- ⚠️ 容易忘记写type导致歧义

---

### 方案C：推断+显式覆盖（最小改动）

**默认行为**：
- `background: true` 的步骤 → 自动推断为Stream Producer
- 有 `depends_on` background步骤 → 自动推断为Stream Consumer
- 普通步骤 → RPC模式
- 显式传递blob → Blob模式

**显式覆盖**：
```yaml
steps:
  - step_id: "camera"
    action: "R2R.Sensor.Camera"
    background: true
    outputs: ["frames"]
    # 系统自动推断：这是stream输出
  
  - step_id: "detector"
    action: "R2R.Vision.Detector"
    depends_on: ["camera"]
    inputs: ["frames"]
    # 系统自动推断：这是stream输入（因为依赖background步骤）
    
  - step_id: "loader"
    action: "R2R.ML.LoadModel"
    outputs: ["model"]
    transfer_mode: "blob"  # 显式指定：这是blob而非RPC返回值
  
  - step_id: "inference"
    action: "R2R.ML.Inference"
    inputs: ["model"]
    input_modes:
      model: "blob"  # 显式指定：model输入是blob模式
```

**优点**：
- ✅ 最小改动
- ✅ 兼容现有配置
- ✅ 90%场景无需显式标记

**缺点**：
- ⚠️ 推断规则复杂
- ⚠️ 边界情况仍有歧义

---

## connections 字段的作用

### 当前实现分析

查看代码 `task_config_enhancer.cpp`：

```cpp
std::vector<PortConnection> parse_connections(const nlohmann::json& plan) {
    // 1. 首先从 connections 字段解析显式连接
    if (plan.contains("connections")) {
        // 解析 from_step/from_port -> to_step/to_port
    }
    
    // 2. 如果没有connections，从 inputs/outputs 自动推断
    for (const auto& step : plan["steps"]) {
        if (step.contains("inputs")) {
            // 根据别名查找对应的output
            // 自动建立连接
        }
    }
}
```

**结论**：
- `connections` 是**可选的显式连接定义**
- 大多数情况下系统会**自动推断连接**
- `connections` 主要用于：
  1. 复杂的多对多连接
  2. 需要显式控制端口映射
  3. 避免别名冲突

### connections 的实际价值

**场景1：扇出（一对多）**
```yaml
# 不使用connections（隐式）
- step_id: "producer"
  outputs: ["data"]

- step_id: "consumer1"
  inputs: ["data"]  # 自动连接到 producer.data

- step_id: "consumer2"
  inputs: ["data"]  # 也自动连接到 producer.data

# 使用connections（显式）
connections:
  - from: "producer.data"
    to: "consumer1.input"
  - from: "producer.data"
    to: "consumer2.input"
```

**场景2：端口重命名**
```yaml
# producer输出叫 "camera_frames"
# consumer输入叫 "input_images"
# 需要映射

connections:
  - from: "camera.camera_frames"
    to: "detector.input_images"
```

**场景3：避免歧义**
```yaml
# 当有多个producer产生同名输出时
- step_id: "camera1"
  outputs: ["frames"]

- step_id: "camera2"
  outputs: ["frames"]

- step_id: "fusion"
  inputs: ["left", "right"]

# 必须用connections明确指定
connections:
  - from: "camera1.frames"
    to: "fusion.left"
  - from: "camera2.frames"
    to: "fusion.right"
```

---

## 推荐方案总结

### 短期建议（最小改动）

**保持当前设计**，但：
1. ✅ 文档中明确说明推断规则
2. ✅ 添加 `transfer_mode` 字段用于显式覆盖
3. ✅ `connections` 保留但标记为可选高级特性

```yaml
steps:
  # Stream模式（自动推断）
  - step_id: "sensor"
    background: true  # 关键：标记为常驻
    outputs: ["data"]
  
  - step_id: "processor"
    depends_on: ["sensor"]  # 关键：依赖background步骤
    inputs: ["data"]
  
  # Blob模式（显式标记）
  - step_id: "model"
    outputs: ["weights"]
    transfer_mode: "blob"  # 新增：显式指定blob模式
  
  - step_id: "inference"
    inputs: ["weights"]
    input_modes:
      weights: "blob"  # 新增：指定特定输入的模式
```

### 长期建议（重构）

**分离三种传输模式**：

```yaml
steps:
  - step_id: "camera"
    action: "R2R.Sensor.Camera"
    background: true
    
    # Stream输出
    streams:
      outputs:
        - port: "frames"
          topic: "camera/raw"  # 可选
    
    # Blob输出（如果需要）
    blobs:
      outputs:
        - port: "calibration"
    
    # RPC返回值
    returns: ["status"]
  
  - step_id: "detector"
    action: "R2R.Vision.Detector"
    depends_on: ["camera"]
    
    # Stream输入
    streams:
      inputs:
        - port: "input"
          from: "camera.frames"
    
    # Blob输入
    blobs:
      inputs:
        - port: "model"
          from: "model_loader.weights"
    
    # RPC返回值
    returns: ["detections"]
```

---

## 建议

基于您的反馈，我建议：

### 立即行动
1. ✅ 保留当前的 `inputs/outputs` 设计（兼容性）
2. ✅ 添加文档明确说明推断规则
3. ✅ 添加 `transfer_mode` 和 `input_modes` 字段用于显式覆盖
4. ✅ 在文档中说明 `connections` 的使用场景

### 中期规划
1. 🔄 考虑方案A（独立字段）作为下一代配置格式
2. 🔄 提供配置迁移工具
3. 🔄 新旧格式并存一段时间

### 您的选择？

您倾向于：
- **方案A**：重构，独立字段（`stream_inputs`, `blob_inputs` 等）
- **方案B**：添加类型注解（`type: "stream"`）
- **方案C**：保持现状 + 显式覆盖（`transfer_mode`）

请告诉我您的想法，我可以据此提供更详细的实现方案。
