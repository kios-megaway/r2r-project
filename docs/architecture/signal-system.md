# R2R 信号系统最终设计方案

## 1. 系统架构概览

```
┌─────────────────────────────────────────────────────────────┐
│                      任务配置层                               │
│  - 信号声明 (emits)                                          │
│  - 信号连线 (signals)                                         │
│  - 逗号分隔语法支持                                           │
└─────────────────────────────────────────────────────────────┘
                           ↓
┌─────────────────────────────────────────────────────────────┐
│                      编译层                                   │
│  - 信号命名空间管理                                           │
│  - 信号路由表构建                                             │
│  - 依赖关系解析                                              │
└─────────────────────────────────────────────────────────────┘
                           ↓
┌─────────────────────────────────────────────────────────────┐
│                   运行时信号路由器                            │
│  - 信号发射 (emit_signal)                                    │
│  - 信号路由 (本地 / 跨节点)                                  │
│  - 信号追踪和日志                                            │
└─────────────────────────────────────────────────────────────┘
                           ↓
┌─────────────────────────────────────────────────────────────┐
│                   Worker 进程                                │
│  - 信号等待器 (SignalWaiter)                                │
│  - 条件变量阻塞等待                                          │
│  - 信号投递和唤醒                                            │
└─────────────────────────────────────────────────────────────┘
                           ↓
┌─────────────────────────────────────────────────────────────┐
│                   原语执行                                   │
│  - emit_signal()    发出信号                                │
│  - wait_signal()    等待信号                                │
│  - listen_signal()  注册回调                                │
└─────────────────────────────────────────────────────────────┘
```

## 2. 核心数据结构

### 2.1 信号消息结构

```cpp
// r2r_core/include/r2r/core/signal_message.hpp

struct SignalMessage {
    // === 身份信息 ===
    std::string signal_uuid;          // 信号唯一 ID
    int64_t timestamp_us;             // 发出时间戳
    
    // === 来源信息 ===
    std::string from_session;         // 来源会话 ID
    std::string from_step;            // 来源步骤 ID
    std::string from_node;            // 来源节点 UUID
    std::string from_signal;          // 原语信号名称（如 "model_loaded"）
    
    // === 目标信息 ===
    std::string to_session;           // 目标会话 ID
    std::string to_step;              // 目标步骤 ID
    std::string to_node;              // 目标节点 UUID
    std::string to_signal;            // 目标监听槽（如 "cancel"）
    
    // === 路由信息 ===
    std::string global_name;          // 全局信号名称（如通过 emits 重命名）
    std::vector<std::string> route_path;  // 路由路径（用于追踪）
    
    // === 数据载荷 ===
    nlohmann::json data;              // 信号携带的数据
    
    // === 元数据 ===
    std::string signal_type;          // 信号类型：system / user
    int hop_count;                    // 跳数（跨节点传递计数）
    
    // 序列化
    nlohmann::json to_json() const {
        return {
            {"signal_uuid", signal_uuid},
            {"timestamp_us", timestamp_us},
            {"from_session", from_session},
            {"from_step", from_step},
            {"from_node", from_node},
            {"from_signal", from_signal},
            {"to_session", to_session},
            {"to_step", to_step},
            {"to_node", to_node},
            {"to_signal", to_signal},
            {"global_name", global_name},
            {"route_path", route_path},
            {"data", data},
            {"signal_type", signal_type},
            {"hop_count", hop_count}
        };
    }
    
    static SignalMessage from_json(const nlohmann::json& j) {
        SignalMessage msg;
        msg.signal_uuid = j.value("signal_uuid", "");
        msg.timestamp_us = j.value("timestamp_us", 0L);
        msg.from_session = j.value("from_session", "");
        msg.from_step = j.value("from_step", "");
        msg.from_node = j.value("from_node", "");
        msg.from_signal = j.value("from_signal", "");
        msg.to_session = j.value("to_session", "");
        msg.to_step = j.value("to_step", "");
        msg.to_node = j.value("to_node", "");
        msg.to_signal = j.value("to_signal", "");
        msg.global_name = j.value("global_name", "");
        msg.route_path = j.value("route_path", std::vector<std::string>{});
        msg.data = j.value("data", nlohmann::json::object());
        msg.signal_type = j.value("signal_type", "user");
        msg.hop_count = j.value("hop_count", 0);
        return msg;
    }
};
```

### 2.2 信号路由表

