# AI 编写原语与人工审查

[English](../../en/developer-guide/primitives/ai-authoring.md)

本指南用于把业务需求转换成可验证的原语实现。先确定初始化、单次请求、同步结果和连续数据各自的契约，再实现生命周期及失败处理，最后通过本地测试和真实 Worker 验证交付条件。任务的连接与依赖规则见[AI 任务编排](../tasks/ai-authoring.md)，原语字段的完整支持范围见 [spec 契约](primitive-spec.md)。

## 从契约开始实现

新编写的请求原语应同时声明 `args`、`request_schema` 和 `result_channels`。其中，`args` 可以是空数组，固定结构的请求应设置 `additionalProperties: False`，并为嵌套对象分别声明允许字段。已有原语可以省略 `request_schema` 以沿用兼容行为；这种兼容性意味着运行时允许旧实现继续工作，新公开原语仍应提供完整契约，供任务作者、Studio 和 AI 使用。

先按字段的生命周期分配归属，再编写 handler：

| 数据 | 声明位置 | 示例及作用 |
| --- | --- | --- |
| 实例初始化参数 | `args` | 权重标识、设备地址、`default_max_steps`，在创建实例时确定 |
| 可在线修改的实例配置 | `config_schema` | 需要配置更新或安全重启的选项，按[实例管理](../api/instances.md)实现 |
| 本次业务输入 | `request_schema` | `instruction`、`max_steps`，每次调用独立提交 |
| 本次同步结果 | `result_channels` | `emitted_steps`、规划结果、统计与数据引用 |
| 持续传输的数据 | `inputs` / `outputs` | 带完整消息类型的 Stream／Blob 端口 |

`args` 与 `request_schema.properties` 的顶层名称必须互不重复。例如，初始化默认步数使用 `default_max_steps`，本次覆盖值使用 `max_steps`，然后在 handler 中通过 `request.get("max_steps", self.default_max_steps)` 选择值。若希望所有调用统一采用固定默认值，可直接在请求 schema 中声明 `max_steps.default`，并省略同用途的初始化参数。原语应只选择其中一种默认值来源，以保持配置含义清楚。

