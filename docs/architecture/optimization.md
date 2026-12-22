# R2R架构优化方案 v1.0

## 一、优化目标

1. **统一步骤配置结构**：所有步骤使用一致的字段（step_id, action, depends_on, params, inputs, outputs）
2. **简化数据传递机制**：移除复杂的变量引用（`${variable}`），采用明确的端口连接
3. **强类型输入输出系统**：在原语定义中声明类型，编译时验证类型匹配
4. **自动序列化/反序列化**：原语代码中直接访问强类型对象，无需手动解析

---

## 二、原语定义：输入输出类型系统

### 2.1 原语Spec规范

每个输入/输出端口包含三个字段：

```python
{
    "name": "detections",      # 必需，端口名称
    "type": "Detections2D",    # 必需，数据类型
    "summary": "检测输入"       # 必需，端口描述
}
```

**注意**：旧版本中的 `"required"` 字段已废弃，不再使用。

### 2.2 Python原语示例

```python
# 文件：r2r/primitives/python/R2R_Vision_Detect.py
import r2r
from r2r.base import R2RPrimitiveBase
from r2r.types import Image, Detections2D, BoundingBox2D

@r2r.primitive(
    name="R2R.Vision.Detect",
    cost=0.8,
    spec={
        "summary": "YOLOv8目标检测",
        "args": [
            {"name": "model", "type": "string", "default": "yolov8n.pt", 
             "summary": "模型路径"}
        ],
        "inputs": [
            {"name": "image", "type": "Image", "summary": "输入图像流"}
        ],
        "outputs": [
            {"name": "detections", "type": "Detections2D", "summary": "检测结果"}
        ],
        "emits": [],
        "waits": []
    }
)
class VisionDetectPrimitive(R2RPrimitiveBase):
    def execute(self, params):
        model = self.load_model(params.get("model", "yolov8n.pt"))
        
        frame_count = 0
        while True:
            # 自动接收并反序列化为Image对象
            image = self.inputs["image"]
            if image is None:
                break
            
            # 执行检测
            boxes = model.detect(image.data)
            
            # 构造检测结果
            detections = Detections2D(
                boxes=[
                    BoundingBox2D(
                        x_min=box[0], y_min=box[1],
                        x_max=box[2], y_max=box[3],
                        confidence=box[4], label=box[5]
                    ) for box in boxes
                ],
                image_id=f"frame_{frame_count}",
                timestamp_us=self.get_time_us()
            )
            
            # 自动序列化并发送
            self.outputs["detections"] = detections
            
            frame_count += 1
            self.inputs.clear_cache()  # 流式处理需要清除缓存
        
        return self.create_result(True, f"Processed {frame_count} frames")
```

### 2.3 C++原语示例

```cpp
// 文件：r2r/r2r_core/src/primitives/vision/detect.cpp
#include "r2r/core/primitives.hpp"
#include "r2r/types/vision.hpp"

namespace r2r::primitives {

class VisionDetectPrimitive : public PrimitiveInterface {
public:
    nlohmann::json get_profiles() override {
        return {
            {"name", "R2R.Vision.Detect"},
            {"summary", "YOLOv8目标检测"},
            {"inputs", json::array({
                {
                    {"name", "image"},
                    {"type", "Image"},
                    {"summary", "输入图像流"}
                }
            })},
            {"outputs", json::array({
                {
                    {"name", "detections"},
                    {"type", "Detections2D"},
                    {"summary", "检测结果"}
                }
            })},
            {"emits", json::array()},
            {"waits", json::array()}
        };
    }

    ExecutionResult execute(const ExecutionContext& ctx) override {
        int frame_count = 0;
        
        while (true) {
            // 自动反序列化为Image对象
            auto image = get_input<Image>("image");
            if (!image) break;
            
            // 执行检测
            auto boxes = detect(*image);
            
            // 构造并发送检测结果
            Detections2D detections;
            detections.boxes = boxes;
            detections.image_id = "frame_" + std::to_string(frame_count);
            
            set_output("detections", detections);
            frame_count++;
        }
        
        return ExecutionResult::ok("Processed " + std::to_string(frame_count) + " frames");
    }
};

} // namespace r2r::primitives

REGISTER_PRIMITIVE(r2r::primitives::VisionDetectPrimitive, "R2R.Vision.Detect")
```

