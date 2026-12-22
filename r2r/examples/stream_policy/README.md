# 有界连续推理与 Stream 回放

[English](README.en.md)

本例提供连续策略原语的可执行参考，使用模拟模型与标准库验证请求预算、同步观测、动作节拍和调用身份。实现位于 [R2R_Example_StreamPolicy.py](primitives/R2R_Example_StreamPolicy.py)，测试位于 [test_stream_policy.py](test_stream_policy.py)。它可作为真实模型适配层的起点，模型权重、设备驱动和物理停止流程由部署项目接入。

## 请求与生命周期

`setup()` 创建模拟模型并获取绑定的 `observations`、`actions` 端口，`serve()` 执行一次有限请求，`teardown()` 释放实例引用。模型在共享实例内复用，预算、序号、分块计数和已用观测集合在每次请求中重新创建。

| 字段 | 位置 | 含义 |
| --- | --- | --- |
| `default_max_steps` | `args` | 调用未提交 `max_steps` 时使用的默认值，默认 6 |
| `joint_limit` | `args` | 六个模拟关节共用的位置绝对值上限，默认 3.14 rad |
| `instruction` | 请求，必填 | 本次指令；真实模型适配层负责解释，模拟模型产生确定性小位移 |
| `max_steps` | 请求，可选 | 整个请求的动作总预算，范围 1～1000 |
| `chunk_size` | 请求，可选 | 一次推理最多生成的动作数，默认 4 |
| `rate_hz` | 请求，可选 | 相邻提交的节拍上限，默认 20 Hz |
| `observation_timeout_ms` | 请求，可选 | 每块等待新观测的总时限，默认 100 ms |
| `max_age_ms` | 请求，可选 | 采样到发布动作允许的最大年龄，默认 500 ms |

固定请求拒绝未知字段，初始化字段与请求字段互不重名。成功结果包含 `emitted_steps`、`chunks`、`request_id`，失败使用 `context.result(success=False)` 并保留实际提交数量。`max_steps=6`、`chunk_size=4` 时，两块分别提交 4 次和 2 次。

## 同步观测包

输入端口 `observations` 的类型为 `r2r_msgs/msg/Bytes`。每包采用“4 字节网络序头长度 + UTF-8 JSON 头 + 二进制 RGB 载荷”的布局，图像偏移相对于 JSON 头之后的载荷起点。下面的函数构造一幅 1×1 RGB 图像和六关节状态的同步包，可供生产者在同一主机中写入已绑定的输入流：

```python
import json
import struct
import time
import uuid


def make_observation():
    rgb = bytes([32, 128, 255])
    header = {
        "schema": "com.example.r2r.observation.v1",
        "clock_domain": "local.monotonic",
        "sample_id": uuid.uuid4().hex,
        "captured_ns": time.monotonic_ns(),
        "state": [0.0] * 6,  # joint1～joint6，单位 rad。
        "image": {
            "encoding": "rgb8", "width": 1, "height": 1,
            "offset": 0, "length": len(rgb),
        },
    }
    raw = json.dumps(header, allow_nan=False).encode("utf-8")
    return struct.pack("!I", len(raw)) + raw + rgb
```

采集侧负责把图像与关节状态对齐后组包，每块提供新的 `sample_id`。本例接收端限制总包大小为 4 MiB、JSON 头大小为 16 KiB，并检查 RGB 长度、尺寸、偏移、有限关节数值及有效期。真实相机可按此布局传输 RGB 数据，同时由采集适配层检查多传感器时间偏差。

`local.monotonic` 要求生产与消费使用同一主机的单调时钟。跨设备传输应在应用协议中定义可比较的采样时钟、同步误差与时效规则，再修改接收端检查。

## 动作输出

输出端口 `actions` 的类型为 `r2r_msgs/msg/Json`，本例将 JSON 编码为 UTF-8 字节后写入。每条动作包括固定的 `arm` 动作组、`joint1`～`joint6` 顺序、六个位置值、`sample_id`、调用身份，以及本次请求从 0 开始的 `seq` 与 `chunk`。

`com.example.r2r.observation.v1` 和 `com.example.r2r.action.v1` 是本示例自定义的应用协议标识。R2R 消息类型提供外层传输契约，协议字段由本例检查。选择内置 `r2r_msgs/msg/ActionChunk` 时，应按该消息定义组织字段并实现对应生产端与消费端。

每块动作在首次提交前完成整体校验，随后按期限逐条发布。代码在发布前等待，并从实际写入时间计算下一期限，因此正常推理与晚到分块都保留相邻提交间隔。读取与等待每隔最多约 10 ms 检查取消，实际响应时间还取决于模型调用和传输实现；接入真实模型时应提供有界推理或可中断适配层。

输出是候选动作流。真实控制器适配层还须校验调用授权、关节映射及设备限制，并在取消后执行停止与取得回执。发布成功仅表示传输层接受提交，本例的 `CANCELLED` 结果只报告该策略停止发布。

## 运行测试

从运行时源码根目录执行以下命令，测试会自动使用仓库中的独立 Python SDK，无须启动 Daemon：

```bash
python3 examples/stream_policy/test_stream_policy.py
```

测试通过真实 SDK 的 `PrimitiveTest` 调用 handler，替换输入流、输出流和时钟，以确定性断言核对预算、节拍及失败边界。它还验证推荐 VLA、共享 VLM 和迎宾服务的契约，并执行 VLA 的普通采集与共享推理调用。

构建目录配置了 CTest 时，也可同时核对独立 SDK 与运行时 Python 包：

```bash
ctest --test-dir build-e2e --output-on-failure -R '^stream_policy_(sdk|python)$'
```

任务路由、真实编解码、模型加载与硬件验收按[原语测试](../../../docs/developer-guide/primitives/testing-and-debugging.md)继续进行。代码生成与人工审查顺序见 [AI 编写原语](../../../docs/developer-guide/primitives/ai-authoring.md)。
