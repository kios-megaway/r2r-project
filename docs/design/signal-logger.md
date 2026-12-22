# 信号统计和增强 Logger 实现总结

## 测试结果

✅ **测试通过日期**: 2026-09-06 10:27

### 信号统计功能
- ✅ 成功发送 20 个信号
- ✅ 100% 使用共享内存传输（SHM=20, Zenoh=0）
- ✅ 统计信息正确记录和打印

### 增强 Logger 功能
- ✅ 多级别日志正常工作（DEBUG/INFO/WARNING/ERROR/CRITICAL）
- ✅ 结构化 JSON 日志正确输出到文件
- ✅ 彩色控制台输出正常
- ✅ 上下文信息自动添加（原语名、步骤ID、时间戳）

---

## 1. 信号统计系统

### 核心实现

**文件**：
- `r2r_core/include/r2r/core/signal_statistics.hpp`
- `r2r_core/src/core/signal_statistics.cpp`

**功能**：
- 线程安全的单例模式
- 统计指标：发送/接收/超时/丢弃次数
- 延迟统计：平均/最小/最大延迟（微秒）
- 传输模式统计：共享内存 vs Zenoh
- 自动记录（集成到 `emit_signal` 中）

### Python API

```python
import r2r_worker_zenoh as _zenoh

# 获取单个信号统计
stats = _zenoh.get_signal_stats("signal_name")
# 返回: {"signal_name", "emit_count", "receive_count", "timeout_count", 
#         "drop_count", "avg_latency_us", "min_latency_us", "max_latency_us",
#         "shm_count", "zenoh_count"}

# 获取所有信号统计
all_stats = _zenoh.get_all_signal_stats()  # 返回 list[dict]

# 打印统计报告到日志
_zenoh.print_signal_stats()

# 重置统计
_zenoh.reset_signal_stats()  # 重置所有
_zenoh.reset_signal_stats("signal_name")  # 重置特定信号
```

### 统计输出示例

```
[SignalStats] ==================== Signal Statistics ====================
[SignalStats] Total signals tracked: 1
[SignalStats]
[SignalStats] Signal: 'test_signal'
[SignalStats]   Emit: 20, Receive: 0, Timeout: 0, Drop: 0
[SignalStats]   Transport: SHM=20 (100.0%), Zenoh=0 (0.0%)
[SignalStats]
[SignalStats] ============================================================
```

---

## 2. 增强 Logger 系统

### 核心实现

**文件**：
- `r2r-python-sdk/r2r/base.py` - `PrimitiveLogger` 和 `LogLevel` 类

**功能**：
- 多级别日志：DEBUG, INFO, WARNING, ERROR, CRITICAL
- 彩色控制台输出
- 结构化 JSON 日志文件输出
- 自动上下文（原语名、步骤ID、时间戳）
- 参数化配置（`log_file`, `log_level`）
- 集成到 `R2RPrimitiveBase`

### 使用方式

#### 1. 在原语中使用

```python
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="MyPrimitive",
    spec={
        "args": [
            {"name": "log_file", "type": "string", "default": ""},
            {"name": "log_level", "type": "string", "default": "INFO"}
        ]
    }
)
class MyPrimitive(R2RPrimitiveBase):
    def execute(self):
        # Logger 自动初始化，可直接使用
        self.logger.debug("Debug message", context="value")
        self.logger.info("Processing started", count=10)
        self.logger.warning("Warning", threshold=100)
        self.logger.error("Error occurred", code=500)
        self.logger.critical("Critical error", severity="high")
        
        return self.create_result(True, "Done")
```

#### 2. 在任务配置中指定日志参数

```yaml
- step_id: my_step
  action: MyPrimitive
  params:
    log_file: /tmp/my_primitive.log
    log_level: DEBUG  # DEBUG/INFO/WARNING/ERROR/CRITICAL
```

### 日志输出示例

**控制台输出（彩色）**：
```
[MyPrimitive] DEBUG: Debug message
[MyPrimitive] INFO: Processing started
[MyPrimitive] WARNING: Warning
[MyPrimitive] ERROR: Error occurred
[MyPrimitive] CRITICAL: Critical error
```

**JSON 文件输出**：
```json
{
  "timestamp": "2026-09-06T10:26:50.302515",
  "level": "DEBUG",
  "primitive": "MyPrimitive",
  "step_id": "my_step",
  "message": "Debug message",
  "context": {"context": "value"}
}
{
  "timestamp": "2026-09-06T10:26:50.302629",
  "level": "INFO",
  "primitive": "MyPrimitive",
  "step_id": "my_step",
  "message": "Processing started",
  "context": {"count": 10}
}
```

---

## 3. 文件清单

### 新增文件

**信号统计**：
- `r2r_core/include/r2r/core/signal_statistics.hpp`
- `r2r_core/src/core/signal_statistics.cpp`

**测试原语**：
- `primitives/python/R2R_Test_SignalStatsDemo.py`
- `primitives/python/R2R_Test_LoggerDemo.py`

**测试脚本**：
- `test_signal_stats_logger.sh`

### 修改文件

**信号统计集成**：
- `r2r_core/src/core/worker_zenoh_module.cpp` - 添加统计记录和 Python 绑定

**Logger 实现**：
- `r2r-python-sdk/r2r/base.py` - 添加 `LogLevel` 和 `PrimitiveLogger` 类
- `r2r-python-sdk/r2r/__init__.py` - 导出新类型

**配置文件**：
- `config/tasks.yaml` - 添加测试任务
- `config/test_node_manifest.yaml` - 添加测试原语声明

---

## 4. 编译和测试

### 编译
```bash
cd <workspace>/r2r
cmake --build build --target r2r_daemon -j$(nproc)
```

### 运行测试
```bash
cd <workspace>
./test_signal_stats_logger.sh
```

### 测试结果
```
✅ Logger 功能正常 (找到 4 条日志)
✅ 信号统计功能正常 (找到 16 条统计)
```

---

## 5. 性能特点

### 信号统计
- **线程安全**：使用原子操作和互斥锁
- **低开销**：仅在发送/接收时记录，无额外轮询
- **实时更新**：统计数据实时可查

### Logger
- **高效输出**：行缓冲模式
- **结构化数据**：JSON 格式便于解析
- **灵活配置**：支持运行时调整日志级别

---

## 6. 后续优化方向

1. **信号统计增强**：
   - 添加延迟直方图分析
   - 支持信号统计持久化
   - 添加 Web UI 可视化

2. **Logger 增强**：
   - 支持日志轮转（按大小或时间）
   - 支持远程日志收集（syslog, 网络）
   - 添加日志过滤和搜索功能

3. **监控集成**：
   - 集成 Prometheus metrics
   - 添加性能告警
   - 支持分布式追踪
