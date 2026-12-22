# 信号模式指南

任务需要根据上游的完成状态或业务判断启动后续步骤时，可在 `waits` 中组合信号。下文从简单顺序依赖展开，再说明多个上游条件的写法。

---

## 模式索引

1. [顺序依赖](#1-顺序依赖) - 最基础的模式
2. [并行执行](#2-并行执行) - 多步骤同时运行
3. [并行聚合](#3-并行聚合fan-out-fan-in) - Fan-out + Fan-in
4. [条件分支](#4-条件分支) - 根据结果选择路径
5. [管道流水线](#5-管道流水线) - 串行处理流程
6. [广播模式](#6-广播模式) - 一对多通知
7. [竞态模式](#7-竞态模式race) - 多步骤竞争
8. [循环依赖](#8-循环依赖) - DAG 校验规则

---

## 1. 顺序依赖

**场景**: Step B 必须在 Step A 完成后执行

### 使用系统信号（推荐）

```yaml
steps:
  - step_id: "step_a"
    action: "R2R.Example.TaskA"

  - step_id: "step_b"
    action: "R2R.Example.TaskB"
    waits:
      start: "step_a"  # 等价于 step_a.__success__
```

### 使用自定义信号

```yaml
steps:
  - step_id: "step_a"
    action: "R2R.Example.TaskA"
    emits:
      done: "a_complete"

  - step_id: "step_b"
    action: "R2R.Example.TaskB"
    waits:
      start: "a_complete"
```

**时序图**:

```
Step A  ──────> [完成]
                   │
                   └──> Step B ──────> [完成]
```

**何时使用**:
- ✓ 简单的顺序流程
- ✓ 前置步骤必须完成
- ✓ 数据或资源准备

---

## 2. 并行执行

**场景**: 多个步骤同时执行，互不依赖

```yaml
steps:
  - step_id: "step_a"
    action: "R2R.Example.TaskA"

  - step_id: "step_b"
    action: "R2R.Example.TaskB"
    # 无 signals，立即启动

  - step_id: "step_c"
    action: "R2R.Example.TaskC"
    # 无 signals，立即启动
```

**时序图**:

```
        ┌──> Step A ──────> [完成]
        │
启动 ───┼──> Step B ──────> [完成]
        │
        └──> Step C ──────> [完成]
```

**何时使用**:
- ✓ 独立的任务
- ✓ 最大化并行度
- ✓ 缩短总执行时间

**注意**: 确保步骤间真正独立，无资源竞争。

---

## 3. 并行聚合（Fan-out Fan-in）

**场景**: 一个步骤触发多个并行步骤，最后汇聚

```yaml
steps:
  - step_id: "split"
    action: "R2R.Example.DataSplitter"
    emits:
      done: "data_ready"

  - step_id: "process_1"
    action: "R2R.Example.Processor"
    waits:
      start: "data_ready"
    emits:
      done: "p1_done"

  - step_id: "process_2"
    action: "R2R.Example.Processor"
    waits:
      start: "data_ready"
    emits:
      done: "p2_done"

  - step_id: "process_3"
    action: "R2R.Example.Processor"
    waits:
      start: "data_ready"
    emits:
      done: "p3_done"

  - step_id: "merge"
    action: "R2R.Example.DataMerger"
    waits:
      start:
        and: ["p1_done", "p2_done", "p3_done"]
```

**时序图**:

```
              ┌──> Process 1 ──> [p1_done] ──┐
              │                               │
Split ────────┼──> Process 2 ──> [p2_done] ──┼──> Merge
              │                               │
              └──> Process 3 ──> [p3_done] ──┘
```

**何时使用**:
- ✓ 大任务拆分成多个子任务
- ✓ 并行处理提高效率
- ✓ 结果需要汇总

**示例场景**:
- 图像处理：分块处理后合并
- 数据处理：分片处理后聚合
- 模型推理：批次并行后汇总

---

## 4. 条件分支

**场景**: 根据前置步骤的结果选择不同路径

```yaml
steps:
  - step_id: "check"
    action: "R2R.Example.Validator"
    emits:
      done: "validation_success"
      error: "validation_failed"

  - step_id: "on_success"
    action: "R2R.Example.SuccessHandler"
    waits:
      start: "validation_success"

  - step_id: "on_error"
    action: "R2R.Example.ErrorHandler"
    waits:
      start: "validation_failed"
```

**时序图**:

```
                    ┌──[成功]──> Success Handler
                    │
Check ──> [结果] ───┤
                    │
                    └──[失败]──> Error Handler
```

**原语实现**:

```python
def execute(self):
    try:
        result = self.validate()
        self.emit_signal("done", {"result": result})
    except ValidationError:
        self.emit_signal("error", {"message": "Validation failed"})
```

**何时使用**:
- ✓ 成功/失败分支处理
- ✓ 数据验证后的不同路径
- ✓ 错误恢复和重试

---

## 5. 管道流水线

**场景**: 数据依次通过多个处理阶段

```yaml
steps:
  - step_id: "stage_1"
    action: "R2R.Pipeline.Extract"
    emits:
      done: "extracted"

  - step_id: "stage_2"
    action: "R2R.Pipeline.Transform"
    waits:
      start: "extracted"
    emits:
      done: "transformed"

  - step_id: "stage_3"
    action: "R2R.Pipeline.Load"
    waits:
      start: "transformed"
    emits:
      done: "loaded"

  - step_id: "stage_4"
    action: "R2R.Pipeline.Validate"
    waits:
      start: "loaded"
```

**时序图**:

```
Extract ──> Transform ──> Load ──> Validate
```

**何时使用**:
- ✓ ETL 流程（Extract-Transform-Load）
- ✓ 数据处理管道
- ✓ 顺序依赖的多阶段处理

**优化**: 如果步骤可以重叠（流式处理），考虑使用 Blob 流。

---

## 6. 广播模式

**场景**: 一个事件触发多个独立的响应

```yaml
steps:
  - step_id: "trigger"
    action: "R2R.Example.EventSource"
    emits:
      done: "event_occurred"

  - step_id: "handler_1"
    action: "R2R.Example.Handler"
    waits:
      start: "event_occurred"

  - step_id: "handler_2"
    action: "R2R.Example.Handler"
    waits:
      start: "event_occurred"

  - step_id: "handler_3"
    action: "R2R.Example.Handler"
    waits:
      start: "event_occurred"
```

**时序图**:

```
              ┌──> Handler 1
              │
Trigger ──────┼──> Handler 2
              │
              └──> Handler 3
```

**何时使用**:
- ✓ 事件驱动架构
- ✓ 多个订阅者响应同一事件
- ✓ 通知多个下游服务

**示例场景**:
- 系统初始化：触发多个服务启动
- 数据更新：通知多个缓存刷新
- 告警广播：通知多个处理器

---

## 7. 竞态模式（Race）

**场景**: 多个步骤竞争，第一个完成即可

```yaml
steps:
  - step_id: "method_1"
    action: "R2R.Example.Method"
    race: true
    emits:
      done: "result_ready"

  - step_id: "method_2"
    action: "R2R.Example.Method"
    race: true
    emits:
      done: "result_ready"

  - step_id: "consume"
    action: "R2R.Example.Consumer"
    waits:
      start: "result_ready"  # 任意一个完成即可
```

**时序图**:

```
Method 1 ───┐
            ├──> [第一个完成] ──> Consumer
Method 2 ───┘
```

**何时使用**:
- ✓ 多个算法竞争（选最快的）
- ✓ 冗余备份（提高可靠性）
- ✓ 超时保护（主方法 + 快速回退）

**注意**: 未完成的步骤会被取消。

---

## 8. 循环依赖 

**编排规则**：普通步骤使用有向无环依赖图。相互等待的步骤会造成死锁，循环需求应通过 Task 的专用循环机制组织。

```yaml
# 错误：循环依赖
steps:
  - step_id: "step_a"
    waits:
      start: "step_b"  # 等待 B
    emits:
      done: "step_a_done"

  - step_id: "step_b"
    waits:
      start: "step_a_done"  # 等待 A
```

**错误**: A 等待 B，B 等待 A → 死锁

**解决方案1**: 使用迭代任务

```yaml
# 将循环展开为多次调用
- step_id: "iteration_1"
  action: "R2R.Example.Process"

- step_id: "iteration_2"
  action: "R2R.Example.Process"
  waits:
    start: "iteration_1"
```

**解决方案2**: 使用常驻步骤（Background）

```yaml
- step_id: "monitor"
  action: "R2R.Example.Monitor"
  background: true  # 常驻，不阻塞

- step_id: "worker"
  action: "R2R.Example.Worker"
  # Worker 通过其他机制与 Monitor 通信
```

---

## 复杂模式组合

### 示例1：多阶段并行聚合

```yaml
steps:
  # 阶段1：准备
  - step_id: "prepare"
    action: "R2R.Example.Prepare"
    emits:
      done: "prepared"

  # 阶段2：并行处理（3个分支）
  - step_id: "branch_a"
    action: "R2R.Example.ProcessA"
    waits:
      start: "prepared"
    emits:
      done: "a_done"

  - step_id: "branch_b"
    action: "R2R.Example.ProcessB"
    waits:
      start: "prepared"
    emits:
      done: "b_done"

  - step_id: "branch_c"
    action: "R2R.Example.ProcessC"
    waits:
      start: "prepared"
    emits:
      done: "c_done"

  # 阶段3：聚合
  - step_id: "merge"
    action: "R2R.Example.Merge"
    waits:
      start:
        and: ["a_done", "b_done", "c_done"]
    emits:
      done: "merged"

  # 阶段4：最终处理
  - step_id: "finalize"
    action: "R2R.Example.Finalize"
    waits:
      start: "merged"
```

### 示例2：条件并行

```yaml
steps:
  - step_id: "check"
    action: "R2R.Example.Check"
    emits:
      done: "check_ok"
      error: "check_failed"

  # 成功分支：并行处理
  - step_id: "process_1"
    action: "R2R.Example.Process"
    waits:
      start: "check_ok"
    emits:
      done: "p1_done"

  - step_id: "process_2"
    action: "R2R.Example.Process"
    waits:
      start: "check_ok"
    emits:
      done: "p2_done"

  - step_id: "merge"
    action: "R2R.Example.Merge"
    waits:
      start:
        and: ["p1_done", "p2_done"]

  # 失败分支：错误处理
  - step_id: "error_handler"
    action: "R2R.Example.ErrorHandler"
    waits:
      start: "check_failed"
```

---

## 模式选择指南

| 需求 | 推荐模式 |
|------|---------|
| 简单的先后顺序 | 顺序依赖 |
| 提高并行度 | 并行执行 |
| 分片处理 | 并行聚合 |
| 成功/失败分支 | 条件分支 |
| 多阶段流程 | 管道流水线 |
| 一对多通知 | 广播模式 |
| 快速响应 | 竞态模式 |
| 迭代处理 | 展开为多步骤 |

---

## 性能优化建议

### 1. 最大化并行度

```yaml
# 好：B 和 C 并行
steps:
  - step_id: "a"
    emits: {done: "a_done"}
  - step_id: "b"
    waits: {start: "a_done"}
  - step_id: "c"
    waits: {start: "a_done"}

# 差：B 和 C 串行
steps:
  - step_id: "a"
    emits: {done: "a_done"}
  - step_id: "b"
    waits: {start: "a_done"}
    emits: {done: "b_done"}
  - step_id: "c"
    waits: {start: "b_done"}  # 可移除的冗余依赖
```

### 2. 精简等待关系

```yaml
# 好：只等待真正需要的信号
waits:
  start: "data_ready"

# 差：等待不相关的信号
waits:
  start:
    and: ["data_ready", "unrelated_signal"]
```

### 3. 使用系统信号简化配置

```yaml
# 好：直接用系统信号
waits:
  start: "step_a"

# 差：额外的映射
- step_id: "step_a"
  emits: {done: "a_done"}
- step_id: "step_b"
  waits: {start: "a_done"}
```

---

## 调试技巧

### 查看信号流

```bash
# 查看信号发送
grep "Emitted signal\|emit_signal" daemon.log

# 查看信号等待
grep "Waiting for signal\|wait_signal" daemon.log

# 查看步骤执行顺序
grep "Step.*START\|Step.*DONE" daemon.log
```

### 验证依赖关系

```bash
# 查看编译后的依赖图
grep "SignalCompiler.*dependency" daemon.log
```

### 检测死锁

如果任务卡住不动：

1. 检查是否有循环依赖
2. 检查信号名是否正确
3. 检查所有依赖步骤是否都会完成

---

## 下一步

- [信号系统概览](signal-overview.md) - 信号基础
- [端口映射机制](port-mapping.md) - 端口映射详解
- [配置模型](../system/configuration-model.md) - 任务配置语法，原语 / 任务 / manifest 如何配合

---

返回：[开发者手册首页](../README.md)
