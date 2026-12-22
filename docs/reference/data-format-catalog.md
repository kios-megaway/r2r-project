# R2R 数据格式目录

版本: 1.0  
用于具身智能协作场景的统一数据格式

---

## P0 数据格式（立即需要，共40个）

### 1. 传感器原始数据（8个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `image` | sensor/vision | medium | 单张图片 |
| `image_batch` | sensor/vision | large | 多张图片的批次 |
| `depth_map` | sensor/vision | medium | 深度图 |
| `point_cloud` | sensor/vision | large | 三维点云 |
| `lidar_scan` | sensor/lidar | large | 激光雷达扫描数据 |
| `audio` | sensor/audio | medium | 音频数据 |
| `imu` | sensor/motion | small | 惯性测量单元数据 |
| `gps` | sensor/localization | small | GPS定位数据 |

### 2. 感知理解结果（5个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `detections_2d` | perception/detection | small | 2D目标检测结果 |
| `detections_3d` | perception/detection | small | 3D目标检测结果 |
| `segmentation` | perception/segmentation | medium | 语义分割掩码 |
| `instance_segmentation` | perception/segmentation | medium | 实例分割结果 |
| `human_pose` | perception/pose | small | 人体姿态估计 |

### 3. 机器人状态（5个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `joint_state` | robot/state | small | 机器人关节状态 |
| `joint_command` | robot/control | small | 机器人关节控制命令 |
| `end_effector_pose` | robot/state | small | 末端执行器位姿 |
| `gripper_state` | robot/state | small | 夹爪状态 |
| `gripper_command` | robot/control | small | 夹爪控制命令 |

### 4. 运动规划（3个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `trajectory` | robot/planning | small | 运动轨迹 |
| `velocity_command` | robot/control | small | 速度命令（用于移动底盘等） |
| `collision_object` | planning/collision | small | 碰撞物体定义 |

### 5. 导航（4个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `map_2d` | navigation/map | medium | 2D占据栅格地图 |
| `path` | navigation/planning | small | 导航路径 |
| `nav_goal` | navigation/planning | small | 导航目标点 |
| `obstacle` | navigation/obstacle | small | 障碍物信息 |

### 6. 任务与协作（7个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `task` | task/definition | small | 任务描述 |
| `task_status` | task/execution | small | 任务执行状态 |
| `task_result` | task/execution | small | 任务执行结果 |
| `collaboration_request` | task/collaboration | small | 协作请求 |
| `collaboration_response` | task/collaboration | small | 协作响应 |
| `capability_query` | task/collaboration | small | 能力查询 |
| `subtask` | task/definition | small | 子任务（待定义） |

### 7. 引用类型（4个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `file_ref` | reference | small | 文件路径引用 |
| `topic_ref` | reference | small | Zenoh topic引用 |
| `shm_ref` | reference | small | 共享内存引用 |
| `database_ref` | reference | small | 数据库记录引用 |

**P0 小计：40个格式**

---

## 特殊类型：Custom（自定义透传）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `Custom` | special | any | 用户自定义/框架未知格式，完全透传不校验 |

`Custom` 不是某种具体数据结构，而是一个**透传标记**：端口 `type` 声明为
`Custom` 时，写入该流的字节不做任何格式校验，等同 bytes。用于框架未知的、
或作者不想让框架校验的格式。

要让自定义格式**也被强制校验**，不要用 `Custom`，而应注册一个带 `from_dict`
的类型（`@register_type("MyType")`），声明该 `type` 后即自动进入校验路径。

---

## 数据格式强制校验机制

端口 `type` 命名一个**已注册且非透传**的类型时，R2R 在**写入端**
（`WorkerOutputStream.write()`）强制校验：payload 必须能被该类型的 `from_dict`
成功解析，否则 `write()` 抛异常、该步骤 FAILED。