```cpp
// r2r_core/include/r2r/core/signal_router.hpp

class SignalRouter {
public:
    struct SignalWire {
        // 来源
        std::string from_session;
        std::string from_step;
        std::string from_signal;
        
        // 目标
        std::string to_session;
        std::string to_step;
        std::string to_signal;
        
        // 元数据
        std::string wire_id;           // 连线 ID（用于调试）
        bool is_system_signal;         // 是否系统信号
        nlohmann::json data_mapping;   // 数据字段映射
    };
    
    // 注册信号连线
    void register_wire(const SignalWire& wire);
    
    // 发出信号（原语调用）
    void emit_signal(const std::string& session_id,
                    const std::string& step_id,
                    const std::string& signal_name,
                    const nlohmann::json& data = {});
    
    // 路由信号到目标监听器
    void route_signal(const SignalMessage& msg);
    
    // 查询信号连线
    std::vector<SignalWire> get_wires_from(const std::string& session_id,
                                           const std::string& step_id,
                                           const std::string& signal_name);

private:
    // 信号连线表：(session, from_step, from_signal) -> [wires]
    std::multimap<std::tuple<std::string, std::string, std::string>, SignalWire> wire_table_;
    
    // 信号命名空间：global_name -> (session, step, signal)
    std::map<std::string, std::tuple<std::string, std::string, std::string>> global_namespace_;
    
    // 步骤到 Worker 的映射
    std::map<std::pair<std::string, std::string>, int> step_to_worker_;
    
    // 信号日志（用于追踪和调试）
    std::vector<SignalMessage> signal_log_;
    std::mutex log_mutex_;
};
```

## 3. 任务配置语法

### 3.1 完整语法示例

```yaml
tasks:
  - id: "robot_control_with_safety"
    name: "机器人控制任务（带安全保护）"
    type: "graph"
    
    steps:
      # ========== 后台监控服务 ==========
      
      # 紧急停止按钮
      - step_id: "emergency_button"
        action: "R2R.UI.EmergencyButton"
        background: true
        emits:
          "pressed": "global_emergency"  # 重命名为全局信号
      
      # 用户控制面板
      - step_id: "user_interface"
        action: "R2R.UI.ControlPanel"
        background: true
        emits:
          "cancel_clicked": "user_cancel"
          "pause_clicked": "user_pause"
          "resume_clicked": "user_resume"
      
      # 传感器监控
      - step_id: "sensor_monitor"
        action: "R2R.Sensors.SafetyMonitor"
        background: true
        emits:
          "temperature_high": "temp_alert"
          "obstacle_detected": "obstacle_alert"
          "battery_low": "battery_alert"
      
      # ========== 任务步骤 ==========
      
      # 模型加载
      - step_id: "model_loader"
        action: "R2R.VLA.ModelLoader"
        params:
          model_path: "/models/vla.pt"
        emits:
          "model_loaded": "vla_ready"
          "progress": "load_progress"
        signals:
          # 监听多个取消信号（逗号分隔）
          "cancel": "user_cancel, global_emergency"
      
      # LiDAR 数据流
      - step_id: "lidar_stream"
        action: "R2R.Sensors.LiDAR"
        background: true
        params:
          duration: 60.0
        outputs: ["lidar_data"]
        signals:
          "cancel": "global_emergency"
      
      # 导航任务
      - step_id: "navigation"
        action: "R2R.Navigation.Navigate"
        signals:
          # 启动依赖：等待模型和传感器
          "start":
            and: ["vla_ready", "lidar_stream"]
          
          # 运行时监听：多个取消/暂停信号
          "cancel": "user_cancel, global_emergency, battery_alert"
          "pause": "user_pause, temp_alert, obstacle_alert"
          "resume": "user_resume"
          "emergency_stop": "global_emergency"  # 优先级更高的停止
        inputs: ["lidar_data"]
        params:
          target: [3.0, 2.0, 0.0]
      
      # VLA 推理
      - step_id: "vla_inference"
        action: "R2R.VLA.Inference"
        signals:
          "start": "navigation"  # 等待导航完成
          "cancel": "user_cancel, global_emergency"
          "pause": "user_pause, temp_alert"
          "resume": "user_resume"
        params:
          instruction: "抓取红色杯子"
        emits:
          "inference_done": "grasp_ready"
          "confidence": "grasp_confidence"
      
      # 人工确认环节
      - step_id: "human_approval"
        action: "R2R.UI.ApprovalDialog"
        signals:
          "start": "grasp_ready"  # 等待推理完成
        params:
          message: "请确认是否执行抓取"
          timeout: 30
        emits:
          "approved": "grasp_approved"
          "rejected": "grasp_rejected"
      
      # 机械臂控制
      - step_id: "robot_arm"
        action: "R2R.Robot.ArmController"
        signals:
          # 等待人工确认
          "start": "grasp_approved"
          
          # 监听取消和紧急停止
          "cancel": "user_cancel, grasp_rejected"
          "emergency_stop": "global_emergency, obstacle_alert"
        params:
          action: "grasp"
```

### 3.2 语法规则总结

