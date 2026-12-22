# CPU 亲和性（CPU Affinity）使用指南

## 功能概述

R2R 支持在步骤级别指定 CPU 核心绑定，允许将特定任务固定到指定的 CPU 核心上运行，适用于：

- **实时性要求**：视频采集、传感器读取等需要低延迟的任务
- **性能隔离**：防止计算密集型任务干扰其他任务
- **NUMA 优化**：将访问同一内存节点的任务绑定到同一 socket
- **资源独占**：为关键任务预留专属核心

## 配置方式

在任务配置的步骤中添加 `cpu_cores` 或 `cpu_exclude` 字段：

```yaml
steps:
  - step_id: "realtime_capture"
    action: "R2R.Video.CameraCapture"
    params:
      camera_id: 0
    cpu_cores: [0, 1]  # 绑定到核心 0 和 1

  - step_id: "heavy_inference"
    action: "R2R.ML.Inference"
    params:
      model: "yolo"
    cpu_cores: [4, 5, 6, 7]  # 绑定到核心 4-7

  - step_id: "background_task"
    action: "R2R.Utils.Logger"
    params:
      level: "info"
    cpu_exclude: [0, 1]  # 不能在核心 0 和 1 上运行（避免干扰实时任务）

  - step_id: "unrestricted_task"
    action: "R2R.Utils.Monitor"
    # 不指定任何限制，由操作系统自由调度
```

## 配置说明

### cpu_cores 字段

- **类型**：整数数组
- **含义**：允许该步骤运行的 CPU 核心编号列表
- **默认**：空数组（不限制，由操作系统调度）
- **核心编号**：从 0 开始，对应 `lscpu` 或 `/proc/cpuinfo` 中的逻辑核心编号

### 示例配置

#### 1. 单核绑定（独占模式）

```yaml
steps:
  - step_id: "critical_task"
    action: "R2R.Sensor.IMU"
    cpu_cores: [0]  # 仅在核心 0 上运行
```

#### 2. 多核绑定（允许迁移）

```yaml
steps:
  - step_id: "parallel_task"
    action: "R2R.Compute.MatrixOp"
    cpu_cores: [2, 3, 4, 5]  # 可在核心 2-5 之间迁移
```

#### 3. NUMA 感知配置

对于双路 NUMA 系统（每个 socket 8 核心）：

```yaml
steps:
  # Socket 0 任务
  - step_id: "socket0_task"
    action: "R2R.Memory.ProcessA"
    cpu_cores: [0, 1, 2, 3, 4, 5, 6, 7]

  # Socket 1 任务
  - step_id: "socket1_task"
    action: "R2R.Memory.ProcessB"
    cpu_cores: [8, 9, 10, 11, 12, 13, 14, 15]
```

#### 4. 混合优先级配置

```yaml
steps:
  # 实时任务：独占核心
  - step_id: "realtime"
    action: "R2R.Control.PID"
    cpu_cores: [0]

  # 高优先级：专属核心组
  - step_id: "high_priority"
    action: "R2R.Vision.Detection"
    cpu_cores: [1, 2, 3]

  # 普通任务：共享剩余核心
  - step_id: "normal_task"
    action: "R2R.Data.Logging"
    cpu_cores: [4, 5, 6, 7]

  # 后台任务：不限制
  - step_id: "background"
    action: "R2R.Utils.Monitor"
    # 无 cpu_cores 字段
```

## 实现机制

### 工作流程

1. **配置解析**：TaskScheduler 从步骤配置中读取 `cpu_cores`
2. **传递**：通过 `ExecutionContext` → `PythonTaskRequest` 传递到 worker 进程
3. **绑核**：Worker 进程在执行原语前调用 `sched_setaffinity(2)` 设置 CPU 亲和性
4. **恢复**：步骤执行完成后，worker 返回进程池，下一个步骤可重新设置亲和性

### 关键特性

- **步骤级生命周期**：CPU 绑定仅在步骤执行期间有效
- **Worker 复用**：同一 worker 进程可为不同步骤设置不同的 CPU 亲和性
- **跨平台兼容**：
  - Linux：使用 `sched_setaffinity(2)`
  - 其他平台：忽略配置并记录警告日志

## 验证与监控

### 查看 CPU 绑定状态

执行期间查看 worker 进程的 CPU 亲和性：

```bash
# 找到 worker 进程 PID
ps aux | grep python.*worker

# 查看 CPU 亲和性
taskset -cp <PID>
```

### 日志输出

成功绑核时会输出日志：

```
[Worker 0] 已绑定到 CPU 核心: [0,1]
```

绑核失败时会输出警告：

```
[Worker 0] CPU 绑核失败: Operation not permitted
[Worker 0] 忽略无效核心编号: 99
```

### 性能监控

使用工具监控 CPU 使用情况：