**透传类型（不校验）**：`""`（留空）/ `string` / `bytes` / `JSON` / `Custom` /
`any`，以及任何未注册的类型名（避免因目录/版本差异误伤）。

校验只在写入端做（生产者 spec 是权威来源）；读取端不重复校验，静态检查器已
保证连接两端 `type` 一致。实现见 `r2r/python_sdk/r2r/types/validation.py`
（`validate_payload`）与 `r2r_worker_stream.py` 的写入端接入。

---

## P1 数据格式（近期需要，共16个）

### 8. 定位（4个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `odometry` | localization/odometry | small | 里程计数据 |
| `pose_estimate` | localization/estimation | small | 位姿估计 |
| `pose_covariance` | localization/estimation | small | 位姿协方差（可合并到pose_estimate） |
| `localization_score` | localization/evaluation | small | 定位置信度 |

### 9. 语义与决策（4个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `natural_language_command` | semantic/command | small | 自然语言命令 |
| `vlm_query` | semantic/vlm | medium | 视觉-语言模型查询 |
| `vlm_response` | semantic/vlm | small | 视觉-语言模型响应 |
| `action_primitive` | semantic/action | small | 动作原语 |

### 10. 物体与抓取（4个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `object_state` | object/state | small | 物体状态 |
| `grasp_pose` | object/grasp | small | 抓取姿态 |
| `contact_points` | object/manipulation | small | 接触点信息 |
| `manipulation_primitive` | object/manipulation | small | 操作原语 |

### 11. 诊断与调试（4个）

| 格式名称 | 分类 | 大小 | 描述 |
|---------|------|------|------|
| `error_report` | diagnostics/error | small | 错误报告 |
| `warning` | diagnostics/warning | small | 警告信息 |
| `performance_metrics` | diagnostics/performance | small | 性能指标 |
| `debug_trace` | diagnostics/debug | small | 调试跟踪 |

**P1 小计：16个格式**

---

## P2 数据格式（后续扩展，待定义）

### 12. 人机交互（HRI）
- `gesture` - 手势识别
- `speech_command` - 语音命令
- `speech_synthesis` - 语音合成
- `facial_expression` - 面部表情
- `gaze_direction` - 注视方向
- `attention_focus` - 注意力焦点

### 13. 多模态融合
- `sensor_fusion` - 传感器融合数据
- `multimodal_observation` - 多模态观测
- `cross_modal_alignment` - 跨模态对齐

### 14. 环境理解
- `semantic_map` - 语义地图
- `topological_map` - 拓扑地图
- `affordance` - 可供性（物体可操作性）
- `workspace_boundary` - 工作空间边界
- `safety_zone` - 安全区域

### 15. 同步与时间
- `clock_sync` - 时钟同步
- `timestamp_correction` - 时间戳校正
- `latency_measurement` - 延迟测量

### 16. 其他传感器
- `force_torque` - 力/力矩传感器
- `tactile` - 触觉传感器
- `temperature` - 温度传感器
- `pressure` - 压力传感器

### 17. 高级导航
- `map_3d` - 3D体素地图
- `costmap` - 代价地图
- `local_plan` - 局部规划
- `global_plan` - 全局规划

### 18. 高级感知
- `object_tracking` - 物体跟踪
- `scene_graph` - 场景图谱
- `depth_estimation` - 深度估计（从单目）
- `hand_pose` - 手部姿态

### 19. 决策与规划
- `reasoning_chain` - 推理链
- `decision_tree` - 决策树
- `cartesian_path` - 笛卡尔空间路径
- `motion_constraints` - 运动约束

### 20. 协作高级
- `handshake` - 握手信号
- `heartbeat` - 心跳信号
- `capability_response` - 能力响应

---

## 数据大小分类

### Small (< 100KB)
适合JSON传输，可直接通过Zenoh或metadata传递
- 所有状态、命令、任务类数据
- 检测、姿态等感知结果
- 导航路径、目标点
- 引用类型

