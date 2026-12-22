# 原语生命周期管理与资源持久化设计

**日期**: 2026-09-06  
**需求**: 添加 init 接口，支持模型加载等耗时操作，管理原语生命周期和资源持久化

---

## 📋 需求分析

### 核心问题
1. **冷启动延迟**：每次执行原语都重新加载模型，耗时长（如 VLA 模型可能需要几秒甚至几十秒）
2. **资源浪费**：重复加载相同的模型，占用大量内存和 GPU
3. **生命周期管理**：需要明确的初始化、执行、清理阶段
4. **资源持久化**：多次调用同一原语时，应复用已加载的资源

### 典型场景

**场景 1: VLA 推理原语**
```python
@r2r.primitive(name="R2R.VLA.Inference")
class VLAInference:
    def init(self):
        # 加载模型（耗时 5-10 秒）
        self.model = load_vla_model("openvla-7b")
        self.tokenizer = load_tokenizer()
        
    def execute(self, params):
        # 快速推理（几百毫秒）
        return self.model.infer(params["image"])
        
    def cleanup(self):
        # 释放资源
        del self.model
        torch.cuda.empty_cache()
```

**场景 2: 传感器原语**
```python
@r2r.primitive(name="R2R.Sensors.Camera")
class CameraStream:
    def init(self):
        # 打开摄像头设备
        self.camera = cv2.VideoCapture(0)
        
    def execute(self, params):
        # 读取一帧
        ret, frame = self.camera.read()
        return frame
        
    def cleanup(self):
        # 关闭摄像头
        self.camera.release()
```

---

## 🏗️ 设计方案

### 1. 原语生命周期接口

```python
class R2RPrimitiveBase:
    """原语基类，定义完整生命周期"""
    
    def init(self, config: dict) -> dict:
        """
        初始化阶段：加载模型、打开设备等耗时操作
        
        Args:
            config: 初始化配置（可选，从任务配置传入）
            
        Returns:
            {"success": bool, "message": str, "metadata": dict}
            
        注意：
        - 只在原语首次使用或资源失效时调用
        - 可以抛出异常，系统会捕获并标记初始化失败
        - 支持异步初始化（返回 Future）
        """
        return {"success": True, "message": "OK"}
    
    def execute(self, params: dict) -> dict:
        """
        执行阶段：使用已加载的资源完成任务
        
        Args:
            params: 执行参数
            
        Returns:
            {"success": bool, "data": any, "message": str}
        """
        raise NotImplementedError()
    
    def cleanup(self):
        """
        清理阶段：释放资源
        
        调用时机：
        - Worker 进程退出时
        - 显式调用卸载原语时
        - 内存压力触发资源回收时
        """
        pass
    
    def health_check(self) -> bool:
        """
        健康检查：验证资源是否仍然有效
        
        Returns:
            True: 资源正常，可以继续使用
            False: 资源失效，需要重新初始化
            
        用途：
        - GPU 显存溢出后模型失效
        - 设备连接断开
        - 长时间未使用导致资源被系统回收
        """
        return True
```

### 2. 持久化实例管理

#### Worker 端实例池

