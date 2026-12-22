# 同一套原语的普通调用与 VLA 服务调用

本例使用三个 Python 原语完成“读取三路相机与关节 → VLA 推理 → 写入关节”的闭环。`tasks.yaml` 中的 `vla_once` 执行一轮，`vla_services` 保持三个服务实例并执行两轮。两种模式直接使用同一组原语文件、同一套数据契约。

| 原语 | 输入 | 输出 | 实例保留的资源 |
| --- | --- | --- | --- |
| `R2R.Example.Observation` | 本轮指令 | `front_image`、`left_wrist_image`、`right_wrist_image`、`joints` 等通道 | 三路相机与关节读取适配器 |
| `R2R.Example.VLA` | 三路图像、关节状态和指令通道 | 关节控制 `command` | VLA 模型及权重 |
| `R2R.Example.JointWrite` | command | 关节反馈和停止凭证 | 关节控制器连接 |

采集侧把 front、left_wrist、right_wrist 三路帧和关节状态组装成完整快照，调用方整体传递它。任务无须了解模型输入内部的每个字段：

```yaml
services:
  sensors:
    primitive: R2R.Example.Observation
    params: {data_dir: /tmp/r2r-vla-demo}
  policy:
    primitive: R2R.Example.VLA
    params: {data_dir: /tmp/r2r-vla-demo, weights: mock-grasp-v1}
  arm:
    primitive: R2R.Example.JointWrite
    params: {data_dir: /tmp/r2r-vla-demo}
steps:
  - step_id: capture
    service: sensors
    request: {instruction: 抓取红色杯子}
  - step_id: infer
    service: policy
    request: {from: steps.capture.result}
    request_timeout_ms: 5000
  - step_id: move
    service: arm
    devices: [robot01.arm]
    request: {from: steps.infer.result.command}
    request_timeout_ms: 5000
```

`from` 显式标记数据绑定，会自动建立前序成功依赖；旧任务仍可使用 `$ref`。采集原语在 `result_channels` 中声明同步结果通道，返回字典的顶层键就是通道名，因此可直接绑定 `steps.capture.result.front_image`。这与 `outputs` 声明的 Stream/RPC 流端口相互独立。示例把三路帧与关节状态分别作为通道输出，服务调用也可以用 `request: {from: steps.capture.result}` 将整份结果传递给 VLA。

## 请求契约与连续策略

三个请求原语均声明 `request_schema` 与 `result_channels`，并将本轮图像、状态、指令和目标关节值放在请求中。`args` 仅保留数据目录、模型权重和时效设置等初始化选项，因此普通步骤的 `params` 与服务步骤的 `request` 都依据同一业务契约验证。整体传递观测时，schema 同时接受采集结果中的 `sampler` 信息。

本例展示按轮次传递观测与命令。需要一次请求内连续推理、分块回放与 Stream 输出时，继续阅读[有界连续策略](../stream_policy/README.md)，其中包含请求总预算、发布前等待、消息身份和故障边界测试。

## 原语实现

三个原语都显式保留基础 `execute()`，并实现可选的单请求 `serve(request, context)`。普通模式由 `execute_once()` 管理本次资源生命周期，调用一次同一份 `serve` 处理逻辑；服务模式由框架调用 `setup()` 一次，在同一 Worker 内串行调用多次 `serve()`，最后 `teardown()`。

```python
class VLA(R2RPrimitiveBase):
    def setup(self):
        self.model = load_weights(self.params["weights"])

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        if context.cancelled():
            return context.result(success=False, message="Cancelled")
        return self.model.infer(request)

    def teardown(self):
        close_model_if_loaded(self.model)
```

这段生命周期代码为接口示意，具体 mock 实现位于 `primitives/`。装饰器检查是否实际覆盖 `serve`，自动声明 `supports_service: true` 和 `operation_protocol: r2r.operation.v1`，不在发现阶段创建模型。`teardown()` 也会在部分初始化失败时调用。旧 `execute` 的资源管理方式保持兼容，只有委托 `execute_once()` 时框架才管理普通调用的 setup/teardown。

普通调用中 `params` 同时携带加载选项与本次业务输入；服务模式中加载选项位于 `services.<id>.params`，业务输入来自调用 step 的 `request`，请求不会覆盖实例加载配置。两种模式的实现和输出契约相同，资源的存活时间不同。

## 时序与异常

每份 observation 使用独立 `sample_id`，其三路图像与关节读数均带该编号和单调时钟采集时间。VLA 检查编号、三个相机的完整性、帧摘要、输入新鲜度和时间偏差；关节写入再次检查指令新鲜度，防止推理或排队延迟后执行旧命令。默认最大数据年龄为 5000 ms，最大采样偏差为 100 ms。

采样编号用于关联物理数据，不替代执行身份。服务传输仍使用 session/service/instance/request/operation ID；重复阶段会生成不同轮次的调用 ID，服务实例保持不变。每个服务最多等待 64 个请求，串行执行；`request_timeout_ms` 覆盖就绪等待、排队和处理时间。超时/取消向服务发送协作取消，未知结果不自动重放，迟到结果不推进已失败的业务流程。显式业务拒绝返回 `context.result(..., success=False)`；未处理异常使服务进入故障路径。

关节写入 step 必须声明 `devices: [robot01.arm]`。只有控制器确认动作结束后才能返回关联本次授权的停止凭证。这里的 mock 写入本地关节文件并立即确认停止；实际机器人适配器需要校验 fencing 授权并等待硬件反馈。推理只输出计划，所以不申请机械臂的独占授权。

## 运行与验证

将 `primitives/` 加入项目的 Python 原语目录，在节点 Manifest 注册上述三个原语，并把 `tasks.yaml` 加入任务配置。加载工程并启动 Daemon 后执行 `r2r run vla_once` 或 `r2r run vla_services`。三个服务各占一个原有 Worker，建议为该示例配置 `worker_pool_min: 4`、`worker_pool_max: 4`，给额外的有限工作保留容量。

默认数据目录为 `/tmp/r2r-vla-demo`，通过 Task `input.data_dir` 调整。mock 会生成真实的 2×2 PGM 文件、`joints.json` 和 `commands.jsonl`。图像文件按 sample_id 保持不可变，演示结束后可清理该目录。本例使用同机文件引用和本机单调时钟；实际大图像、跨节点帧与张量应使用带生命周期及时间域信息的 Stream/Blob 句柄。

构建后可运行：

```bash
ctest --test-dir build -R '^(vla_task_python|device_authority_e2e)$' --output-on-failure
```

测试覆盖输入串轮、过期、未来时间、采样偏差、缺失相机、帧损坏、非法关节数据、无设备授权及取消前拒绝写入。真实 Daemon 测试执行两个任务，核对三路图像与关节链路、每轮独立采样、服务模型复用及设备凭证释放。

## 与 operation 模式的关系

`services` 是 Task 内的共享实例绑定，`operations` 是已有应用目标接入和线性 operation pipeline。两者继续复用 operation 传输、身份关联、去重历史及终态协议。新 `serve` 原语可通过自动 operation 的 `task_goal` 通道或显式 OperationPipeline 的自定义通道启动，旧的 `OperationEndpoint` 原语保持原执行循环。

同一 Task 计划不混合 `services` 和 `operations` 两种协调入口。它们的业务结果分别归属调用 step 和原 operation 目标；Task 的设备授权机制也不会被自动扩展到旧 operation pipeline。