### Medium (100KB - 10MB)
优先使用共享内存（同节点）或Zenoh（跨节点）
- 单张图片
- 深度图
- 音频数据
- 分割掩码
- 2D地图

### Large (> 10MB)
必须使用共享内存（同节点）或文件引用（跨节点）
- 图片批次
- 点云
- 激光雷达扫描

---

## 端口传输机制：method = stream | rpc

原语 spec 的 `inputs`/`outputs` 端口可声明 `method` 字段，显式决定该连接的数据
走哪条通道，取值 `stream`（默认）| `rpc`：

- **`stream`**（默认）：调度器建 stream 隧道（同节点单对单自动 SHM，否则 Zenoh）；
  原语用 `get_output_stream` / `get_input_stream` 连续读写。
- **`rpc`**：**不建** stream 隧道，数据搭 blob 通道、步骤完成后按端口路由传递；
  生产者 `add_return_blob(data, port=)` 绑定输出端口，消费者 `get_blob(port=)` 按
  自己声明的输入端口取（经隧道翻译到上游输出端口）。

不写 `method` 即 `stream`，既有原语行为不变。详见
[原语中使用数据格式](../developer-guide/data-communication/using-data-formats-in-primitives.md)
与 [Blob 传输](../developer-guide/data-communication/blob-transfer.md)。

---

## 数据流传输策略

### 1. 同节点通信
```
small/medium: JSON metadata
large: SHM (共享内存)
```

### 2. 跨节点通信
```
small: Zenoh direct
medium: Zenoh (可选压缩)
large: file_ref 或 Zenoh streaming
```

### 3. 持久化存储
```
结构化数据: database_ref
大文件: file_ref
实时流: topic_ref
```

---

## 使用示例

### 示例1：图像处理任务

```yaml
# 输入
input:
  type: image
  data: <binary>
  width: 1920
  height: 1080
  format: jpeg
  timestamp_us: 1693564800000000

# 输出
output:
  type: detections_2d
  boxes:
    - {x_min: 100, y_min: 200, x_max: 300, y_max: 400, label: "person", confidence: 0.95}
    - {x_min: 500, y_min: 100, x_max: 600, y_max: 250, label: "car", confidence: 0.88}
  timestamp_us: 1693564800100000
```

### 示例2：机器人运动控制

```yaml
# 关节状态
state:
  type: joint_state
  joint_names: ["joint1", "joint2", "joint3", "joint4", "joint5", "joint6"]
  positions: [0.0, 0.5, -0.3, 1.2, 0.0, 0.8]
  velocities: [0.0, 0.1, 0.0, 0.0, 0.0, 0.0]
  timestamp_us: 1693564800000000

# 关节命令
command:
  type: joint_command
  joint_names: ["joint1", "joint2", "joint3", "joint4", "joint5", "joint6"]
  target_positions: [0.1, 0.6, -0.2, 1.3, 0.1, 0.9]
  mode: position
  timestamp_us: 1693564800000000
```

### 示例3：协作任务

```yaml
# 任务定义
task:
  type: task
  task_id: "task_001"
  description: "pick up the red box and place it on the table"
  priority: 5
  required_capabilities: ["pick", "place", "vision"]

# 协作请求
request:
  type: collaboration_request
  request_id: "req_001"
  requester: "robot_1"
  requested_capability: "lift_heavy_object"
  task_description: "hold the left side of the table"
  timeout_ms: 30000
  timestamp_us: 1693564800000000

# 协作响应
response:
  type: collaboration_response
  request_id: "req_001"
  responder: "robot_2"
  accepted: true
  estimated_completion_time_ms: 5000
  timestamp_us: 1693564800001000
```

### 示例4：大数据引用

```yaml
# 点云数据通过共享内存
point_cloud_ref:
  type: shm_ref
  shm_key: "step_s1_pointcloud_a3f9c2"
  data_type: point_cloud
  size_bytes: 10485760
  owner_node: "node1"

# 图片批次通过文件
image_batch_ref:
  type: file_ref
  path: "/data/processed/batch_001.tar.gz"
  format: tar.gz
  size_bytes: 52428800
```