```python
# r2r_worker_stream.py

class PrimitiveInstancePool:
    """原语实例池，管理已初始化的原语实例"""
    
    def __init__(self):
        # primitive_id -> PrimitiveInstance
        self._instances: Dict[str, 'PrimitiveInstance'] = {}
        self._lock = threading.Lock()
        
    def get_or_create(self, primitive_id: str, init_config: dict = None):
        """获取或创建原语实例"""
        with self._lock:
            if primitive_id in self._instances:
                instance = self._instances[primitive_id]
                
                # 健康检查
                if not instance.health_check():
                    logger.warning(f"Instance {primitive_id} failed health check, reinitializing")
                    instance.cleanup()
                    del self._instances[primitive_id]
                else:
                    logger.debug(f"Reusing instance {primitive_id}")
                    return instance
            
            # 创建新实例
            logger.info(f"Creating new instance for {primitive_id}")
            instance = self._create_instance(primitive_id, init_config)
            self._instances[primitive_id] = instance
            return instance
    
    def _create_instance(self, primitive_id: str, init_config: dict):
        """创建并初始化原语实例"""
        module_name = primitive_id.replace('.', '_')
        mod = importlib.import_module(module_name)
        cls = mod.UserPrimitive
        
        instance = PrimitiveInstance(primitive_id, cls)
        instance.init(init_config)
        return instance
    
    def cleanup_all(self):
        """清理所有实例"""
        with self._lock:
            for instance in self._instances.values():
                try:
                    instance.cleanup()
                except Exception as e:
                    logger.error(f"Failed to cleanup {instance.primitive_id}: {e}")
            self._instances.clear()
    
    def remove(self, primitive_id: str):
        """移除指定实例"""
        with self._lock:
            if primitive_id in self._instances:
                self._instances[primitive_id].cleanup()
                del self._instances[primitive_id]


class PrimitiveInstance:
    """原语实例包装器"""
    
    def __init__(self, primitive_id: str, primitive_class):
        self.primitive_id = primitive_id
        self.primitive_class = primitive_class
        self.instance = None
        self.initialized = False
        self.init_time = None
        self.last_used = None
        self.use_count = 0
    
    def init(self, config: dict = None):
        """初始化原语实例"""
        start = time.time()
        
        try:
            self.instance = self.primitive_class()
            
            # 调用 init 方法（如果存在）
            if hasattr(self.instance, 'init'):
                result = self.instance.init(config or {})
                if isinstance(result, dict) and not result.get('success', True):
                    raise RuntimeError(f"Init failed: {result.get('message', 'Unknown error')}")
            
            self.initialized = True
            self.init_time = time.time()
            elapsed = self.init_time - start
            
            logger.info(f"Initialized {self.primitive_id} in {elapsed:.2f}s")
            
        except Exception as e:
            logger.error(f"Failed to initialize {self.primitive_id}: {e}")
            raise
    
    def execute(self, params: dict) -> dict:
        """执行原语"""
        if not self.initialized:
            raise RuntimeError(f"Primitive {self.primitive_id} not initialized")
        
        self.last_used = time.time()
        self.use_count += 1
        
        return self.instance.execute(params)
    
    def health_check(self) -> bool:
        """健康检查"""
        if not self.initialized:
            return False
        
        try:
            if hasattr(self.instance, 'health_check'):
                return self.instance.health_check()
            return True
        except Exception as e:
            logger.warning(f"Health check failed for {self.primitive_id}: {e}")
            return False
    
    def cleanup(self):
        """清理资源"""
        if self.instance and hasattr(self.instance, 'cleanup'):
            try:
                self.instance.cleanup()
            except Exception as e:
                logger.error(f"Cleanup failed for {self.primitive_id}: {e}")
        
        self.instance = None
        self.initialized = False
```

### 3. 任务配置中的初始化参数

```yaml
tasks:
  - id: "vla_inference_task"
    name: "VLA 推理任务"
    type: "graph"
    
    steps:
      - step_id: "vla_inference"
        action: "R2R.VLA.Inference"
        
        # 初始化配置（首次执行时传给 init()）
        init_config:
          model_path: "/models/openvla-7b"
          device: "cuda:0"
          batch_size: 1
        
        # 执行参数（每次执行时传给 execute()）
        params:
          image_topic: "camera/rgb"
          instruction: "pick up the cup"
        
        # 生命周期策略
        lifecycle:
          # 持久化策略
          persistence: "session"  # session | task | step | none
          
          # 空闲超时（秒），超时后自动清理
          idle_timeout: 300
          
          # 是否允许跨任务复用
          reusable: true
```

### 4. C++ 端支持

#### IPrimitive 接口扩展

