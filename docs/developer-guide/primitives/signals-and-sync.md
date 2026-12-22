# 信号与同步

当下游步骤需要等待上游完成或业务条件成立时，可以在任务中绑定信号，再由原语或调度器发出相应通知。本章从信号的发送和等待展开，随后说明系统信号、多条件依赖以及常驻步骤如何响应取消。
（AND/OR）、`background` 常驻语义、协作式取消。

> 信号用于传递小型协调事件，可以携带少量 JSON 数据，连续流和大块 Blob 则通过原语的数据端口传输。见[数据通信](../data-communication/README.md)。

> Task 控制信号按会话广播，调度器根据 `waits.start` 或 SignalGate 唤醒后继；多个订阅者独立接收。自由 topic 的动态遥测订阅见 [发布/订阅](../data-communication/pubsub.md)。
>
> 0.7 的常驻模型复用和三值信号逻辑见 [共享服务与信号汇总](../tasks/services.md)。

## 1. 发信号：`emit_signal`

```python
self.emit_signal(port_or_signal, data=None)
```

有两种模式，框架自动判断：

### 端口模式（推荐）

在 spec 的 `emits` 里声明端口，任务配置里把端口映射到具体信号名：

```python
# 原语 spec
"emits": [{"name": "done", "summary": "处理完成"}]
```
```python
# 原语代码：发端口名
self.emit_signal("done", {"count": 100})
```
```yaml
# 任务 YAML：端口 done → 信号名 a_complete
emits:
  done: "a_complete"
```

框架在当前 Task 会话内提供 `a_complete` 别名，同时保留 `step_id.done` 引用。原语可以省略任务级映射，直接由后继引用 `step_id.done`。

`emits` 定义端口的命名映射，业务条件成立时仍须由原语调用 `emit_signal()`。原语成功结束后，框架只自动发出生命周期信号 `__success__`，各业务端口继续按原语的业务判断触发。

### 直接模式（向后兼容）

端口名不在 spec.emits 中时，参数被当作**信号名直接发出**。需要 spec.emits
里有该名或有通配符 `"*"`，否则报「未声明」错误：

```python
"emits": [{"name": "*", "summary": "任意信号"}]      # 通配符放行
```
```python
self.emit_signal("a_complete", {"index": 0})          # 直接发信号名
```

现有的 `R2R_Test_SignalProducer` 就用直接模式。

## 2. 等信号：`wait_signal` / `wait_signal_async`

### 阻塞等待

```python
result = self.wait_signal(signal_name, timeout_ms=None)   # None=无限等
# result = {"data": {...}, "metadata": {...}}；超时抛 TimeoutError
data = result["data"]
```

### 非阻塞轮询

```python
result = self.wait_signal_async(signal_name)   # 立即返回；无信号则 None
if result is not None:
    data = result["data"]
```

端口模式/直接模式的判断与 `emit_signal` 对称（端口在 spec.waits 声明 + 任务
配置 `waits:` 映射；或直接用信号名 + `"*"` 通配）。

> **已知限制**：返回的 `metadata["from_step"]` 恒为 `"unknown"`（C++ 侧未实现
> 来源提取），不要依赖它判断信号来源。`metadata` 里可靠的只有 `signal_name`。

> Worker 的信号队列按本次会话过滤，每次等待取出一条消息；重复投递仍应根据业务事件身份处理。SignalGate 使用框架事件身份去重，一个节点的观察不会取走其他节点的事实。有效状态的取反、过期和稳定窗口通过 SignalGate 表达。

## 3. 系统信号

R2R 的四个系统信号由**调度器自动发出**：

| 信号 | 何时自动发出 |
|------|------------|
| `__start__` | 步骤开始执行时 |
| `__success__` | 步骤成功结束时（`execute` 返回成功） |
| `__failure__` | 步骤失败时（`execute` 抛异常或返回失败） |
| `__progress__` | **不自动发**，仅供原语手动发进度 |

