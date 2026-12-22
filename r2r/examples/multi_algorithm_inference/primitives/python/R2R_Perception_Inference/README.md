# R2R.Perception.Inference · 模拟多算法推理服务

此包使用 R2R V0.6.0 的常驻 `OperationEndpoint`，接收算法对象列表，启动时加载所有配置的模型，然后处理多次推理操作。代码只使用 Python 标准库和 R2R runtime；不需要真实权重、GPU 或外部推理服务。

## 安装

```bash
r2r_cli install R2R_Perception_Inference.tar.gz --dir <工程>/primitives/python
```

将 `R2R.Perception.Inference` 加入工程 Manifest，给任务步骤传下面的配置。工程重新加载后发现此包。

```yaml
# task:
operations:
  steps: [inference]
  ready_timeout_ms: 15000
  operation_timeout_ms: 20000
steps:
  - step_id: inference
    action: R2R.Perception.Inference
    params:
      simulation_delay_ms: 30
      algorithms:
        - id: vibration
          description: 振动偏离评分（模拟）
          version: 1.0.0-sim
          input_format: r2r.features.v1
          output_format: r2r.anomaly.v1
          weights_asset: assets/vibration_mock_weights.json
```

`algorithms` 非空，最多 32 项，每项 ID 唯一；描述/版本/格式为非空字符串（最多 512 字符）。权重路径相对本包，文件最多 64 KiB。输入、输出格式固定为本文的两种模拟契约，格式字段不是任意数据转换器，也不是自动注册的 R2R `.msg` 类型。

## 调用

上层通过 daemon 命令 `start_task` 启动任务并取得 session_id，等待 `goal_status.ready=true`，再以固定 request_id 调用 `submit_goal`。payload：

```json
{
  "action": "infer",
  "algorithm_ids": ["vibration"],
  "observation": {"schema_version": "r2r.features.v1", "features": {"vibration_rms": 4.2}},
  "metadata": {"sample_id": "sample-1"}
}
```

`{"action":"list_algorithms"}` 查询全部已加载算法和计数。省略 algorithm_ids 时运行配置中的所有算法；空列表、未知 ID、重复 ID、缺少特征、bool/NaN/Infinity 等无效数值会被拒绝。metadata 只用于原样关联信息，JSON UTF-8 最多 1 KiB。

当前 `goal_status` 返回的是请求状态，成功请求的推理数据保存在对应操作结果中。用 `session_report(include_business=true)` 读取 `r2r_task_service` 记录，分页后按 request_id / operation_id / service_id / instance_id 关联 `scope=operation, status=OPERATION_COMPLETED, disposition=applied` 的 `data`。配套示例工程的 `client.py` 已封装全部步骤。

输出顶层有 `ok` 和 `simulated`。推理成功时每项有算法版本、`anomaly/score/threshold/severity/finding/evidence`，以及 runtime.load_id/worker_pid。**异常存在不代表推理失败**。正常请求参数错误用 `ok=false, error.code=INVALID_INPUT` 表示，操作仍完成，服务可继续接下一条。意外程序/资源/通信异常进入 FAULT；取消通过 R2R 标志协作退出并释放模型。

模拟公式：`score=min(1, abs(value-baseline)*scale)`，`score>=threshold` 判异常。三个权重文件只是这套公式的测试参数，不是训练产物。

## 生命周期与限制

- 一个资源实例只加载一次，依次处理操作；不是按算法自动分配 Worker/GPU。
- 单算法延迟 0..5000ms，每 20ms 检查取消。已经执行的算法计数不会因后续取消回滚。
- 没有图片读取、URI 自动下载、推理并发或模型热更新。大图像应通过 Stream 等数据通道输入，再扩展后端适配。
- 当前 R2R OperationEndpoint 只缓存 256 个操作结果，内置请求协调器也有有界历史；满后需要排空并重建会话。这不是无限期可接单的生产服务。
- 控制消息走现有 Pub/Sub，没有持久化请求队列、自动重试和重启恢复承诺。超时先查询相同 request_id，不盲目产生新 ID。
- 模型列表/格式在原语内部校验，不会自动成为 daemon 能力目录中的独立算法能力。

真实后端替换点是 `simulator.py` 的模型加载、单模型推理与 `InferenceEngine.close()`。保留 primitive.py 中的就绪、请求关联、错误和取消逻辑即可。
