# 端口映射机制

## 什么是端口映射

端口映射是 R2R 信号系统的核心设计，它将**原语的端口**与**任务中的信号**解耦：

```
原语定义抽象端口 ──映射──> 任务配置具体信号
```

绑定关系由任务配置维护，因此在不同任务中改用其他信号名时，可继续复用同一个原语端口和业务实现。

## 为什么需要端口映射

### 问题：原语与任务紧耦合

如果原语直接使用信号名：

```python
# 原语硬编码信号名
self.emit_signal("task_a_complete", data)
```

```yaml
# 任务配置必须匹配
- step_id: "step_a"
  # 信号名硬编码为 task_a_complete
```

这种写法将原语与具体任务信号绑定，修改信号名需要同步修改代码和任务配置。端口映射将任务信号名交给配置层管理，使同一原语可用于不同任务。

### 解决方案：端口映射

通过端口映射解耦：

```python
# 原语使用抽象端口名
spec={
    "emits": [{"name": "done", "summary": "完成端口"}]
}
self.emit_signal("done", data)  # 使用端口名
```

```yaml
# 任务A：映射到 a_complete
- step_id: "step_a"
  action: "R2R.Common.Processor"
  emits:
    done: "a_complete"

# 任务B：映射到 b_complete（同一个原语）
- step_id: "step_b"
  action: "R2R.Common.Processor"
  emits:
    done: "b_complete"
```

**优点**：
- ✓ 原语通用，可在任何任务中使用
- ✓ 任务配置灵活，信号名自由定义
- ✓ 代码维护简单，只改配置不改代码

## 端口映射的工作原理

### 1. 原语定义端口

在原语 spec 中声明**抽象端口**：

```python
@r2r.primitive(
    name="R2R.Example.DataProcessor", version="0.1.0", author="R2R",
    spec={
        "summary": "数据处理器",
        "args": [...],
        "inputs": [],
        "outputs": [],
        "waits": [
            {"name": "start", "summary": "启动端口"}
        ],
        "emits": [
            {"name": "done", "summary": "完成端口"},
            {"name": "error", "summary": "错误端口"}
        ]
    }
)
class DataProcessor(R2RPrimitiveBase):
    def execute(self):
        # 等待启动信号（端口名）
        self.wait_signal("start", timeout_ms=5000)
        
        try:
            # 处理逻辑
            result = self.process_data()
            
            # 发出完成信号（端口名）
            self.emit_signal("done", {"result": result})
        except Exception as e:
            # 发出错误信号（端口名）
            self.emit_signal("error", {"error": str(e)})
```

### 2. 任务配置映射

在任务配置中将端口映射到**具体信号名**：

```yaml
tasks:
  - id: "data_pipeline"
    type: "graph"
    steps:
      - step_id: "load_data"
        action: "R2R.Example.DataLoader"
        emits:
          done: "data_loaded"  # 端口 done → 信号 data_loaded

      - step_id: "process_data"
        action: "R2R.Example.DataProcessor"
        waits:
          start: "data_loaded"        # 端口 start ← 信号 data_loaded
        emits:
          done: "data_processed"      # 端口 done → 信号 data_processed
          error: "processing_failed"  # 端口 error → 信号 processing_failed

      - step_id: "save_data"
        action: "R2R.Example.DataSaver"
        waits:
          start: "data_processed"     # 等待处理完成
```

### 3. 运行时转换

R2R 运行时自动完成端口到信号的转换：

```
原语调用: emit_signal("done", data)
    ↓
运行时查找: emits.done → "data_processed"
    ↓
实际发出: signal "data_processed" with data
    ↓
运行时路由: "data_processed" → 订阅者
    ↓
订阅者收到: wait_signal("start") 返回 data
```

## 端口映射的语法

### Emits 映射（输出端口）

```yaml
- step_id: "my_step"
  action: "R2R.Example.MyPrimitive"
  emits:
    done: "step_complete"       # 端口 done → 信号 step_complete
    progress: "step_progress"   # 端口 progress → 信号 step_progress
    error: "step_failed"        # 端口 error → 信号 step_failed
```

**规则**：
- 键（Key）必须在原语 `spec.emits` 中声明
- 值（Value）是任务中使用的信号名
- 端口按需映射；完成映射的端口可在任务中使用