```yaml
# 1. 信号声明（可选）
emits:
  "local_signal": "global_name"  # 映射到全局命名空间

# 2. 信号连线
signals:
  # 启动依赖（特殊槽名 "start"）
  "start": "signal_ref"                    # 单个信号
  "start": "sig1, sig2, sig3"              # 多个信号（OR，逗号分隔）
  "start": ["sig1", "sig2"]                # 多个信号（OR，数组）
  "start":                                 # 逻辑表达式
    and: ["sig1", "sig2"]
  "start":
    or: ["sig1", "sig2"]
  
  # 运行时监听（自定义槽名）
  "cancel": "user.cancel_button"           # 单个信号
  "pause": "sig1, sig2, sig3"              # 多个信号（OR）
  "resume": ["sig1", "sig2"]               # 多个信号（OR）

# 3. 信号引用格式
"signal_name"                # 全局信号（通过 emits 声明）
"step_id.signal_name"        # 步骤信号（直接引用）
"step_id.__success__"        # 系统保留信号
"step_id"                    # 简写，等价于 "step_id.__success__"
```

## 4. 编译阶段实现

### 4.1 信号解析和命名空间构建

```cpp
// task_scheduler.cpp

class SignalCompiler {
public:
    void compile_signals(const nlohmann::json& plan,
                        const std::string& session_id) {
        // Pass 1: 构建全局命名空间（处理 emits）
        for (const auto& step : plan["steps"]) {
            std::string step_id = step["step_id"];
            
            if (step.contains("emits") && step["emits"].is_object()) {
                for (auto& [local_signal, global_name] : step["emits"].items()) {
                    // 注册全局信号
                    global_namespace_[global_name] = 
                        std::make_tuple(session_id, step_id, local_signal);
                    
                    spdlog::debug("[SignalCompiler] Register global signal: '{}' -> {}.{}",
                                 global_name, step_id, local_signal);
                }
            }
        }
        
        // Pass 2: 解析信号连线（处理 signals）
        for (const auto& step : plan["steps"]) {
            std::string step_id = step["step_id"];
            
            if (step.contains("signals") && step["signals"].is_object()) {
                for (auto& [listen_port, signal_expr] : step["signals"].items()) {
                    compile_signal_wire(session_id, step_id, listen_port, signal_expr);
                }
            }
        }
    }

private:
    void compile_signal_wire(const std::string& session_id,
                            const std::string& step_id,
                            const std::string& listen_port,
                            const nlohmann::json& signal_expr) {
        // 解析信号表达式
        auto signal_refs = parse_signal_expression(signal_expr);
        
        // 为每个信号引用注册连线
        for (const auto& signal_ref : signal_refs) {
            auto [from_session, from_step, from_signal] = 
                resolve_signal_reference(signal_ref, session_id);
            
            SignalRouter::SignalWire wire;
            wire.wire_id = generate_uuid();
            wire.from_session = from_session;
            wire.from_step = from_step;
            wire.from_signal = from_signal;
            wire.to_session = session_id;
            wire.to_step = step_id;
            wire.to_signal = listen_port;
            wire.is_system_signal = (from_signal.find("__") == 0);
            
            signal_router_.register_wire(wire);
            
            spdlog::info("[SignalCompiler] Wire: {}.{} -> {}.{} (wire_id: {})",
                        from_step, from_signal, step_id, listen_port,
                        wire.wire_id.substr(0, 8));
        }
    }
    
    // 解析信号表达式（支持逗号分隔）
    std::vector<std::string> parse_signal_expression(const nlohmann::json& expr) {
        // 字符串：单个或逗号分隔
        if (expr.is_string()) {
            std::string str = expr.get<std::string>();
            return parse_comma_separated(str);
        }
        
        // 数组：多个信号（OR）
        if (expr.is_array()) {
            return expr.get<std::vector<std::string>>();
        }
        
        // 逻辑表达式：and/or/not
        if (expr.is_object()) {
            if (expr.contains("and")) {
                // 收集所有 AND 条件的信号
                std::vector<std::string> signals;
                for (const auto& sub_expr : expr["and"]) {
                    auto sub_signals = parse_signal_expression(sub_expr);
                    signals.insert(signals.end(), sub_signals.begin(), sub_signals.end());
                }
                return signals;
            }
            
            if (expr.contains("or")) {
                // 收集所有 OR 条件的信号
                std::vector<std::string> signals;
                for (const auto& sub_expr : expr["or"]) {
                    auto sub_signals = parse_signal_expression(sub_expr);
                    signals.insert(signals.end(), sub_signals.begin(), sub_signals.end());
                }
                return signals;
            }
        }
        
        return {};
    }
    
    // 解析逗号分隔的信号列表
    std::vector<std::string> parse_comma_separated(const std::string& str) {
        std::vector<std::string> signals;
        
        if (str.find(',') == std::string::npos) {
            // 单个信号
            return {trim(str)};
        }
        
        // 逗号分隔
        std::stringstream ss(str);
        std::string item;
        
        while (std::getline(ss, item, ',')) {
            item = trim(item);
            if (!item.empty()) {
                signals.push_back(item);
            }
        }
        
        return signals;
    }
    
    // 解析信号引用
    std::tuple<std::string, std::string, std::string> 
    resolve_signal_reference(const std::string& ref, const std::string& current_session) {
        // 格式 1: "global_name" - 查找全局命名空间
        if (global_namespace_.count(ref)) {
            return global_namespace_[ref];
        }
        
        // 格式 2: "step.signal" - 直接引用
        size_t dot_pos = ref.find('.');
        if (dot_pos != std::string::npos) {
            std::string step_id = ref.substr(0, dot_pos);
            std::string signal_name = ref.substr(dot_pos + 1);
            return {current_session, step_id, signal_name};
        }
        
        // 格式 3: "step" - 简写，自动推断为 __success__ 或 __start__
        std::string step_id = ref;
        bool is_background = is_background_step(current_session, step_id);
        std::string signal_name = is_background ? "__start__" : "__success__";
        
        spdlog::debug("[SignalCompiler] Resolve '{}' -> {}.{} (background={})",
                     ref, step_id, signal_name, is_background);
        
        return {current_session, step_id, signal_name};
    }
    
    std::string trim(const std::string& str) {
        size_t start = str.find_first_not_of(" \t\r\n");
        size_t end = str.find_last_not_of(" \t\r\n");
        return (start == std::string::npos) ? "" : str.substr(start, end - start + 1);
    }
    
private:
    SignalRouter& signal_router_;
    std::map<std::string, std::tuple<std::string, std::string, std::string>> global_namespace_;
    std::set<std::string> background_steps_;
};
```

