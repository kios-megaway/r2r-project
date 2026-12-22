# 系统信号扩展设计方案

## 目标
为 R2R 信号系统增加标准的系统信号类型和便捷 API。

---

## 1. 系统信号类型定义

### 1.1 信号名称规范
所有系统信号使用 `__` 前缀：

```cpp
// 生命周期信号
__started      // 原语启动完成
__finished     // 原语正常结束
__failed       // 原语执行失败
__succeeded    // 原语执行成功

// 控制信号
__pause        // 暂停请求
__resume       // 恢复请求
__cancel       // 取消请求
```

### 1.2 C++ 常量定义

在 `r2r/r2r_core/include/r2r/core/system_signals.hpp`：

```cpp
#pragma once

namespace r2r::core {

// 系统信号名称常量
namespace SystemSignals {
    // 生命周期信号
    constexpr const char* STARTED = "__started";
    constexpr const char* FINISHED = "__finished";
    constexpr const char* FAILED = "__failed";
    constexpr const char* SUCCEEDED = "__succeeded";
    
    // 控制信号
    constexpr const char* PAUSE = "__pause";
    constexpr const char* RESUME = "__resume";
    constexpr const char* CANCEL = "__cancel";
}

}  // namespace r2r::core
```

---

## 2. Python API 扩展

### 2.1 发送系统信号的便捷方法

在 `R2RPrimitiveBase` 中添加：

```python
def emit_started(self, data: dict = None):
    """发送启动完成信号"""
    self.emit_signal("__started", data or {})

def emit_finished(self, data: dict = None):
    """发送正常结束信号"""
    self.emit_signal("__finished", data or {})

def emit_failed(self, error: str, data: dict = None):
    """发送失败信号"""
    payload = data or {}
    payload["error"] = error
    self.emit_signal("__failed", payload)

def emit_succeeded(self, result: dict = None):
    """发送成功信号"""
    self.emit_signal("__succeeded", result or {})

def request_pause(self, reason: str = ""):
    """请求暂停"""
    self.emit_signal("__pause", {"reason": reason})

def request_resume(self, reason: str = ""):
    """请求恢复"""
    self.emit_signal("__resume", {"reason": reason})
```

### 2.2 系统信号回调注册

```python
def on_pause(self, callback):
    """注册暂停信号回调
    
    Args:
        callback: 回调函数，签名为 callback(data: dict, metadata: dict)
    """
    self.register_signal_listener("__pause", callback)

def on_resume(self, callback):
    """注册恢复信号回调"""
    self.register_signal_listener("__resume", callback)

def on_cancel(self, callback):
    """注册取消信号回调"""
    self.register_signal_listener("__cancel", callback)
```

---

## 3. 使用示例

### 3.1 发送系统信号

```python
@r2r.primitive(
    name="R2R.Task.Worker",
    cost=0.5,
    spec={
        "summary": "任务处理器",
        "args": [],
        "inputs": [],
        "outputs": [],
        "emits": [
            {"name": "__started", "summary": "启动完成"},
            {"name": "__succeeded", "summary": "执行成功"},
            {"name": "__failed", "summary": "执行失败"}
        ],
        "waits": []
    }
)
class R2R_Task_Worker(R2RPrimitiveBase):
    def execute(self):
        # 发送启动信号
        self.emit_started({"timestamp": self.get_time_us()})
        
        try:
            # 执行任务
            result = self.do_work()
            
            # 发送成功信号
            self.emit_succeeded({"result": result})
            
        except Exception as e:
            # 发送失败信号
            self.emit_failed(str(e), {"traceback": traceback.format_exc()})
            raise
        
        return self.create_result(True, "完成")
```

### 3.2 响应系统信号

```python
@r2r.primitive(
    name="R2R.Task.Pausable",
    cost=0.5,
    spec={
        "summary": "可暂停的任务",
        "args": [],
        "inputs": [],
        "outputs": [],
        "emits": [],
        "waits": [
            {"name": "__pause", "summary": "暂停请求"},
            {"name": "__resume", "summary": "恢复请求"}
        ]
    }
)
class R2R_Task_Pausable(R2RPrimitiveBase):
    def __init__(self):
        super().__init__()
        self.paused = False
        
        # 注册暂停/恢复回调
        self.on_pause(self._handle_pause)
        self.on_resume(self._handle_resume)
    
    def _handle_pause(self, data, metadata):
        """处理暂停请求"""
        self.logger.info(f"收到暂停请求: {data.get('reason', '')}")
        self.paused = True
    
    def _handle_resume(self, data, metadata):
        """处理恢复请求"""
        self.logger.info(f"收到恢复请求: {data.get('reason', '')}")
        self.paused = False
    
    def execute(self):
        for i in range(100):
            # 检查暂停状态
            while self.paused:
                time.sleep(0.1)
            
            # 执行工作
            self.do_step(i)
        
        return self.create_result(True, "完成")
```

---

## 4. 实现步骤

### 阶段 1：C++ 基础设施
1. 创建 `system_signals.hpp` 定义常量
2. 更新 `signal_router.cpp` 识别系统信号

### 阶段 2：Python API
1. 在 `base.py` 中添加便捷方法
2. 扩展信号回调机制
3. 更新文档

### 阶段 3：测试验证
1. 创建测试原语
2. E2E 测试
3. 更新示例

---

## 5. 向后兼容性

- ✅ 现有的 `emit_signal()` 和 `wait_signal()` 继续工作
- ✅ 系统信号只是预定义的特殊信号名
- ✅ 回调机制基于现有的 `register_signal_listener()`

---

开始实现？
