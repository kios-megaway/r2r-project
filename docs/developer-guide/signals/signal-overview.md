# 信号系统概览

> 本页用早期信号模型解释分类、端口映射和同步关系。编写当前版本的原语或任务时，分别按对应章节选择调用方法与配置字段。见[信号与同步](../primitives/signals-and-sync.md)和[任务编排](../tasks/step-graphs.md)。

## 什么是信号

信号（Signal）是 R2R 系统中步骤之间通信和同步的核心机制。通过信号，步骤可以：

- **协调执行顺序**: 声明依赖关系，确保正确的执行顺序
- **传递数据**: 在信号中携带数据，实现步骤间通信
- **通知状态**: 发出生命周期事件（成功、失败、进度）

## 信号的类型

### 1. 系统信号（System Signals）

系统信号由 R2R 运行时**自动发出并纳入 spec**：

| 信号名 | 触发时机 | 用途 |
|--------|---------|------|
| `__success__` | 步骤成功完成 | 表示步骤依赖 |
| `__failure__` | 步骤执行失败 | 错误处理、回滚 |
| `__start__` | 步骤开始执行 | 监控、统计 |
| `__progress__` | 进度更新 | 长时间任务进度报告 |

**示例**：等待前置步骤完成

```yaml
steps:
  - step_id: "step_a"
    action: "R2R.Example.TaskA"
    # 自动发出 step_a.__success__

  - step_id: "step_b"
    action: "R2R.Example.TaskB"
    waits:
      start: "step_a.__success__"  # 等待 A 成功完成
```

**简化写法**：

```yaml
waits:
  start: "step_a"  # 等价于 "step_a.__success__"
```

### 2. 自定义信号（Custom Signals）

自定义信号由原语**主动发出**，需要在 spec 中声明：

```python
spec={
    "emits": [
        {"name": "done", "summary": "完成信号"}
    ]
}

# 在原语中发出
self.emit_signal("done", {"result": "success"})
```

**用途**：
- 表达业务语义（如 "数据准备完成"、"模型加载成功"）
- 多阶段通知（如 "初始化完成"、"处理完成"）
- 条件分支（如 "成功"、"失败"、"超时"）

## 信号的组成

一个信号包含：

1. **信号名（Name）**: 唯一标识符
2. **数据（Data）**: 可选的 JSON 对象
3. **来源（Source）**: 发出信号的步骤 ID

```python
# 发出信号
self.emit_signal("data_ready", {
    "file_path": "/tmp/data.csv",
    "row_count": 1000
})

# 接收信号
data = self.wait_signal("data_ready", timeout_ms=5000)
print(data["file_path"])  # /tmp/data.csv
```

## 信号的作用域

### 1. 会话内信号（Session-scoped）

默认情况下，信号只在**同一个任务会话**内可见：

```yaml
# 任务 A
- step_id: "task_a_step_1"
  emits:
    done: "a_done"

# 任务 B（不同会话，看不到 a_done）
- step_id: "task_b_step_1"
  waits:
    start: "a_done"  # ✗ a_done 属于任务 A 的会话，任务 B 收不到
```

### 2. 全局信号（Global Signals）

通过特殊语法可以声明全局信号（跨任务可见）：

```yaml
steps:
  - step_id: "init"
    emits:
      done: "/global/system_ready"  # 以 / 开头表示全局
```

> **全局信号**：应明确发布与消费范围，并检查跨任务依赖。

## 信号的生命周期

```
1. 步骤开始执行
   └─> 系统发出 __start__

2. 原语执行中
   └─> 调用 emit_signal() 发出自定义信号

3. 步骤成功完成
   └─> 系统发出 __success__

4. 步骤执行失败
   └─> 系统发出 __failure__
```

**时序图**：

```
Step A              Signal Router           Step B
  |                       |                    |
  |---[emit "done"]------>|                    |
  |                       |---[deliver]------->|
  |                       |                    |
  |<--[ack]---------------|                    |
  |                       |<--[consume]--------|
```

## 信号的发送

### 在原语中发出信号

```python
# 通过端口名发出（推荐）
self.emit_signal("done", {"status": "ok"})

# 系统信号（自动发出，也可手动）
self.emit_signal("__progress__", {"percent": 50})
```