### Waits 映射（输入端口）

```yaml
- step_id: "my_step"
  action: "R2R.Example.MyPrimitive"
  waits:
    start: "trigger_signal"           # 端口 start ← 信号 trigger_signal
    data_ready: "upstream_complete"   # 端口 data_ready ← 信号 upstream_complete
```

**规则**：
- 键（Key）必须在原语 `spec.waits` 中声明
- 值（Value）是任务中的信号名
- 支持 AND/OR 逻辑

### 复杂依赖映射

```yaml
- step_id: "my_step"
  waits:
    start:
      and:
        - "signal_a"
        - or: ["signal_b", "signal_c"]
```

等价于：`start_port 等待 signal_a AND (signal_b OR signal_c)`

## 端口命名规范

### 标准端口名

推荐使用以下标准端口名，提高可读性：

| 端口名 | 用途 | 示例 |
|--------|------|------|
| `start` | 启动信号 | 等待前置步骤完成 |
| `done` | 完成信号 | 通知后续步骤开始 |
| `error` | 错误信号 | 通知错误处理步骤 |
| `progress` | 进度信号 | 报告长时间任务进度 |
| `data_ready` | 数据就绪 | 数据准备完成 |
| `initialized` | 初始化完成 | 资源加载完成 |

### 自定义端口名

根据业务语义自定义：

```python
spec={
    "waits": [
        {"name": "model_loaded", "summary": "模型加载完成"}
    ],
    "emits": [
        {"name": "inference_done", "summary": "推理完成"}
    ]
}
```

**命名建议**：
- 使用小写字母和下划线
- 动词过去式表示事件：`loaded`, `processed`, `completed`
- 名词表示状态：`ready`, `available`

## 端口映射的验证

### 编译期验证

R2R 在任务编译时验证端口映射：

```yaml
- step_id: "my_step"
  emits:
    unknown_port: "signal"  # ✗ 错误：unknown_port 未在 spec.emits 中声明
```

**错误信息**：
```
RuntimeError: Port 'unknown_port' not declared in spec.emits.
Declared ports: ['done', 'error']
```

### 运行时验证

运行时验证端口是否已映射：

```python
# 原语调用
self.emit_signal("done", data)
```

如果任务配置中没有映射 `done` 端口：

```yaml
- step_id: "my_step"
  # ✗ 需要补充 emits 映射
```

**错误信息**：
```
RuntimeError: Port 'done' not mapped in task configuration.
Add 'emits: {done: "signal_name"}' to task config
```

## 端口映射的最佳实践

### 1. 声明所有使用的端口

在 spec 中声明所有会用到的端口：

```python
# 推荐
spec={
    "waits": [
        {"name": "start", "summary": "启动端口"}
    ],
    "emits": [
        {"name": "done", "summary": "完成端口"}
    ]
}

# 错误示例：省略了代码使用的端口声明
spec={
    "waits": [],  # 空的，但代码中使用了 wait_signal
    "emits": []
}
```

### 2. 使用标准端口名提高复用性

```python
# 推荐：标准端口名
spec={
    "waits": [{"name": "start", ...}],
    "emits": [{"name": "done", ...}]
}

# 不推荐：特定业务名称
spec={
    "waits": [{"name": "task_a_trigger", ...}],  # 降低复用性
    "emits": [{"name": "task_a_result", ...}]
}
```

### 3. 任务配置中使用有意义的信号名

```yaml
# 推荐：清晰的信号名
- step_id: "load_model"
  emits:
    done: "model_ready"

- step_id: "inference"
  waits:
    start: "model_ready"

# 不推荐：无意义的信号名
- step_id: "load_model"
  emits:
    done: "signal1"

- step_id: "inference"
  waits:
    start: "signal1"
```

### 4. 区分端口和信号的职责

- **端口**: 原语的接口规范（通用、抽象）
- **信号**: 任务中的事件名称（具体、语义化）

```python
# 原语层面：通用端口
self.emit_signal("done", data)  # 端口名
```

```yaml
# 任务层面：具体信号
emits:
  done: "user_authentication_complete"  # 信号名（业务语义）
```

### 5. 可选端口不映射

如果原语有可选端口，任务可以选择不映射：