---

## 三、任务配置：统一的输入输出语法

### 3.1 配置语法

```yaml
steps:
  - step_id: "步骤标识"
    action: "原语名称"
    depends_on: ["依赖步骤"]  # 可选
    params:                   # 可选
      key: value
    inputs:                   # 可选
      端口名: 步骤ID.输出别名
    outputs:                  # 可选
      端口名: 输出别名
```

**关键规则**：
- `outputs`: 格式为 `端口名: 别名`，每个输出有唯一别名
- `inputs`: 格式为 `端口名: 步骤ID.别名`，明确指定数据来源
- 使用缩进而非列表，更清晰

### 3.2 完整示例

```yaml
tasks:
  - id: "vision_pipeline"
    name: "视觉感知流水线"
    type: "graph"
    steps:
      # 步骤1：相机采集
      - step_id: "camera"
        action: "R2R.Sensor.Camera"
        params:
          device: "/dev/video0"
          fps: 30
        outputs:
          image: cam_rgb              # 端口"image" → 别名"cam_rgb"
          
      # 步骤2：目标检测
      - step_id: "detect"
        action: "R2R.Vision.Detect"
        depends_on: ["camera"]
        params:
          model: "yolov8n.pt"
        inputs:
          image: camera.cam_rgb       # 从camera.cam_rgb获取
        outputs:
          detections: det_result      # 端口"detections" → 别名"det_result"
          
      # 步骤3：目标跟踪
      - step_id: "track"
        action: "R2R.Vision.Track"
        depends_on: ["detect"]
        inputs:
          detections: detect.det_result  # 从detect.det_result获取
        outputs:
          tracks: track_result
          
      # 步骤4：可视化（多输入示例）
      - step_id: "visualize"
        action: "R2R.Vision.Draw"
        depends_on: ["camera", "track"]
        inputs:
          image: camera.cam_rgb          # 原始图像
          tracks: track.track_result     # 跟踪结果
        outputs:
          annotated: vis_result
```

### 3.3 复杂场景：分支和融合

```yaml
steps:
  # 数据源
  - step_id: "camera"
    action: "R2R.Sensor.Camera"
    outputs:
      image: cam_img
      camera_info: cam_calib
      
  - step_id: "lidar"
    action: "R2R.Sensor.Lidar"
    outputs:
      points: lidar_pts
      
  # 分支A：2D检测
  - step_id: "detect_2d"
    action: "R2R.Vision.Detect"
    depends_on: ["camera"]
    inputs:
      image: camera.cam_img
    outputs:
      detections: det_2d
      
  # 分支B：3D检测（融合）
  - step_id: "detect_3d"
    action: "R2R.Fusion.CameraLidar"
    depends_on: ["camera", "lidar"]
    inputs:
      image: camera.cam_img          # 同一源的多次使用
      points: lidar.lidar_pts
      camera_info: camera.cam_calib
    outputs:
      fused_data: det_3d
```

---

## 四、数据类型系统

### 4.1 类型定义基类

```python
# 文件：r2r/python_sdk/r2r/types/base.py
from typing import Dict, Any
from abc import ABC, abstractmethod

class DataType(ABC):
    """数据类型基类"""
    
    @abstractmethod
    def to_dict(self) -> Dict[str, Any]:
        """序列化为字典"""
        pass
    
    @classmethod
    @abstractmethod
    def from_dict(cls, data: Dict[str, Any]) -> 'DataType':
        """从字典反序列化"""
        pass
```

### 4.2 视觉数据类型