### 端口映射

原语使用**端口名**，任务配置负责映射到具体信号名：

```python
# 原语定义
spec={
    "emits": [
        {"name": "done", "summary": "完成端口"}
    ]
}

# 原语代码
self.emit_signal("done", data)  # 使用端口名
```

```yaml
# 任务配置
- step_id: "step_a"
  emits:
    done: "a_complete"  # 端口 done → 信号 a_complete
```

**好处**：
- 原语更通用，不依赖具体信号名
- 同一原语可在不同任务中复用

详见：[端口映射机制](port-mapping.md)

## 信号的接收

### 在原语中等待信号

```python
# 通过端口名等待（推荐）；超时抛 TimeoutError（timeout_ms=None 为无限等待）
try:
    data = self.wait_signal("start", timeout_ms=5000)
except TimeoutError:
    ...  # 超时处理
```

### 在任务配置中声明依赖

```yaml
- step_id: "step_b"
  waits:
    start: "a_complete"  # 等待此信号后才启动
```

## 信号的依赖逻辑

### AND 逻辑（所有信号都到达）

```yaml
waits:
  start:
    and: ["signal_a", "signal_b", "signal_c"]
```

Step B 必须等待所有三个信号都到达后才启动。

### OR 逻辑（任意信号到达）

```yaml
waits:
  start:
    or: ["signal_a", "signal_b"]
```

Step B 只要收到任意一个信号就启动。

### 混合逻辑

```yaml
waits:
  start:
    and:
      - "signal_a"
      - or: ["signal_b", "signal_c"]
```

等价于: `signal_a AND (signal_b OR signal_c)`

## 信号的最佳实践

### 1. 优先使用系统信号

简单的顺序依赖直接用系统信号：

```yaml
# 推荐
waits:
  start: "previous_step"

# 不推荐（过度设计）
emits:
  done: "prev_done"
waits:
  start: "prev_done"
```

### 2. 自定义信号用于业务语义

有明确业务含义时使用自定义信号：

```yaml
# 推荐：语义清晰
- step_id: "load_model"
  emits:
    done: "model_ready"

- step_id: "inference"
  waits:
    start: "model_ready"
```

### 3. 信号命名规范

- 使用小写字母和下划线：`data_ready`
- 表达动作完成：`loaded`, `processed`, `completed`
- 使用含义完整的名称，如 `model_ready`

### 4. 携带必要数据

信号可以携带数据，但不要传递大量数据：

```python
# 推荐：传递元数据
self.emit_signal("done", {
    "file_path": "/tmp/result.csv",
    "row_count": 1000
})

# 不推荐：传递大量数据
self.emit_signal("done", {
    "data": [huge_array]  # 应该用 Blob
})
```

大数据使用 **Blob** 机制传递。

### 5. 设置合理的超时

等待信号时设置超时，并明确超时后的处理：

```python
# 推荐
data = self.wait_signal("start", timeout_ms=5000)
if data is None:
    raise TimeoutError("...")

# 不推荐：无限等待
data = self.wait_signal("start")  # 可能永久阻塞
```

## 信号 vs Blob

| 特性 | 信号（Signal） | Blob |
|------|--------------|------|
| 用途 | 同步、通知、小数据 | 大数据传递 |
| 大小限制 | < 1MB | 无限制 |
| 传输方式 | Zenoh Topic | 共享内存/Zenoh |
| 适用场景 | 控制流、状态通知 | 图像、模型、大文件 |

**示例**：

```python
# 信号：通知数据准备完成
self.emit_signal("data_ready", {"path": "/tmp/data"})

# Blob：传递实际数据
blob = self.create_blob(image_bytes)
self.output_blob(blob, "image")
```

## 常见模式

详见：[信号模式指南](signal-patterns.md)

- 顺序依赖
- 并行聚合
- 条件分支
- 普通步骤使用有向无环依赖，循环需求通过 Task 的专用循环机制组织

## 下一步

- [端口映射机制](port-mapping.md) - 理解端口与信号的映射
- [信号模式指南](signal-patterns.md) - 常用依赖模式
- [原语开发基础](../primitives/primitive-basics.md) - 编写原语

---

返回：[开发者手册首页](../README.md)