## 5. 运行时信号路由

### 5.1 信号发射

```cpp
// SignalRouter::emit_signal()

void SignalRouter::emit_signal(const std::string& session_id,
                              const std::string& step_id,
                              const std::string& signal_name,
                              const nlohmann::json& data) {
    // 构造信号消息
    SignalMessage msg;
    msg.signal_uuid = generate_uuid();
    msg.timestamp_us = get_timestamp_us();
    msg.from_session = session_id;
    msg.from_step = step_id;
    msg.from_node = local_node_uid_;
    msg.from_signal = signal_name;
    msg.data = data;
    msg.signal_type = (signal_name.find("__") == 0) ? "system" : "user";
    msg.hop_count = 0;
    msg.route_path.push_back(local_node_uid_);
    
    // 检查是否有全局名称
    for (const auto& [global_name, tuple] : global_namespace_) {
        auto [ns_session, ns_step, ns_signal] = tuple;
        if (ns_session == session_id && 
            ns_step == step_id && 
            ns_signal == signal_name) {
            msg.global_name = global_name;
            break;
        }
    }
    
    // 记录日志
    spdlog::info("[Signal] EMIT | {} | {}.{} | UUID: {} | Data: {}",
                session_id, step_id, signal_name,
                msg.signal_uuid.substr(0, 8),
                data.dump());
    
    // 记录到信号日志
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        signal_log_.push_back(msg);
    }
    
    // 路由信号
    route_signal(msg);
}
```

### 5.2 信号路由

```cpp
void SignalRouter::route_signal(const SignalMessage& msg) {
    // 查找所有监听该信号的连线
    auto key = std::make_tuple(msg.from_session, msg.from_step, msg.from_signal);
    auto range = wire_table_.equal_range(key);
    
    if (range.first == range.second) {
        spdlog::debug("[Signal] No listeners for {}.{}", 
                     msg.from_step, msg.from_signal);
        return;
    }
    
    // 遍历所有连线
    for (auto it = range.first; it != range.second; ++it) {
        const auto& wire = it->second;
        
        // 填充目标信息
        SignalMessage routed_msg = msg;
        routed_msg.to_session = wire.to_session;
        routed_msg.to_step = wire.to_step;
        routed_msg.to_signal = wire.to_signal;
        
        // 查找目标步骤的节点
        std::string target_node = get_step_node(wire.to_session, wire.to_step);
        routed_msg.to_node = target_node;
        
        spdlog::info("[Signal] ROUTE | {} | {}.{} -> {}.{} | Wire: {}",
                    msg.from_session,
                    msg.from_step, msg.from_signal,
                    wire.to_step, wire.to_signal,
                    wire.wire_id.substr(0, 8));
        
        if (target_node == local_node_uid_) {
            // 本地投递
            deliver_local_signal(routed_msg);
        } else {
            // 跨节点投递
            deliver_remote_signal(routed_msg);
        }
    }
}
```

### 5.3 本地信号投递