```python
# 文件：r2r/python_sdk/r2r/types/vision.py
from typing import List
from dataclasses import dataclass
from r2r.types.base import DataType
from r2r.types import register_type

@dataclass
class BoundingBox2D:
    x_min: float
    y_min: float
    x_max: float
    y_max: float
    confidence: float
    label: str
    
    def to_dict(self):
        return {
            "x_min": self.x_min, "y_min": self.y_min,
            "x_max": self.x_max, "y_max": self.y_max,
            "confidence": self.confidence, "label": self.label
        }
    
    @classmethod
    def from_dict(cls, data):
        return cls(
            x_min=data["x_min"], y_min=data["y_min"],
            x_max=data["x_max"], y_max=data["y_max"],
            confidence=data["confidence"], label=data["label"]
        )

@register_type("Detections2D")
@dataclass
class Detections2D(DataType):
    """2D目标检测结果"""
    boxes: List[BoundingBox2D]
    image_id: str
    timestamp_us: int = 0
    
    def to_dict(self):
        return {
            "boxes": [box.to_dict() for box in self.boxes],
            "image_id": self.image_id,
            "timestamp_us": self.timestamp_us
        }
    
    @classmethod
    def from_dict(cls, data):
        return cls(
            boxes=[BoundingBox2D.from_dict(b) for b in data["boxes"]],
            image_id=data["image_id"],
            timestamp_us=data.get("timestamp_us", 0)
        )

@register_type("Image")
@dataclass
class Image(DataType):
    """图像数据"""
    width: int
    height: int
    channels: int
    encoding: str  # "rgb8", "bgr8", "mono8"
    data: bytes
    
    def to_dict(self):
        import base64
        return {
            "width": self.width,
            "height": self.height,
            "channels": self.channels,
            "encoding": self.encoding,
            "data": base64.b64encode(self.data).decode('utf-8')
        }
    
    @classmethod
    def from_dict(cls, data):
        import base64
        return cls(
            width=data["width"], height=data["height"],
            channels=data["channels"], encoding=data["encoding"],
            data=base64.b64decode(data["data"])
        )
```

### 4.3 标准数据类型列表

**视觉类型**：
- `Image` - 图像数据
- `Detections2D` - 2D目标检测结果
- `Detections3D` - 3D目标检测结果
- `Tracks2D` - 2D跟踪结果
- `Tracks3D` - 3D跟踪结果
- `Keypoints2D` - 2D关键点
- `Segmentation` - 分割结果
- `DepthImage` - 深度图

**传感器类型**：
- `PointCloud` - 点云数据
- `LaserScan` - 激光扫描
- `IMU` - 惯性测量
- `Odometry` - 里程计
- `CameraInfo` - 相机标定

**机器人类型**：
- `JointState` - 关节状态
- `JointCommand` - 关节命令
- `Pose` - 位姿
- `Twist` - 速度
- `Path` - 路径

**基础类型**：
- `String`, `Int`, `Float`, `Bool`, `JSON`, `Binary`

---

## 五、自动输入输出解析

### 5.1 原语基类增强

```python
# 文件：r2r/python_sdk/r2r/base.py
from typing import Any, Dict
from r2r.types import TYPE_REGISTRY

class R2RPrimitiveBase:
    def __init__(self):
        self._input_streams = {}
        self._output_streams = {}
        self._input_spec = {}
        self._output_spec = {}
        self._inputs = None
        self._outputs = None
    
    @property
    def inputs(self) -> 'InputAccessor':
        """访问输入数据（自动反序列化）"""
        if self._inputs is None:
            self._inputs = InputAccessor(self)
        return self._inputs
    
    @property
    def outputs(self) -> 'OutputAccessor':
        """访问输出数据（自动序列化）"""
        if self._outputs is None:
            self._outputs = OutputAccessor(self)
        return self._outputs
```

### 5.2 输入访问器

