# Worker Pool 动态分配设计方案

> 本文是设计草案，下面的负载/内存/CPU 规则不代表全部已实现。当前实现采用按需扩容、
> 节点总容量上限、每环境基线补建与空闲超额回收，配置与边界以
> [命名环境](../developer-guide/system/environments.md#worker-扩缩与亲和性) 为准。

## 设计目标

根据任务特性、系统资源和运行状态，智能确定 worker 进程数量，实现：
- 资源高效利用
- 避免过度竞争
- 满足并发需求
- 适应负载变化

## 影响因素分析

### 1. 系统资源维度

#### CPU 核心数
- **物理核心 vs 逻辑核心**
  - 逻辑核心（超线程）：2个逻辑核心共享1个物理核心的执行单元
  - Python GIL 密集型任务：物理核心数更有意义
  - 原生计算（NumPy/PyTorch）：可利用超线程
- **NUMA 拓扑**
  - 跨 socket 访问内存有延迟
  - Worker 数量应对齐 NUMA 节点边界
- **系统预留**
  - 为操作系统和 daemon 主进程预留核心
  - 建议：至少预留 1 个核心

#### 内存容量
- **Per-worker 内存需求**
  - Python 解释器基础开销：~30-50 MB
  - 模型加载（AI/ML 原语）：几百 MB 到几 GB
  - 数据缓冲区：取决于 blob 大小
- **内存压力检测**
  - 可用内存 < 1GB：限制 worker 数量
  - Swap 使用率 > 20%：减少 worker

#### I/O 资源
- **磁盘 I/O**
  - 日志写入、模型加载、数据持久化
  - 过多 worker 导致 I/O 竞争
- **网络带宽**
  - Zenoh 消息传输
  - 跨节点 blob 传输
- **设备独占**
  - 摄像头、传感器等设备只能被一个进程打开
  - 需要设备池管理，而非 worker 池

### 2. 任务特性维度

#### 并发步骤数
- **DAG 宽度**
  - 同时运行的步骤数（最大并发度）
  - 串行 DAG（宽度=1）：1 个 worker 足够
  - 并行 DAG（宽度=8）：需要 8 个 worker
- **动态变化**
  - 任务执行中，并发度会变化
  - 初期：少量步骤
  - 中期：大量并行
  - 尾期：收敛到少量步骤

#### 步骤时长分布
- **短任务 vs 长任务**
  - 短任务（<100ms）：复用 worker，减少创建开销
  - 长任务（>10s）：独占 worker，需要更多进程
- **常驻步骤**
  - `background: true` 的步骤会长期占用 worker
  - 需要为非常驻步骤预留 worker

#### CPU 绑定需求
- **独占核心**
  - `cpu_cores: [0]`：该步骤独占核心 0
  - 其他 worker 应避开该核心
- **排除核心**
  - `cpu_exclude: [0, 1]`：该步骤不能用核心 0-1
  - 需要足够的剩余核心
- **资源分组**
  - 实时任务组：核心 0-1，2 个 worker
  - 计算任务组：核心 2-7，6 个 worker
  - 后台任务组：动态分配

#### 计算类型
- **GIL 密集型**
  - 纯 Python 计算、字符串处理、JSON 解析
  - 受 GIL 限制，多 worker 收益递减
  - 优化：worker 数 ≤ 物理核心数
- **I/O 密集型**
  - 网络请求、文件读写、数据库查询
  - GIL 在 I/O 等待期间释放
  - 优化：worker 数可超过核心数（2-4 倍）
- **原生计算密集型**
  - NumPy、OpenCV、PyTorch（释放 GIL）
  - 可充分利用多核
  - 优化：worker 数 = 逻辑核心数

### 3. 运行状态维度

#### Worker 利用率
- **空闲 worker**
  - 长期空闲：减少 worker 数量
  - 间歇空闲：保持数量，复用进程
- **队列长度**
  - 任务积压 > 阈值：增加 worker
  - 队列为空：减少 worker
- **响应时间**
  - 排队等待时间 > 阈值：扩容

#### 系统负载
- **CPU 使用率**
  - 整体 CPU > 90%：可能过载，不增加 worker
  - 整体 CPU < 50%：资源空闲，可增加 worker
- **上下文切换率**
  - 过高的上下文切换：worker 过多，减少数量
  - 监控：`/proc/stat` 的 ctxt 字段

#### 错误率
- **Worker 崩溃**
  - 频繁崩溃：可能是资源不足，减少数量
  - 偶发崩溃：自动重启
- **OOM (Out of Memory)**
  - 触发 OOM killer：立即减少 worker

## 分配策略

### 策略 1：静态分析（启动时）

在 `compile_dag` 阶段分析任务特性：

```cpp
struct PoolSizeRecommendation {
    int min_workers;     // 最小需求
    int optimal_workers; // 推荐值
    int max_workers;     // 上限
    std::string reason;  // 决策依据
};

PoolSizeRecommendation analyze_task_requirements(const std::vector<CompiledStep>& steps) {
    PoolSizeRecommendation rec;
    
    // 1. 计算最大并发度（DAG 宽度）
    int max_concurrent = compute_dag_width(steps);
    
    // 2. 统计常驻步骤数
    int background_count = 0;
    for (const auto& step : steps) {
        if (step.is_background) background_count++;
    }
    
    // 3. 分析 CPU 绑定需求
    std::set<int> exclusive_cores;  // 被独占的核心
    for (const auto& step : steps) {
        if (step.cpu_cores.size() == 1) {
            exclusive_cores.insert(step.cpu_cores[0]);
        }
    }
    
    // 4. 获取系统资源
    int num_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int physical_cores = get_physical_core_count();  // 需要实现
    long total_mem_mb = sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) / (1024 * 1024);
    
    // 5. 计算推荐值
    rec.min_workers = std::max(1, background_count + 1);  // 常驻步骤 + 1个机动
    rec.optimal_workers = std::min({
        max_concurrent + 2,                    // 最大并发 + 2个buffer
        num_cpus - 1,                          // 预留1核给系统
        (int)(total_mem_mb / 200)              // 每worker预估200MB
    });
    rec.max_workers = num_cpus;
    
    // 6. 调整：考虑独占核心
    rec.optimal_workers = std::min(rec.optimal_workers, num_cpus - (int)exclusive_cores.size());
    
    rec.reason = fmt::format(
        "max_concurrent={}, background={}, exclusive_cores={}, cpus={}, mem={}MB",
        max_concurrent, background_count, exclusive_cores.size(), num_cpus, total_mem_mb);
    
    return rec;
}
```

### 策略 2：动态调整（运行时）

监控运行状态，动态增减 worker：

```cpp
class WorkerPoolAutoScaler {
public:
    void update_metrics(const PoolMetrics& metrics) {
        // 每秒采样一次
        if (now() - last_check_ < 1s) return;
        
        int current_size = pool_.worker_count();
        int target_size = current_size;
        
        // 规则1：任务积压 -> 扩容
        if (metrics.queue_length > current_size * 2 && metrics.queue_wait_ms > 100) {
            target_size = std::min(current_size + 1, max_workers_);
            spdlog::info("Queue backlog detected, scaling up to {}", target_size);
        }
        
        // 规则2：长期空闲 -> 缩容
        if (metrics.idle_worker_count > 2 && metrics.avg_idle_time_s > 60) {
            target_size = std::max(current_size - 1, min_workers_);
            spdlog::info("Workers idle for 60s, scaling down to {}", target_size);
        }
        
        // 规则3：CPU 过载 -> 不扩容
        if (metrics.system_cpu_usage > 0.95) {
            target_size = std::min(target_size, current_size);
            spdlog::warn("System CPU overloaded, pausing scale-up");
        }
        
        // 规则4：内存压力 -> 缩容
        if (metrics.available_mem_mb < 500 || metrics.swap_usage > 0.2) {
            target_size = std::max(current_size - 1, min_workers_);
            spdlog::warn("Memory pressure detected, scaling down to {}", target_size);
        }
        
        // 规则5：渐进式调整（避免震荡）
        if (target_size != current_size) {
            int delta = target_size - current_size;
            delta = std::clamp(delta, -1, 1);  // 每次最多变化1个
            pool_.resize(current_size + delta);
        }
        
        last_check_ = now();
    }
    
private:
    int min_workers_ = 1;
    int max_workers_ = 16;
    TimePoint last_check_;
};
```

### 策略 3：分组池（按任务类型）

不同类型的任务使用不同的 worker 池：

```cpp
class SegmentedWorkerPool {
public:
    void init(const TaskAnalysis& analysis) {
        // 实时任务池：绑定到核心 0-1
        realtime_pool_.init(2, {0, 1});
        
        // 计算任务池：绑定到核心 2-7
        compute_pool_.init(6, {2, 3, 4, 5, 6, 7});
        
        // 通用任务池：不限制
        general_pool_.init(4, {});
    }
    
    PythonWorkerProcess* acquire_worker(const PythonTaskRequest& req) {
        // 根据 CPU 绑定需求路由到对应池
        if (req.cpu_cores == std::vector<int>{0, 1}) {
            return realtime_pool_.acquire();
        } else if (req.cpu_cores.size() > 4) {
            return compute_pool_.acquire();
        } else {
            return general_pool_.acquire();
        }
    }
    
private:
    WorkerSubPool realtime_pool_;
    WorkerSubPool compute_pool_;
    WorkerSubPool general_pool_;
};
```

## 实现方案

### 阶段 1：可配置的静态大小

**目标**：从配置文件读取 worker 数量，支持环境变量覆盖

**修改点**：
1. `DaemonConfig` 添加 `worker_pool_size` 字段
2. `daemon_main.cpp` 从配置读取
3. 支持 `R2R_WORKER_COUNT` 环境变量

**默认值**：
```
worker_pool_size = min(CPU核心数 - 1, 8)
```

### 阶段 2：基于任务的静态分析

**目标**：根据 DAG 特性计算推荐值

**修改点**：
1. `compile_dag` 返回 `PoolSizeRecommendation`
2. `dispatch_task` 时动态调整池大小
3. 添加 `PythonProcessPool::resize()` 方法

**决策依据**：
- 最大并发步骤数
- 常驻步骤数
- CPU 绑定需求
- 系统资源约束

### 阶段 3：运行时动态调整

**目标**：根据负载自动扩缩容

**修改点**：
1. 添加 `WorkerPoolAutoScaler` 类
2. 监控队列长度、worker 利用率、系统负载
3. 每秒评估一次，渐进式调整

**限制**：
- 最小值：max(1, 常驻步骤数)
- 最大值：CPU 核心数
- 变化速率：每次 ±1

### 阶段 4：分组池（可选）

**目标**：不同任务类型使用专属 worker 池

**适用场景**：
- 实时 + 非实时任务混合
- CPU 密集 + I/O 密集混合
- 需要严格资源隔离

**权衡**：
- 优点：更好的资源隔离和 QoS
- 缺点：实现复杂度高，可能降低资源利用率

## 推荐实施路径

### 立即实现（阶段 1）
- 从配置文件读取 `worker_pool_size`
- 支持环境变量 `R2R_WORKER_COUNT`
- 默认值：`min(nproc - 1, 8)`

### 短期实现（阶段 2）
- `compile_dag` 分析任务并推荐 worker 数量
- 日志输出决策依据
- 允许用户手动覆盖

### 中期实现（阶段 3）
- 添加运行时监控
- 实现自动扩缩容
- 提供 `/pool/status` API 查看状态

### 长期考虑（阶段 4）
- 评估分组池的必要性
- 根据实际场景决定是否实现

## 配置示例

### 静态配置
```yaml
# r2r.yaml
extensions:
  python_primitive_dir: "./primitives"
  worker_pool_size: auto  # auto | <number>
  worker_pool_min: 1
  worker_pool_max: 16
```

### 任务级提示
```yaml
# task.yaml
hints:
  expected_concurrency: 8  # 提示最大并发度
  
steps:
  - step_id: "step1"
    action: "Heavy.Compute"
    hints:
      worker_type: "compute"  # 提示使用计算池
```

## 监控指标

### 关键指标
- `worker.count.current`: 当前 worker 数量
- `worker.count.idle`: 空闲 worker 数量
- `worker.utilization`: worker 利用率（0-1）
- `queue.length`: 等待队列长度
- `queue.wait_time_ms`: 平均等待时间
- `system.cpu_usage`: 系统 CPU 使用率
- `system.mem_available_mb`: 可用内存

### 日志示例
```
[PoolScaler] Analysis: max_concurrent=8, background=2, cpus=12, mem=16384MB
[PoolScaler] Recommendation: optimal=10 (reason: max_concurrent + buffer)
[PoolScaler] Scaling up: 4 -> 5 (queue backlog detected)
[PoolScaler] Scaling down: 5 -> 4 (workers idle for 60s)
```

## 参考资料

- [Gunicorn Worker Processes](https://docs.gunicorn.org/en/stable/design.html#how-many-workers)
- [Kubernetes HPA](https://kubernetes.io/docs/tasks/run-application/horizontal-pod-autoscale/)
- [Python GIL and Multiprocessing](https://docs.python.org/3/library/multiprocessing.html)
- [NUMA-aware Scheduling](https://www.kernel.org/doc/html/latest/vm/numa.html)