---

## 扩展机制

### 自定义格式规则

1. **命名约定**
   - 使用小写下划线命名：`custom_sensor_name`
   - 避免与内置格式冲突

2. **必需字段**
   - `type`: 格式标识（必须）
   - `timestamp_us`: 时间戳（必须）
   - `description`: 字段说明（必须）
   - `required`: 是否必需（必须）
   - `default`: 默认值（必须，无则填null）
   - `range`: 取值范围（必须，无则填null）

3. **示例**

```yaml
custom_thermal_image:
  name: custom_thermal_image
  category: custom/perception
  description: "红外热成像数据"
  size: medium
  properties:
    type:
      type: string
      description: "数据格式标识"
      required: true
      default: custom_thermal_image
      range: null
    
    data:
      type: binary
      description: "热成像数据（float32数组）"
      required: true
      default: null
      range: null
    
    width:
      type: number
      description: "图像宽度（像素）"
      required: true
      default: null
      range: [1, 10000]
    
    height:
      type: number
      description: "图像高度（像素）"
      required: true
      default: null
      range: [1, 10000]
    
    temperature_range:
      type: object
      description: "温度范围（摄氏度）"
      required: true
      default: null
      range: null
      properties:
        min:
          type: number
          required: true
          default: null
          range: null
        max:
          type: number
          required: true
          default: null
          range: null
    
    timestamp_us:
      type: number
      description: "时间戳（微秒）"
      required: true
      default: null
      range: null
```

---

## 版本控制

### 当前版本：1.0

### 版本历史
- **1.0** (2026-09-03)
  - 初始版本
  - 定义P0和P1共56个数据格式
  - 建立统一的字段定义规范

### 未来计划
- **1.1**: 完成P2数据格式定义
- **1.2**: 添加数据压缩/编码支持
- **2.0**: 支持Protocol Buffers序列化

---

## 相关文档

- `DATA_FORMATS.yaml` - 完整的数据格式定义（YAML格式）
- `PRIMITIVE_CONTRACTS.yaml` - 原语数据契约定义（待创建）
- `TRANSPORT_GUIDE.md` - 数据传输策略指南（待创建）

---

## 统计信息

- **P0格式数量**: 40个
- **P1格式数量**: 16个
- **总计（P0+P1）**: 56个
- **待定义（P2）**: 约30个

### 按分类统计

| 分类 | P0 | P1 | P2（待定义） | 总计 |
|------|----|----|-------------|------|
| 传感器 | 8 | 0 | 4 | 12 |
| 感知 | 5 | 0 | 3 | 8 |
| 机器人状态/控制 | 5 | 0 | 0 | 5 |
| 运动规划 | 3 | 0 | 2 | 5 |
| 导航 | 4 | 0 | 4 | 8 |
| 定位 | 0 | 4 | 0 | 4 |
| 任务协作 | 7 | 0 | 3 | 10 |
| 语义决策 | 0 | 4 | 2 | 6 |
| 物体抓取 | 0 | 4 | 0 | 4 |
| 诊断调试 | 0 | 4 | 0 | 4 |
| 引用类型 | 4 | 0 | 0 | 4 |
| 人机交互 | 0 | 0 | 6 | 6 |
| 多模态 | 0 | 0 | 3 | 3 |
| 环境理解 | 0 | 0 | 5 | 5 |
| 同步时间 | 0 | 0 | 3 | 3 |
| **总计** | **40** | **16** | **30** | **86** |

### 按大小统计

| 大小 | 数量 | 占比 |
|------|------|------|
| Small | 43 | 76.8% |
| Medium | 9 | 16.1% |
| Large | 4 | 7.1% |
| **总计（P0+P1）** | **56** | **100%** |