```python
# 文件：r2r/python_sdk/r2r/io_accessor.py
class InputAccessor:
    """自动反序列化的输入访问器"""
    
    def __init__(self, primitive):
        self._primitive = primitive
        self._cache = {}
    
    def __getitem__(self, port_name: str) -> Any:
        """获取输入数据，自动反序列化"""
        if port_name in self._cache:
            return self._cache[port_name]
        
        # 获取类型
        data_type = self._primitive._get_input_type(port_name)
        
        # 接收原始数据
        stream = self._primitive.get_input_stream(port_name)
        raw_data = stream.receive()
        if raw_data is None:
            return None
        
        # 自动反序列化
        type_class = TYPE_REGISTRY.get(data_type)
        if type_class and hasattr(type_class, 'from_dict'):
            parsed_data = type_class.from_dict(raw_data)
        else:
            parsed_data = raw_data
        
        self._cache[port_name] = parsed_data
        return parsed_data
    
    def clear_cache(self):
        """清除缓存（流式处理必需）"""
        self._cache.clear()

class OutputAccessor:
    """自动序列化的输出访问器"""
    
    def __init__(self, primitive):
        self._primitive = primitive
    
    def __setitem__(self, port_name: str, data: Any):
        """发送输出数据，自动序列化"""
        # 自动序列化
        if hasattr(data, 'to_dict'):
            serialized = data.to_dict()
        elif isinstance(data, dict):
            serialized = data
        else:
            serialized = data
        
        # 发送
        stream = self._primitive.get_output_stream(port_name)
        stream.send(serialized)
```

### 5.3 使用示例

```python
# 原语开发者只需要这样写：
def execute(self, params):
    while True:
        # 自动接收并反序列化
        detections = self.inputs["detections"]  # 得到Detections2D对象
        if detections is None:
            break
        
        # 处理
        tracks = process(detections)
        
        # 自动序列化并发送
        self.outputs["tracks"] = tracks  # 接收Tracks2D对象
        
        # 清除缓存
        self.inputs.clear_cache()
    
    return self.create_result(True, "Completed")
```

---

## 六、编译时类型检查

### 6.1 验证逻辑

任务编译时，框架会验证：

1. **端口存在性**：引用的端口在原语spec中存在
2. **类型匹配**：上游输出类型 == 下游输入类型
3. **必需端口**：`required=True`的端口必须连接
4. **别名唯一性**：输出别名在整个任务图中唯一

### 6.2 编译器伪代码

```cpp
// 任务编译器
void TaskCompiler::validate_data_flow() {
    // 1. 收集所有输出
    std::map<std::string, OutputPort> outputs;  // alias -> (step_id, port, type)
    for (auto& step : steps) {
        auto spec = get_primitive_spec(step.action);
        for (auto& [port_name, alias] : step.outputs) {
            // 验证端口存在
            if (!spec.has_output(port_name)) {
                throw CompileError("Port '" + port_name + "' not found in " + step.action);
            }
            // 验证别名唯一
            if (outputs.count(alias)) {
                throw CompileError("Output alias '" + alias + "' already exists");
            }
            outputs[alias] = {step.step_id, port_name, spec.get_output_type(port_name)};
        }
    }
    
    // 2. 验证所有输入
    for (auto& step : steps) {
        auto spec = get_primitive_spec(step.action);
        for (auto& [port_name, source] : step.inputs) {
            // 验证端口存在
            if (!spec.has_input(port_name)) {
                throw CompileError("Input port '" + port_name + "' not found in " + step.action);
            }
            
            // 解析来源 "step_id.alias"
            auto [source_step, source_alias] = parse_source(source);
            
            // 验证来源存在
            if (!outputs.count(source_alias)) {
                throw CompileError("Output '" + source_alias + "' not found");
            }
            
            // 验证类型匹配
            auto expected_type = spec.get_input_type(port_name);
            auto actual_type = outputs[source_alias].type;
            if (expected_type != actual_type) {
                throw CompileError(
                    "Type mismatch at step '" + step.step_id + "' input '" + port_name + "':\n"
                    "  Expected: " + expected_type + "\n"
                    "  Got: " + actual_type + " (from " + source + ")"
                );
            }
        }
        
        // 3. 验证必需端口
        for (auto& input_port : spec.get_inputs()) {
            if (input_port.required && !step.inputs.count(input_port.name)) {
                throw CompileError(
                    "Required input '" + input_port.name + "' not connected in step '" + step.step_id + "'"
                );
            }
        }
    }
}
```

### 6.3 错误信息示例