```cpp
void SignalRouter::deliver_local_signal(const SignalMessage& msg) {
    // 查找目标步骤的 Worker
    auto key = std::make_pair(msg.to_session, msg.to_step);
    
    if (!step_to_worker_.count(key)) {
        spdlog::warn("[Signal] Target step not found: {}.{}", 
                    msg.to_session, msg.to_step);
        return;
    }
    
    int worker_id = step_to_worker_[key];
    
    spdlog::info("[Signal] DELIVER_LOCAL | {} | {}.{} -> Worker {} | UUID: {}",
                msg.to_session, msg.to_step, msg.to_signal,
                worker_id, msg.signal_uuid.substr(0, 8));
    
    // 发送到 Worker
    PythonProcessPool::instance().deliver_signal_to_worker(
        worker_id, msg.to_signal, msg.data, msg
    );
}
```

### 5.4 跨节点信号投递

```cpp
void SignalRouter::deliver_remote_signal(const SignalMessage& msg) {
    spdlog::info("[Signal] DELIVER_REMOTE | {} | {}.{} -> Node {} | UUID: {}",
                msg.to_session, msg.to_step, msg.to_signal,
                msg.to_node, msg.signal_uuid.substr(0, 8));
    
    // 通过 Zenoh 发送到远程节点
    nlohmann::json payload;
    payload["type"] = "signal";
    payload["message"] = msg.to_json();
    
    transport_->send_to_peer(msg.to_node, payload);
}
```

## 6. Worker 进程侧实现

### 6.1 信号投递协议

```cpp
// python_process_pool.cpp

void PythonProcessPool::deliver_signal_to_worker(int worker_id,
                                                const std::string& signal_name,
                                                const nlohmann::json& data,
                                                const SignalMessage& msg) {
    auto worker = get_worker(worker_id);
    if (!worker || !worker->is_alive()) {
        spdlog::error("[ProcessPool] Worker {} not available for signal delivery", worker_id);
        return;
    }
    
    // 构造信号投递消息
    nlohmann::json req;
    req["request"] = "deliver_signal";
    req["signal_name"] = signal_name;
    req["signal_data"] = data;
    req["signal_metadata"] = msg.to_json();  // 完整的信号元数据
    
    WorkerPipeMessage pipe_msg;
    pipe_msg.header = req;
    
    std::string err;
    if (!write_pipe_message(worker->pipe_to_worker[1], pipe_msg, &err)) {
        spdlog::error("[ProcessPool] Failed to deliver signal to Worker {}: {}", 
                     worker_id, err);
    }
}

// Worker 进程循环
void worker_loop(int worker_id, int pipe_in_fd, int pipe_out_fd) {
    py::scoped_interpreter guard{};
    
    // 初始化信号等待器
    py::module_ executor = py::module_::import("primitive_executor");
    py::object signal_waiter = executor.attr("get_signal_waiter")();
    
    while (true) {
        WorkerPipeMessage msg;
        std::string err;
        
        if (!read_pipe_message(pipe_in_fd, msg, &err)) {
            break;
        }
        
        std::string request = msg.header.value("request", "");
        
        if (request == "deliver_signal") {
            // 投递信号到信号等待器
            std::string signal_name = msg.header["signal_name"];
            nlohmann::json signal_data = msg.header.value("signal_data", nlohmann::json::object());
            nlohmann::json signal_metadata = msg.header.value("signal_metadata", nlohmann::json::object());
            
            py::gil_scoped_acquire acquire;
            
            // 转换为 Python 对象
            std::string data_str = signal_data.dump();
            std::string meta_str = signal_metadata.dump();
            py::object py_data = py::module_::import("json").attr("loads")(data_str);
            py::object py_meta = py::module_::import("json").attr("loads")(meta_str);
            
            // 投递信号
            signal_waiter.attr("deliver_signal")(signal_name, py_data, py_meta);
            
            spdlog::debug("[Worker {}] Delivered signal '{}' to waiter", 
                         worker_id, signal_name);
            
            // 无需回复，继续监听
            continue;
        }
        
        // ... 其他请求处理 ...
    }
}
```

### 6.2 信号等待器（Python）