```cpp
// r2r/r2r_core/include/r2r/core/primitives.hpp

class IPrimitive {
public:
    virtual ~IPrimitive() = default;
    
    // 原语标识
    virtual std::string name() const = 0;
    
    // 原语规格
    virtual PrimitiveSpec spec() const = 0;
    
    // ========== 生命周期接口 ==========
    
    /**
     * @brief 初始化原语（可选实现）
     * 
     * @param config 初始化配置
     * @return 初始化结果
     * 
     * 注意：
     * - 只在原语首次使用时调用
     * - 可以加载模型、打开设备等耗时操作
     * - 抛出异常表示初始化失败
     */
    virtual PrimitiveResult init(const nlohmann::json& config) {
        return PrimitiveResult::success("Default init (no-op)");
    }
    
    /**
     * @brief 执行原语
     * 
     * @param ctx 执行上下文
     * @return 执行结果
     */
    virtual PrimitiveResult execute(PrimitiveContext& ctx) = 0;
    
    /**
     * @brief 清理资源（可选实现）
     * 
     * 调用时机：
     * - 原语被显式卸载
     * - Worker 进程退出
     * - 内存压力触发回收
     */
    virtual void cleanup() {}
    
    /**
     * @brief 健康检查（可选实现）
     * 
     * @return true 资源正常，false 需要重新初始化
     */
    virtual bool health_check() const { return true; }
};
```

#### C++ 端实例池

```cpp
// r2r/r2r_core/include/r2r/core/primitive_instance_pool.hpp

namespace r2r::core {

/**
 * @brief 原语实例管理器
 * 
 * 管理已初始化的原语实例，支持：
 * - 实例复用
 * - 健康检查
 * - 自动清理
 * - 生命周期管理
 */
class PrimitiveInstancePool {
public:
    struct InstanceInfo {
        std::shared_ptr<IPrimitive> instance;
        bool initialized = false;
        std::chrono::steady_clock::time_point init_time;
        std::chrono::steady_clock::time_point last_used;
        size_t use_count = 0;
        nlohmann::json init_config;
    };
    
    /**
     * @brief 获取或创建原语实例
     * 
     * @param primitive_id 原语标识
     * @param init_config 初始化配置（首次创建时使用）
     * @return 原语实例
     * 
     * 流程：
     * 1. 查找已有实例
     * 2. 如果存在，执行健康检查
     * 3. 如果健康检查失败，重新初始化
     * 4. 如果不存在，创建并初始化新实例
     */
    std::shared_ptr<IPrimitive> get_or_create(
        const std::string& primitive_id,
        const nlohmann::json& init_config = {});
    
    /**
     * @brief 移除指定实例
     */
    void remove(const std::string& primitive_id);
    
    /**
     * @brief 清理所有实例
     */
    void cleanup_all();
    
    /**
     * @brief 清理空闲实例
     * 
     * @param idle_timeout 空闲超时时间（秒）
     * @return 清理的实例数
     */
    size_t cleanup_idle(std::chrono::seconds idle_timeout);
    
    /**
     * @brief 获取实例统计信息
     */
    nlohmann::json get_stats() const;

private:
    std::mutex mutex_;
    std::unordered_map<std::string, InstanceInfo> instances_;
    PrimitiveRegistry& registry_;
};

} // namespace r2r::core
```

---

## 🔄 执行流程

### Worker 执行流程（Python）

```python
# Worker 主循环
instance_pool = PrimitiveInstancePool()

while True:
    # 接收任务请求
    request = receive_request()
    
    primitive_id = request['primitive_id']
    params = request['params']
    init_config = request.get('init_config', None)
    
    try:
        # 1. 获取或创建实例（自动处理初始化）
        instance = instance_pool.get_or_create(primitive_id, init_config)
        
        # 2. 执行原语
        result = instance.execute(params)
        
        # 3. 返回结果
        send_result({"success": True, "data": result})
        
    except Exception as e:
        send_result({"success": False, "message": str(e)})

# Worker 退出时清理
instance_pool.cleanup_all()
```

### TaskScheduler 执行流程（C++）

```cpp
// 编译任务时提取 init_config
for (auto& step : plan["steps"]) {
    CompiledStep compiled_step;
    compiled_step.step_id = step["step_id"];
    compiled_step.action = step["action"];
    compiled_step.params = step["params"];
    
    // 提取初始化配置
    if (step.contains("init_config")) {
        compiled_step.init_config = step["init_config"];
    }
    
    // 提取生命周期策略
    if (step.contains("lifecycle")) {
        compiled_step.lifecycle = step["lifecycle"];
    }
}

// 执行任务时传递 init_config
PythonTaskRequest req;
req.primitive_id = step.action;
req.params_json = step.params.dump();
req.init_config = step.init_config;  // 新增字段

auto result = python_pool_->execute(req);
```