```
[Compile Error] Task 'vision_pipeline', Step 'track':
  Type mismatch at input port 'detections'
    Required type: Detections2D
    Got type: Image (from step 'camera', output 'cam_rgb')
  
  Fix suggestion:
    - Check the connection at line 18:
        inputs:
          detections: camera.cam_rgb  # <- Should be detect.det_result
```

---

## 七、实施路线图

### 阶段1：类型系统基础（2周）
- [ ] 定义标准数据类型列表
- [ ] 实现Python类型基类和注册表
- [ ] 实现C++类型系统
- [ ] 实现基础视觉类型（Image, Detections2D, Tracks2D）

### 阶段2：原语API增强（2周）
- [ ] 增强Python原语基类，添加inputs/outputs访问器
- [ ] 增强C++原语基类
- [ ] 实现自动序列化/反序列化
- [ ] 更新2-3个示例原语验证API

### 阶段3：任务配置语法（1周）
- [ ] 实现新的YAML解析逻辑（outputs/inputs键值对格式）
- [ ] 实现别名解析和连接建立
- [ ] 编写配置迁移工具

### 阶段4：编译时类型检查（2周）
- [ ] 在任务编译器中提取原语类型信息
- [ ] 实现端口存在性验证
- [ ] 实现类型匹配验证
- [ ] 实现友好的错误信息

### 阶段5：测试和文档（2周）
- [ ] 编写E2E测试（完整的视觉流水线）
- [ ] 更新开发者文档
- [ ] 编写迁移指南
- [ ] 迁移现有原语和配置文件

### 阶段6：部署和优化（1周）
- [ ] 性能测试和优化
- [ ] 修复发现的问题
- [ ] 发布v1.0

---

## 八、向后兼容性

### 兼容策略

1. **旧格式原语**：没有type字段的原语，默认type="JSON"，发出警告
2. **旧格式配置**：支持旧的列表语法，但标记为deprecated
3. **渐进迁移**：提供迁移工具，逐步迁移现有代码

### 弃用计划

- v1.0: 新语法可用，旧语法仍支持但发出警告
- v1.1: 旧语法标记为deprecated
- v2.0: 移除旧语法支持

---

## 九、设计优势总结

### 对比：优化前 vs 优化后

| 方面 | 优化前 | 优化后 |
|------|--------|--------|
| **配置复杂度** | 变量引用`${var}`难以追踪 | 明确的`step.alias`格式 |
| **类型安全** | 运行时才发现类型错误 | 编译时类型检查 |
| **原语开发** | 手动序列化/反序列化 | 自动处理，直接用对象 |
| **数据流可读性** | 自动匹配容易出错 | 明确指定来源，易追踪 |
| **错误信息** | 模糊的运行时错误 | 清晰的编译时错误 |

### 核心价值

1. **开发效率提升**：原语开发者无需关心序列化细节
2. **类型安全**：编译时发现类型错误，而非运行时崩溃
3. **可维护性**：配置清晰明确，数据流易于追踪
4. **可扩展性**：类型系统易于扩展新的数据类型

---

## 十、FAQ

**Q: 为什么要移除`${variable}`变量引用？**
A: 变量引用在复杂任务图中难以追踪数据来源，且无法在编译时验证。新的`step.alias`格式明确指定来源，更清晰。

**Q: 是否支持端口重命名？**
A: 是的，输出别名可以与端口名不同。例如：`outputs: {detections: my_det_result}`

**Q: 如何处理可选输入？**
A: 在原语spec中设置`"required": False`，任务配置中可以不连接该端口。

**Q: 性能影响如何？**
A: 自动序列化/反序列化的开销与手动实现相同，编译时验证无运行时开销。

**Q: 如何自定义数据类型？**
A: 继承`DataType`基类，实现`to_dict`和`from_dict`，使用`@register_type`注册。

---

## 附录A：完整示例

见独立文件：
- `examples/vision_pipeline.yaml` - 完整的视觉感知流水线
- `examples/multi_sensor_fusion.yaml` - 多传感器融合示例
- `primitives/R2R_Vision_Detect.py` - 检测原语完整实现
- `primitives/R2R_Vision_Track.py` - 跟踪原语完整实现