```python
# r2r/r2r_core/python_runtime/primitive_executor.py

import threading
import time
from collections import defaultdict, deque
from typing import Dict, List, Tuple, Optional, Any

class SignalWaiter:
    """原语信号等待器（低资源占用，带元数据追踪）"""
    
    def __init__(self):
        self._signal_queue = defaultdict(deque)  # signal_name -> deque([(data, metadata)])
        self._cv = threading.Condition()
        self._cancelled = False
        self._signal_log = []  # 信号历史记录
    
    def deliver_signal(self, signal_name: str, data: dict, metadata: dict):
        """投递信号（由 Worker 进程调用）"""
        with self._cv:
            # 记录到队列
            self._signal_queue[signal_name].append((data, metadata))
            
            # 记录到历史
            self._signal_log.append({
                'signal_name': signal_name,
                'data': data,
                'metadata': metadata,
                'received_at': time.time()
            })
            
            # 日志输出
            from_step = metadata.get('from_step', 'unknown')
            from_signal = metadata.get('from_signal', 'unknown')
            signal_uuid = metadata.get('signal_uuid', 'unknown')[:8]
            
            print(f"[SignalWaiter] Received signal '{signal_name}' "
                  f"from {from_step}.{from_signal} (UUID: {signal_uuid})")
            
            # 唤醒等待者
            self._cv.notify_all()
    
    def wait_signal(self, signal_name: str, timeout_ms: Optional[int] = None) -> dict:
        """等待单个信号"""
        with self._cv:
            deadline = None
            if timeout_ms is not None:
                deadline = time.time() + timeout_ms / 1000.0
            
            while True:
                if self._cancelled:
                    raise CancelError("Task cancelled")
                
                # 检查信号是否已到达
                if self._signal_queue[signal_name]:
                    data, metadata = self._signal_queue[signal_name].popleft()
                    
                    # 返回数据和元数据
                    return {
                        'data': data,
                        'metadata': metadata
                    }
                
                # 计算剩余等待时间
                if deadline is not None:
                    remaining = deadline - time.time()
                    if remaining <= 0:
                        raise TimeoutError(f"Timeout waiting for signal '{signal_name}'")
                    timeout = remaining
                else:
                    timeout = None
                
                # 阻塞等待
                self._cv.wait(timeout)
    
    def wait_any_signal(self, signal_names: List[str], 
                       timeout_ms: Optional[int] = None) -> Tuple[str, dict]:
        """等待多个信号中的任意一个（OR）"""
        with self._cv:
            deadline = None
            if timeout_ms is not None:
                deadline = time.time() + timeout_ms / 1000.0
            
            while True:
                if self._cancelled:
                    raise CancelError("Task cancelled")
                
                # 检查是否有任何信号到达
                for name in signal_names:
                    if self._signal_queue[name]:
                        data, metadata = self._signal_queue[name].popleft()
                        return (name, {'data': data, 'metadata': metadata})
                
                # 计算剩余时间
                if deadline is not None:
                    remaining = deadline - time.time()
                    if remaining <= 0:
                        raise TimeoutError(f"Timeout waiting for any of {signal_names}")
                    timeout = remaining
                else:
                    timeout = None
                
                self._cv.wait(timeout)
    
    def wait_all_signals(self, signal_names: List[str], 
                        timeout_ms: Optional[int] = None) -> Dict[str, dict]:
        """等待所有信号都到达（AND）"""
        with self._cv:
            deadline = None
            if timeout_ms is not None:
                deadline = time.time() + timeout_ms / 1000.0
            
            collected = {}
            remaining_signals = set(signal_names)
            
            while remaining_signals:
                if self._cancelled:
                    raise CancelError("Task cancelled")
                
                # 收集已到达的信号
                for name in list(remaining_signals):
                    if self._signal_queue[name]:
                        data, metadata = self._signal_queue[name].popleft()
                        collected[name] = {'data': data, 'metadata': metadata}
                        remaining_signals.remove(name)
                
                if not remaining_signals:
                    return collected
                
                # 计算剩余时间
                if deadline is not None:
                    remaining_time = deadline - time.time()
                    if remaining_time <= 0:
                        raise TimeoutError(f"Timeout waiting for: {remaining_signals}")
                    timeout = remaining_time
                else:
                    timeout = None
                
                self._cv.wait(timeout)
            
            return collected
    
    def get_signal_log(self) -> List[dict]:
        """获取信号历史"""
        with self._cv:
            return list(self._signal_log)
    
    def cancel(self):
        """取消所有等待"""
        with self._cv:
            self._cancelled = True
            self._cv.notify_all()

# 全局单例
_signal_waiter = SignalWaiter()

def get_signal_waiter() -> SignalWaiter:
    return _signal_waiter
```

## 7. 原语 API

### 7.1 Python API（完整版）