```bash
# 实时监控各核心负载
htop

# 查看进程在哪个核心运行
top -H -p <PID>

# 统计 CPU 亲和性效果
perf stat -e cpu-migrations -p <PID>
```

## 注意事项

### 1. 权限要求

某些系统可能需要 `CAP_SYS_NICE` 能力或 root 权限来设置 CPU 亲和性。

如果遇到权限错误，可以：

```bash
# 方法 1：使用 sudo 启动 daemon
sudo ./r2r daemon start

# 方法 2：赋予可执行文件能力
sudo setcap cap_sys_nice+ep ./r2r
```

### 2. 核心编号范围

- 必须在 `[0, CPU_SETSIZE)` 范围内（通常是 0-1023）
- 超出系统实际核心数的编号会被忽略并记录警告
- 查看系统核心数：`nproc` 或 `lscpu`

### 3. 与其他任务的冲突

- 多个步骤可以绑定到相同的核心（操作系统会时间分片）
- 绑定到所有核心等同于不限制
- 避免将所有任务都绑定到少数核心，可能导致负载不均

### 4. 原语实例复用

如果同一原语被多个步骤使用，且绑定到不同核心：

- Worker 会在每个步骤执行前重新设置 CPU 亲和性
- 原语实例状态需要考虑跨核心迁移的影响（见下文）

### 5. 状态管理

原语实现中需要注意：

```python
class CameraCapture(PrimitiveBase):
    def __init__(self):
        # 不要在 __init__ 中绑定硬件资源
        self.cameras = {}
    
    def execute(self, params):
        # 在 execute 中根据参数管理资源
        camera_id = params["camera_id"]
        if camera_id not in self.cameras:
            self.cameras[camera_id] = open_camera(camera_id)
        return self.cameras[camera_id].capture()
```

## 典型应用场景

### 场景 1：实时视觉处理

```yaml
steps:
  - step_id: "capture"
    action: "R2R.Video.Capture"
    cpu_cores: [0]  # 独占核心，保证采集实时性
    background: true

  - step_id: "detect"
    action: "R2R.Vision.YOLO"
    cpu_cores: [1, 2, 3, 4]  # 计算密集，使用多核
    depends_on: [capture.START]

  - step_id: "track"
    action: "R2R.Vision.KalmanFilter"
    cpu_cores: [5]  # 轻量级，单核足够
    depends_on: [detect]
```

### 场景 2：多传感器融合

```yaml
steps:
  # 高频传感器：独占核心
  - step_id: "imu"
    action: "R2R.Sensor.IMU"
    cpu_cores: [0]
    background: true

  # 中频传感器：共享核心组
  - step_id: "lidar"
    action: "R2R.Sensor.Lidar"
    cpu_cores: [1, 2]
    background: true

  # 融合算法：使用剩余核心
  - step_id: "fusion"
    action: "R2R.Fusion.EKF"
    cpu_cores: [3, 4, 5, 6, 7]
    depends_on: [imu.START, lidar.START]
```

### 场景 3：批处理隔离

```yaml
steps:
  # 在线任务：优先核心
  - step_id: "online_inference"
    action: "R2R.ML.Serve"
    cpu_cores: [0, 1, 2, 3]
    background: true

  # 离线任务：后台核心
  - step_id: "batch_training"
    action: "R2R.ML.Train"
    cpu_cores: [4, 5, 6, 7]
```

## 性能调优建议

1. **实时任务优先**：将延迟敏感的任务绑定到独立核心
2. **避免超订**：不要让过多任务竞争同一核心
3. **NUMA 感知**：将访问同一内存区域的任务放在同一 socket
4. **保留系统核心**：为操作系统和其他服务保留至少一个核心
5. **监控迁移开销**：使用 `perf stat -e cpu-migrations` 检查核心迁移次数

## 故障排查

### 问题 1：绑核不生效

**症状**：步骤仍然在所有核心上运行

**排查**：
```bash
# 查看日志
grep "CPU 绑核" <log_file>

# 检查权限
getcap ./r2r

# 验证配置
cat <task_yaml> | grep cpu_cores
```

### 问题 2：性能下降

**症状**：绑核后性能反而下降

**可能原因**：
- 核心数不足，任务竞争严重
- 绑定到同一物理核心的超线程
- NUMA 跨 socket 访问开销

**解决**：
```bash
# 查看 CPU 拓扑
lscpu --extended

# 查看 NUMA 拓扑
numactl --hardware

# 调整绑核策略，避免超线程冲突
```

### 问题 3：权限错误

**症状**：日志显示 "Operation not permitted"

**解决**：
```bash
# 检查当前权限
id

# 临时解决
sudo ./r2r daemon start

# 永久解决
sudo setcap cap_sys_nice+ep ./r2r
```

## 参考资料

- Linux `sched_setaffinity(2)` 手册页
- NUMA 架构介绍：`man 7 numa`
- CPU 亲和性工具：`taskset(1)`
- 性能分析：`perf-stat(1)`