`request_schema` 支持范围是 R2R 实现的 JSON Schema 子集。字段类型、枚举、上下界和数组长度可交给框架检查，跨字段关系、有限数、数据时效和设备权限仍由业务代码核对。具体关键字见 [request_schema 编写规范](primitive-spec.md#request_schema-编写规范)。

## 最小请求原语

下面的原语可以保存为 `R2R_Example_CheckedText__demo.py`。它声明完整请求和结果契约，在普通调用及共享实例调用中使用同一份处理逻辑。

```python
import r2r


@r2r.primitive(
    name="R2R.Example.CheckedText__demo", version="0.1.0", author="demo",
    spec={
        "summary": "接收文本并返回去除首尾空白后的内容",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "request_schema": {
            "type": "object", "additionalProperties": False,
            "required": ["text"],
            "properties": {
                "text": {"type": "string", "minLength": 1, "maxLength": 128},
            },
        },
        "result_channels": [{"name": "text", "type": "string"}],
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        # schema 检查字段结构，handler 检查本次业务能否完成。
        if context.cancelled():
            return context.result(success=False, message="Request cancelled")
        text = request["text"].strip()
        if not text:
            return context.result(
                {"code": "EMPTY_TEXT"}, success=False, message="Text contains only whitespace"
            )
        return {"text": text}
```

框架通过基类的 `execute()` 完成普通请求调用，因此上例只需实现 `serve()`。持续采集、循环或自定义执行过程使用 `execute()`，对应完整示例见[快速上手](../quick-reference.md#4-创建与测试原语)。需要复用模型时，在 `setup()` 加载实例资源，在 `serve()` 内保存本次计数和中间结果，最后在 `teardown()` 释放资源。这样，同一服务的后续调用能够复用模型，并拥有独立的请求状态。

## 业务状态与运行结果

handler 返回普通字典时，整个字典都是业务数据。例如，`return {"status": "failed"}` 仍会被封装为 `success=True`，因为框架不会根据业务字段的文字推断调用是否失败。请求无法完成时，应使用显式结果：

```python
return context.result(
    {"code": "INVALID_OBSERVATION", "emitted_steps": emitted},
    success=False,
    message="Observation is stale",
)
```

成功结果按 `result_channels` 校验，失败结果可以携带独立的错误结构。业务分类也可以包含 `rejected`、`no_match` 或 `status: failed`，但此时应在文档中说明该值是供任务继续分支的业务结论。例如，迎宾示例中的规划拒绝是一次正常完成的决策；设备驱动异常则应通过失败结果或异常进入运行报告。审查时应逐条确认失败分支的预期任务行为，而不能只检查是否存在 `status` 字段。

对于已经提交部分动作的请求，失败数据应记录实际提交数量。下游据此判断重试及恢复方式，避免把部分执行解释成一次完整成功。Stream 写入成功表示传输层接受了提交，设备完成情况仍需由控制器回执确认。

## 调用身份与消息关联

共享服务中的请求可能来自不同步骤、不同轮次或不同会话，因此单条流消息也需要说明它属于哪次调用。身份字段从本次 `context` 获取，并在消息发布时写入：

| 来源 | 含义 | 推荐用途 |
| --- | --- | --- |
| `context.session_id` | 当前任务会话 | 关联会话报告 |
| `context.request_id` | 当前请求 | 区分同一服务的多次调用 |
| `context.invocation_id` | 本次调用身份 | 在嵌套调用中定位执行实例 |
| `context.parent_id` / `batch_id` | 父调用与所属批次 | 追踪嵌套流程和轮次 |
| `context.activation` | 步骤、作用域及轮次等激活信息 | 对照任务步骤与授权 |
| `context.device_grants` | 本次设备授权 | 交由控制器适配层校验与关联停止回执 |

```python
message = {
    "schema": "com.example.r2r.action.v1",  # 应用自定义协议标识。
    "session_id": context.session_id,
    "request_id": context.request_id,
    "invocation_id": context.invocation_id,
    "seq": emitted,  # 本次请求从 0 开始，提交成功后递增。
    "sample_id": observation["sample_id"],
    "positions": positions,
}
```

`session_id` 等身份由运行上下文提供，调用方的业务请求应只描述要做什么。本地测试可构造 `InvocationContext(session_id="test", request_id="call-1")` 注入身份；真实 Worker 调用时由框架创建上下文。`context.stopped()` 用于组织已经获得的控制器停止证据，实际停止动作仍由设备适配层执行，见[信号与取消](signals-and-sync.md)。

## 连续推理与动作回放

可运行参考位于[连续策略示例](../../../r2r/examples/stream_policy/README.md)，其中使用标准库模拟模型和数据流。该实现把一次请求视为有限执行：`max_steps` 约束整个请求，`chunk_size` 决定一次推理最多生成多少动作，最后一块根据剩余预算截断。例如，总预算为 6、分块大小为 4 时，两块分别输出 4 和 2 次。

推理完成后，代码先校验整块动作的数量、六关节形状、有限数和位置范围，再逐条等待单调时钟期限并发布。第一次发布可立即进行，之后每次提交至少间隔一个控制周期；推理晚到时从实际提交时间计算后续期限，使输出保持有界节拍。等待和读取均周期检查取消，观测有效期也在回放时重新核对。

本例要求每一块使用新的同步观测：采集端把图像与关节状态放入同一个包，并为整包提供 `sample_id` 和采样时间。真实设备应由采集适配层验证各传感器时间偏差，再发布该包。`local.monotonic` 的时间只适用于同一主机、同一时钟基准；跨设备采集应定义可比较的时钟域、同步误差与有效期判定。

| 检查对象 | 应明确的约束 |
| --- | --- |
| 二进制图像 | 包长度、头长度、编码、尺寸、偏移基准与有效范围；偏移须落在二进制载荷内 |
| 状态与图像 | 同一采样标识、时间基准、新鲜度，以及采集层保证的同步误差 |
| 模型输出 | 动作数量、关节顺序、允许动作组、形状、有限数及设备允许范围 |
| 节拍与取消 | 发布前等待、读取超时、取消检查频率及部分输出计数 |
| 实例状态 | 模型在实例间复用的范围，以及每次请求独立的预算、序号和观测集合 |
| 配置字段 | 每个公开选项均有实际作用与验证；预取、动作平滑等能力在实现后再公开 |

R2R 的 `r2r_msgs/msg/Bytes` 和 `r2r_msgs/msg/Json` 描述传输载荷形式。载荷内部的 `com.example.r2r.observation.v1`、`com.example.r2r.action.v1` 是本示例定义的应用协议，需要生产端和消费端共同实现。仓库已有结构化消息 `r2r_msgs/msg/ActionChunk`，它与这些自定义 JSON 协议分别具有自己的字段和验证规则，选型见[端口类型](../data-communication/port-types.md)。

## 提交前验证

对最小文本示例，可在能够导入该模块与 SDK 的 Python 环境中执行：

```python
from R2R_Example_CheckedText__demo import UserPrimitive
from r2r import InvocationContext
from r2r.testing import invoke, PrimitiveTest

assert invoke(UserPrimitive, {"text": " hello "})["data"] == {"text": "hello"}
assert not invoke(UserPrimitive, {"text": " "})["success"]
with PrimitiveTest(UserPrimitive) as service:
    for request_id in ("call-1", "call-2"):
        report = service.call(
            {"text": request_id},
            context=InvocationContext(session_id="test", request_id=request_id),
        )
        assert report["success"]
        assert report["data"]["text"] == request_id
```

连续策略的完整测试从运行时源码根目录执行：

```bash
python3 examples/stream_policy/test_stream_policy.py
```

测试使用真实 SDK 的请求校验、结果封装和生命周期，仅替换模型、时钟及传输依赖，覆盖总步数、块边界节拍、请求隔离、错误输入、过期数据、非法动作、断流、取消和写入失败。真实 Worker 的数据路由、消息编解码、模型依赖、硬件执行及停止证据还需要按[测试与调试](testing-and-debugging.md)在目标环境验收。

模型依赖应安装到原语实际使用的 Worker 环境。`environment` 声明需要与节点的命名环境配置匹配，手动修改 `sys.path` 只改变模块查找路径，解释器版本和本地扩展 ABI 仍由所选 Worker 环境决定。部署步骤见[命名环境](../system/environments.md)。

## 交给 AI 的实现要求

可将下面的要求与业务输入输出定义一起提交，并附上本仓库的具体版本和上述参考文件。人工审查时逐项核对代码与可执行证据：

```text
基于当前 R2R SDK 实现一个原语，先给出字段归属和完整字面量 spec，再编写业务逻辑。
初始化 args 与 request_schema 的顶层字段互不重复，固定请求对象拒绝未知字段。
成功结果与 result_channels 一致，不能完成的请求通过 context.result(success=False) 表达。
公开配置均有实际实现；使用当前 SDK 的公开接口，模型适配代码明确列出外部依赖。
流消息携带 context 中的调用身份，以及本次请求独立的序号和观测标识。
连续推理按整个请求计算动作预算，发布前校验整块动作并等待期限，读取和等待支持取消。
使用 r2r.testing 验证合法及非法请求、失败、取消、两次调用隔离、setup 复用和 teardown。
列出本地测试结果，以及仍需在真实 Worker、目标模型和硬件上验证的项目。
```