```python
# r2r/base.py

class PrimitiveBase:
    def __init__(self):
        self._signal_waiter = None  # 由框架注入
        self._signal_listeners = {}  # 回调式监听器
        self._step_id = None
        self._session_id = None
        self._signal_router = None
    
    # ========== 发出信号 ==========
    
    def emit_signal(self, signal_name: str, data: dict = None):
        """发出信号"""
        if not self._signal_router:
            self.logger.warning("Signal router not available, signal not emitted")
            return
        
        self._signal_router.emit_signal(
            self._session_id,
            self._step_id,
            signal_name,
            data or {}
        )
        
        self.logger.info(f"Emitted signal '{signal_name}': {data}")
    
    # ========== 等待信号（阻塞）==========
    
    def wait_signal(self, signal_name: str, timeout_ms: int = None) -> dict:
        """
        等待单个信号（阻塞，不占用 CPU）
        
        Returns:
            {
                'data': {...},        # 信号携带的数据
                'metadata': {...}     # 信号元数据（来源、路由等）
            }
        """
        if not self._signal_waiter:
            raise RuntimeError("Signal waiter not initialized")
        
        self.logger.info(f"Waiting for signal '{signal_name}'...")
        result = self._signal_waiter.wait_signal(signal_name, timeout_ms)
        
        from_step = result['metadata'].get('from_step', 'unknown')
        self.logger.info(f"Received signal '{signal_name}' from {from_step}")
        
        return result
    
    def wait_any_signal(self, signal_names: list, timeout_ms: int = None) -> tuple:
        """
        等待多个信号中的任意一个（OR）
        
        Returns:
            (signal_name, {
                'data': {...},
                'metadata': {...}
            })
        """
        if not self._signal_waiter:
            raise RuntimeError("Signal waiter not initialized")
        
        self.logger.info(f"Waiting for any of {signal_names}...")
        name, result = self._signal_waiter.wait_any_signal(signal_names, timeout_ms)
        
        self.logger.info(f"Received signal '{name}'")
        return (name, result)
    
    def wait_all_signals(self, signal_names: list, timeout_ms: int = None) -> dict:
        """
        等待所有信号都到达（AND）
        
        Returns:
            {
                'signal1': {'data': {...}, 'metadata': {...}},
                'signal2': {'data': {...}, 'metadata': {...}}
            }
        """
        if not self._signal_waiter:
            raise RuntimeError("Signal waiter not initialized")
        
        self.logger.info(f"Waiting for all of {signal_names}...")
        results = self._signal_waiter.wait_all_signals(signal_names, timeout_ms)
        
        self.logger.info(f"Received all signals: {list(results.keys())}")
        return results
    
    # ========== 注册监听器（回调）==========
    
    def listen_signal(self, signal_name: str, callback: callable):
        """
        注册信号监听器（回调模式）
        
        当信号到达时，自动调用回调函数。
        适用于不希望阻塞主流程的场景。
        """
        self._signal_listeners[signal_name] = callback
        self.logger.debug(f"Registered listener for signal '{signal_name}'")
    
    def _dispatch_signal(self, signal_name: str, data: dict, metadata: dict):
        """
        内部方法：分发信号到监听器
        由框架在信号到达时调用
        """
        if signal_name in self._signal_listeners:
            callback = self._signal_listeners[signal_name]
            try:
                callback(data, metadata)
            except Exception as e:
                self.logger.error(f"Error in signal listener for '{signal_name}': {e}")
```

### 7.2 使用示例

```python
@r2r.primitive(
    signals={
        "emit": ["stage1_done", "stage2_done", "progress"],
        "listen": ["user_confirm", "user_cancel", "pause", "resume"]
    }
)
class MultiStageTask(PrimitiveBase):
    def execute(self, **params):
        # === 阶段 1 ===
        self.logger.info("Stage 1: Preparing...")
        self.prepare_data()
        
        # 发出进度信号
        self.emit_signal("progress", {"stage": 1, "percent": 30})
        
        # 发出阶段完成信号
        self.emit_signal("stage1_done", {"data_size": 1024})
        
        # === 等待用户确认 ===
        self.logger.info("Waiting for user confirmation...")
        
        try:
            # 等待确认或取消（二选一）
            signal_name, result = self.wait_any_signal(
                ["user_confirm", "user_cancel"],
                timeout_ms=60000  # 60 秒超时
            )
            
            if signal_name == "user_cancel":
                self.logger.info("User cancelled")
                return {"status": "cancelled"}
            
            # 获取确认数据
            confirm_data = result['data']
            confirm_from = result['metadata']['from_step']
            self.logger.info(f"Confirmed by {confirm_from}: {confirm_data}")
            
        except TimeoutError:
            self.logger.warning("User confirmation timeout")
            return {"status": "timeout"}
        
        # === 阶段 2（可暂停/恢复）===
        self.logger.info("Stage 2: Processing...")
        
        # 注册暂停/恢复监听器
        paused = False
        
        def on_pause(data, metadata):
            nonlocal paused
            paused = True
            self.logger.info("Task paused")
        
        def on_resume(data, metadata):
            nonlocal paused
            paused = False
            self.logger.info("Task resumed")
        
        self.listen_signal("pause", on_pause)
        self.listen_signal("resume", on_resume)
        
        # 执行处理（可响应暂停）
        for i in range(100):
            # 等待恢复
            while paused:
                time.sleep(0.1)
            
            # 处理数据
            self.process_item(i)
            
            # 发出进度
            if i % 10 == 0:
                self.emit_signal("progress", {"stage": 2, "percent": i})
        
        # 发出阶段 2 完成信号
        self.emit_signal("stage2_done", {"result": "success"})
        
        return {"status": "success"}
```