原语可手动发系统信号（高级用法，可能与自动发出的叠加）：

```python
self.emit_started(data)      # → __start__
self.emit_succeeded(data)    # → __success__
self.emit_failed(err, data)  # → __failure__
self.emit_progress(data)     # → __progress__（不会与自动信号冲突，推荐用它报进度）
```

便捷方法使用上述系统信号名。业务信号应与原语声明及任务依赖对应，生命周期通知由框架统一管理。

## 4. 任务层依赖：AND / OR

“等上游完成再启动”的依赖通常通过任务配置中的 `waits:` 声明，
由调度器在条件满足后启动原语：

```yaml
# 简单依赖：等 step_a 的 __success__
- step_id: "step_b"
  waits: { start: "step_a" }

# AND：等多个都完成
- step_id: "step_d"
  waits:
    start:
      and: ["b_complete", "c_complete"]

# OR / NOT / 延迟等也支持（and/or/not 逻辑树、{step:, delay_ms:} 叶子）
```

`waits: {start: X}` 里的 `X` 可以是步骤名（解析到该步的 `__success__`）或
具体信号名。这是最常用的编排方式，原语本身保持无状态。

## 5. `background`：常驻步骤

生产者类原语（相机、传感器、持续发流）要一直运行，用 `background: true`：

```yaml
- step_id: "camera"
  action: "R2R.Sensors.HeadCamera"
  background: true          # 常驻
  outputs: { video: "video" }   # 端口 video → 隧道 video
- step_id: "detect"
  waits: { start: "camera" }   # 等 camera 的 __start__
  inputs: { video: "video" }    # 端口 video ← 隧道 video
```

`background: true` 的四条语义：
1. 下游对它的依赖自动解析到 `__start__`（不等它结束）。
2. 不计入会话终止条件（会话不等它跑完）。
3. 恢复失败时不触发全局中止（常驻服务退出属正常）。
4. 会话完成后自动取消它。

**不写 background 的生产者会导致下游永远等不到**：下游默认等 `__success__`，而
常驻原语在任务窗口内不结束、不发 `__success__`。

## 6. 协作式取消：`r2r.is_cancelled()`

取消是**协作式**的：框架置位取消标志，原语需主动检查并优雅退出。

```python
import r2r

def execute(self):
    while not r2r.is_cancelled():      # ✓ 可被取消
        data = sensor.read()
        stream.write(data)
    return self.create_result(True, "stopped")
```

- `r2r.is_cancelled()` 读一段跨进程共享内存，仅一次原子 load、无系统调用，可放
  紧循环里。
- 取消标志置位后，原语应退出循环、释放资源并正常返回。
- **循环型原语应持续检查取消状态**，推荐使用 `while not r2r.is_cancelled():`。
  原语退出并返回后，Worker 才可继续执行后续任务。

## 7. 已废弃信号 API

以下 API 已从多进程 Worker 接口中移除，调用会抛 `NotImplementedError`：

| 废弃 API | 原因 | 替代 |
|---------|------|------|
| `wait_any_signal(names)` | Worker 侧信号 waiter 无 any 实现 | 循环 `wait_signal_async` 各信号实现 OR |
| `wait_all_signals(names)` | 同上，无 all 实现 | 依次 `wait_signal` 每个；或任务配置 `waits:{start:{and:[...]}}` |
| `listen_signal(name, cb)` | 回调无事件驱动者，永不触发 | `wait_signal` / `wait_signal_async` 轮询 |
| `on_cancel(cb)` | 同上 | `while not r2r.is_cancelled():` 轮询 |
| `on_pause` / `on_resume` | 无 `__pause__`/`__resume__` 系统信号 | 自定义信号 + `wait_signal` |
| `request_pause` / `request_resume` | 同上 | 自定义信号 |

## 下一步

- [数据通信](../data-communication/README.md) — 传实际数据（流/blob）
- [testing-and-debugging.md](testing-and-debugging.md) — 验证信号流通