```python
spec={
    "emits": [
        {"name": "done", "summary": "完成端口（必需）"},
        {"name": "progress", "summary": "进度端口（可选）"}
    ]
}
```

```yaml
# 任务只映射必需端口
- step_id: "my_step"
  emits:
    done: "step_complete"
    # progress 未映射（任务按完成状态运行）
```

## 端口映射 vs 直接信号

### 何时使用端口映射

✓ **通用原语** - 需要在多个任务中复用：
```python
# 通用数据处理器
spec={"emits": [{"name": "done", ...}]}
self.emit_signal("done", result)
```

✓ **标准化接口** - 希望原语有清晰的接口规范

✓ **团队协作** - 原语开发者和任务编排者分工

### 何时使用直接信号

**一次性原语** - 只在特定任务中使用：
```python
# 特定任务的专用原语
self.emit_signal("specific_task_event", data)
```

**系统信号** - 使用自动发出的系统信号：
```yaml
waits:
  start: "step_a"  # 直接使用系统信号 step_a.__success__
```

## 完整示例

### 原语定义

```python
@r2r.primitive(
    name="R2R.Example.ImageProcessor", version="0.1.0", author="R2R",
    spec={
        "summary": "图像处理器",
        "args": [
            {"name": "filter", "type": "string", "default": "blur"}
        ],
        "inputs": [],
        "outputs": [],
        "waits": [
            {"name": "start", "summary": "启动处理"},
            {"name": "image_ready", "summary": "图像准备完成"}
        ],
        "emits": [
            {"name": "done", "summary": "处理完成"},
            {"name": "progress", "summary": "处理进度"},
            {"name": "error", "summary": "处理失败"}
        ]
    }
)
class ImageProcessor(R2RPrimitiveBase):
    def execute(self):
        # 等待启动信号
        self.wait_signal("start", timeout_ms=1000)
        
        # 等待图像准备完成
        image_data = self.wait_signal("image_ready", timeout_ms=5000)
        
        try:
            filter_type = self.params.get("filter", "blur")
            
            # 报告进度
            self.emit_signal("progress", {"percent": 0})
            
            # 处理图像
            result = self.apply_filter(image_data, filter_type)
            
            self.emit_signal("progress", {"percent": 100})
            
            # 发出完成信号
            self.emit_signal("done", {"output": result})
            
        except Exception as e:
            # 发出错误信号
            self.emit_signal("error", {"message": str(e)})
```

### 任务配置

```yaml
tasks:
  - id: "image_pipeline"
    type: "graph"
    steps:
      - step_id: "load_image"
        action: "R2R.Example.ImageLoader"
        params:
          path: "/path/to/image.jpg"
        emits:
          done: "image_loaded"

      - step_id: "process_image"
        action: "R2R.Example.ImageProcessor"
        params:
          filter: "blur"
        waits:
          start: "image_loaded"              # 端口 start ← 信号 image_loaded
          image_ready: "image_loaded"        # 端口 image_ready ← 信号 image_loaded
        emits:
          done: "image_processed"            # 端口 done → 信号 image_processed
          progress: "processing_progress"    # 端口 progress → 信号 processing_progress
          error: "processing_failed"         # 端口 error → 信号 processing_failed

      - step_id: "save_image"
        action: "R2R.Example.ImageSaver"
        waits:
          start: "image_processed"
```

## 常见错误

### 错误1：端口未声明

```python
# spec 中未声明端口
spec={"emits": []}

# 代码中使用
self.emit_signal("done", data)  # RuntimeError: Port 'done' not declared
```

**解决**：在 spec 中声明端口

### 错误2：端口未映射

```yaml
# 错误示例：任务省略端口映射
- step_id: "my_step"
  action: "R2R.Example.MyPrimitive"
  # 此处应添加 emits 或 signals
```

**解决**：添加端口映射

### 错误3：使用信号名代替端口名

```python
# 原语中使用信号名
self.emit_signal("task_a_complete", data)  # 应该用端口名
```

**解决**：使用端口名，让任务配置负责映射

## 下一步

- [信号模式指南](signal-patterns.md) - 常用依赖模式
- [信号系统概览](signal-overview.md) - 信号系统基础
- [原语开发基础](../primitives/primitive-basics.md) - 编写原语

---

返回：[开发者手册首页](../README.md)