---

## 📊 持久化策略

### 1. Session 级持久化（推荐）

```yaml
lifecycle:
  persistence: "session"  # 会话级持久化
  idle_timeout: 300       # 5分钟空闲后清理
```

**特点**：
- 同一会话的多个任务共享实例
- 会话结束时自动清理
- 适合：VLA 推理、传感器流等

### 2. Task 级持久化

```yaml
lifecycle:
  persistence: "task"  # 任务级持久化
```

**特点**：
- 任务内部复用实例
- 任务完成后清理
- 适合：单次任务需要多次调用同一原语

### 3. Step 级（无持久化）

```yaml
lifecycle:
  persistence: "step"  # 步骤级，不持久化
```

**特点**：
- 每次执行都重新初始化
- 执行完立即清理
- 适合：轻量级原语、无状态原语

### 4. 全局持久化

```yaml
lifecycle:
  persistence: "global"  # 全局持久化
  idle_timeout: 3600     # 1小时空闲后清理
```

**特点**：
- 跨会话、跨任务复用
- 手动清理或空闲超时清理
- 适合：常驻服务、共享模型

---

## 🎯 实现优先级

### Phase 1: 基础支持（必需）
- [ ] Python 端实例池实现
- [ ] `init()` / `cleanup()` / `health_check()` 接口
- [ ] Worker 执行流程集成
- [ ] Session 级持久化

### Phase 2: 高级功能
- [ ] C++ 端实例池
- [ ] 多种持久化策略
- [ ] 空闲超时清理
- [ ] 实例统计和监控

### Phase 3: 优化
- [ ] 预热机制（提前加载常用原语）
- [ ] 资源池容量限制和 LRU 淘汰
- [ ] 异步初始化
- [ ] 分布式实例共享

---

## 📝 示例原语

### VLA 推理原语

```python
import torch
from transformers import AutoModel, AutoTokenizer
import r2r

@r2r.primitive(
    name="R2R.VLA.Inference",
    cost=0.5,
    spec={
        "summary": "VLA 视觉-语言-动作推理",
        "args": [
            {"name": "image_topic", "type": "string"},
            {"name": "instruction", "type": "string"}
        ],
        "inputs": [
            {"name": "image", "type": "image"}
        ],
        "outputs": [
            {"name": "action", "type": "array"}
        ]
    }
)
class VLAInference(R2RPrimitiveBase):
    
    def init(self, config):
        """初始化：加载模型"""
        model_path = config.get('model_path', 'openvla/openvla-7b')
        device = config.get('device', 'cuda:0')
        
        self.logger.info(f"Loading VLA model: {model_path}")
        
        self.model = AutoModel.from_pretrained(model_path).to(device)
        self.tokenizer = AutoTokenizer.from_pretrained(model_path)
        self.device = device
        
        self.logger.info("VLA model loaded successfully")
        
        return {"success": True, "message": "Model loaded"}
    
    def execute(self, params):
        """执行：推理"""
        image = self.get_input("image")
        instruction = params['instruction']
        
        # 推理
        with torch.no_grad():
            action = self.model.predict_action(
                image, 
                instruction,
                tokenizer=self.tokenizer
            )
        
        return {
            "success": True,
            "data": {"action": action.tolist()}
        }
    
    def cleanup(self):
        """清理：释放模型"""
        self.logger.info("Cleaning up VLA model")
        del self.model
        del self.tokenizer
        torch.cuda.empty_cache()
    
    def health_check(self):
        """健康检查：验证模型是否仍在显存中"""
        try:
            return self.model is not None and next(self.model.parameters()).is_cuda
        except:
            return False
```

---

## 🔍 未来优化方向

1. **预热机制**：任务开始前提前加载常用原语
2. **资源池容量**：限制实例数量，LRU 淘汰
3. **跨进程共享**：多个 Worker 共享同一个模型实例
4. **懒加载**：首次调用时才初始化
5. **版本管理**：支持同一原语的多个版本共存

---

**设计完成时间**: 2026-09-06  
**状态**: 待实现