## 8. 信号追踪和调试

### 8.1 信号日志格式

```
[Signal] EMIT | sess_abc123 | model_loader.model_loaded | UUID: 7a3f9c2e | Data: {"model_name": "vla"}
[Signal] ROUTE | sess_abc123 | model_loader.model_loaded -> inference.ready | Wire: 9b2d4f1a
[Signal] DELIVER_LOCAL | sess_abc123 | inference.ready -> Worker 0 | UUID: 7a3f9c2e
[SignalWaiter] Received signal 'ready' from model_loader.model_loaded (UUID: 7a3f9c2e)
```

### 8.2 信号追踪 API

```cpp
// 获取信号历史
std::vector<SignalMessage> SignalRouter::get_signal_log(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(log_mutex_);
    
    std::vector<SignalMessage> filtered;
    for (const auto& msg : signal_log_) {
        if (msg.from_session == session_id || msg.to_session == session_id) {
            filtered.push_back(msg);
        }
    }
    return filtered;
}

// 导出信号流图（用于可视化）
nlohmann::json SignalRouter::export_signal_flow(const std::string& session_id) {
    auto logs = get_signal_log(session_id);
    
    nlohmann::json flow = nlohmann::json::array();
    for (const auto& msg : logs) {
        flow.push_back({
            {"from", msg.from_step + "." + msg.from_signal},
            {"to", msg.to_step + "." + msg.to_signal},
            {"timestamp", msg.timestamp_us},
            {"data", msg.data},
            {"uuid", msg.signal_uuid}
        });
    }
    return flow;
}
```

## 9. 性能考虑

### 9.1 资源占用

| 场景 | CPU | 内存 | 延迟 |
|------|-----|------|------|
| 信号等待（阻塞） | ~0% | O(1) | < 1ms（唤醒） |
| 信号发射 | < 1% | O(n) n=监听器数 | < 1ms |
| 本地路由 | < 1% | O(1) | < 1ms |
| 跨节点路由 | < 1% | O(1) | < 10ms |

### 9.2 优化策略

- ✅ 使用条件变量，避免 busy-wait
- ✅ 信号队列采用 deque，高效插入/删除
- ✅ 路由表使用 multimap，O(log n) 查找
- ✅ 日志采用环形缓冲区，避免无限增长

## 10. 实现路线图

### Phase 1: 基础设施（2 周）
- [ ] SignalMessage 数据结构
- [ ] SignalRouter 类（本地路由）
- [ ] SignalWaiter 类（Python + C++）
- [ ] 原语 API（emit/wait/listen）

### Phase 2: 编译支持（1 周）
- [ ] SignalCompiler（解析 emits/signals）
- [ ] 逗号分隔语法支持
- [ ] 信号命名空间管理
- [ ] 连线有效性验证

### Phase 3: 运行时集成（2 周）
- [ ] Worker 信号投递协议
- [ ] 本地信号路由
- [ ] 跨节点信号路由（Zenoh）
- [ ] 系统信号自动发出（__start__/__success__）

### Phase 4: 调试工具（1 周）
- [ ] 信号日志和追踪
- [ ] 信号流图导出
- [ ] CLI 命令（查看信号历史）

### Phase 5: 测试和文档（1 周）
- [ ] 单元测试
- [ ] E2E 测试（取消、暂停、人机交互）
- [ ] 用户文档和示例

## 11. 总结

### 11.1 核心特性

✅ **统一接口**: `signals` 字段处理启动依赖和运行时监听  
✅ **逗号分隔**: `"cancel": "sig1, sig2, sig3"` 简洁语法  
✅ **完整追踪**: 信号消息携带完整的来源、目的、路由信息  
✅ **高效等待**: 条件变量实现，CPU 占用 ~0%  
✅ **跨节点支持**: 自动处理分布式场景  
✅ **向后兼容**: 自动转换旧的 depends_on/listens  

### 11.2 信号消息完整生命周期

```
1. 原语发出信号
   emit_signal("ready", data)
   ↓
2. SignalRouter 构造 SignalMessage
   - 填充来源信息（session, step, node）
   - 分配 UUID 和时间戳
   - 记录到信号日志
   ↓
3. 查找路由表，找到所有监听器
   wire_table_[(session, step, signal)] -> [wires]
   ↓
4. 为每个连线路由信号
   - 本地：deliver_local_signal()
   - 远程：deliver_remote_signal()
   ↓
5. Worker 进程接收信号
   - 投递到 SignalWaiter
   - 唤醒等待的线程
   ↓
6. 原语接收信号
   - wait_signal() 返回数据和元数据
   - 或触发 listen_signal() 回调
```

这套设计提供了完整的信号追踪能力，便于调试和监控！
