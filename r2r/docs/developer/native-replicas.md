# C++ 原语的自动副本与状态同步

C++ 与 Python 的自动副本共用调度、请求管理、Stream 帧账本和状态同步实现。两种语言按相同的原语契约声明可调度能力，Task 统一通过 `scheduling: {enabled: true}` 启用；任务编排者只引用原语与端口，副本执行完整原语包。

普通 C++ 任务仍由 Native Worker 直接执行。启用自动副本后，运行时在发行包自带的 Python Worker 中加载 C ABI 插件，由共享运行时处理分流、完成确认、排序、扩缩容和恢复，业务计算继续执行编译后的 C++ 代码。部署自动副本时需要保留发行包内的 Python 运行时。插件调用期间释放 GIL，端口读写通过宿主回调进入共享运行时。

阅读顺序：[声明能力](#声明能力) → [实现持续数据处理](#实现持续数据处理) → [启用任务调度](#启用任务调度) → [实现有状态服务](#实现有状态服务) → [构建与测试](#构建与测试)。完整的路由与故障语义见[调度运行时](scheduling-runtime.md)。

## 声明能力

下面的声明适用于接收一条输入并返回一条结果的无状态计算原语。`replica_safe` 表示开发者已经确认不同实例可独立初始化和并行计算，`side_effects: []` 则声明计算不会直接驱动物理设备或修改外部共享状态。

```yaml
id: R2R.Example.CppInference
lang: cpp
version: 1.0.0
author: R2R
summary: 持续处理观测并输出推理结果
args: []
waits: []
emits: []
inputs:
  - {name: frames, method: stream, type: r2r_msgs/msg/Json}
outputs:
  - {name: actions, method: stream, type: r2r_msgs/msg/Json}
request_schema: {type: object, properties: {}, additionalProperties: false}
execution: {side_effects: []}
scheduling:
  replica_safe: true
  ram_mb: 256
  min_replicas: 1
  max_replicas: 2
  idle_timeout_ms: 30000
  stream:
    processing: one_to_one
    input_mode: partitioned
    output_mode: ordered
    partition_key: json.sample_id
    retry_safe: true
    queue_capacity: 64
    frame_timeout_ms: 5000
```

如需平稳交付视频帧，可在 `stream` 中设置 `output_pacing: adaptive`。适用条件与窗口大小的选择见[平稳交付有序视频帧](scheduling-runtime.md#平稳交付有序视频帧)。

内存预算应包含模型、工作区和运行时开销。`retry_safe: true` 仅用于允许同一输入重复计算的实现；执行外部写入或设备命令的原语需要先隔离相应副作用。持续 Stream 的 `processing` 契约使用一个输入 Stream 和一个输出 Stream，两端均需显式声明消息类型。

两种语言的运行时行为与入口对应如下。

| 运行操作 | Python 入口 | C++ 入口 |
| --- | --- | --- |
| 有限执行或持续业务循环 | `execute(self)` | `Json execute(Context&)` |
| 处理一次服务请求 | `serve(self, request, context)` | `Result serve(const Json&, InvocationContext&)` |
| 每个实例的资源生命周期 | `configure()`、`setup()`、`teardown()` | 对应的虚方法 |
| 显式过滤当前输入 | 输入流 `skip(reason)` | `ctx.skip(reason)` |
| 完成多输出批次 | 输出流 `complete()` | `ctx.complete()` |
| 分区快照与恢复 | `export_state()`、`import_state()` | 使用 `const StateContext&` 的同名方法 |
| 可合并状态更新 | `export_delta()`、`merge_state()` | 使用 `const StateContext&` 的同名方法 |

## 实现持续数据处理

业务仍通过 `execute()` 读写 Stream，通过 `serve()` 接收一次请求。下面的 `serve()` 仅确认服务已经激活，图像、观测和推理结果继续走 Stream，二者使用各自的数据通路。

```cpp
#include <r2r/primitive.hpp>

class Inference final : public r2r::Primitive {
public:
    void setup() override {
        // 在每个实例中初始化模型。实际项目在这里加载权重和计算资源。
    }

    r2r::Result serve(const r2r::Json&, r2r::InvocationContext& ctx) override {
        return ctx.result();
    }

    r2r::Json execute(r2r::Context& ctx) override {
        while (!ctx.cancelled()) {
            auto frame = ctx.read("frames", 100);
            if (!frame) continue;  // 超时后继续等待，同时定期检查取消。

            auto observation = r2r::Json::parse(frame->at("json").get<std::string>());
            auto result = observation;  // 替换为模型推理，保留 sample_id 便于业务核对。
            result["inference_done"] = true;
            ctx.write("actions", {{"json", result.dump()}});
        }
        return r2r::Json::object();
    }

    void teardown() override {
        // 释放当前实例的模型和计算资源，兼容初始化只完成一部分的情况。
    }
};
R2R_EXPORT_PRIMITIVE(Inference)
```

`ctx.read()` 返回类型化消息的字段对象，因此 `r2r_msgs/msg/Json` 的正文位于 `frame["json"]`。`ctx.write()` 中显式提供 `json` 字段会生成类型化 R2RM 帧；任意业务字典仍可作为历史兼容的原始 JSON 发送。`read_raw()` 与 `write_raw()` 保留线上字节，适用于自行编解码的实现。

图像、Tensor 等 `uint8[]` 字段可使用 `ctx.read_packed()` 保留为连续字节缓冲，避免默认 `ctx.read()` 为兼容 JSON 行为而创建大量整数元素。缓冲仍由当前 `Json` 值持有，离开其生命周期前不要保存底层引用；写出时可直接把原消息写回，也可将新字节放入 `Json::binary()` 后写出：

```cpp
auto frame = ctx.read_packed("images");
if (frame) {
    const auto& data = frame->at("data");
    if (data.is_binary()) {
        const auto& pixels = data.get_binary();
        // consume_pixels(pixels.data(), pixels.size());
    } else {
        const auto pixels = data.get<r2r::Bytes>();  // 旧宿主返回整数数组。
        // consume_pixels(pixels.data(), pixels.size());
    }
    ctx.write("images_out", *frame);
}
```

该接口保持原语声明的消息类型和字段语义。新 Worker 与 C++ SDK 会协商 packed bytes 能力；旧 Worker 自动回退到既有 JSON 数组通路，读取方应按示例处理两种字段表示。连续缓冲需要 nlohmann/json 3.8 及以上版本；使用旧版 JSON 头文件构建时仍保留整数数组。适配层仍会复制字节缓冲，因此它减少整数对象及 JSON 转换开销，但不承诺零拷贝。


输入身份、来源命名空间和调度代次由运行时维护，业务代码不需要生成分布式请求 ID。一次成功写入完成当前帧；其他基数通过以下契约显式结束，行为与 Python 的输入流 `skip()`、输出流 `complete()` 对应。

| `stream.processing` | C++ 业务操作 | 完成效果 |
| --- | --- | --- |
| `one_to_one` | 读取后写入一次 | 确认当前输入并提交一条输出 |
| `zero_or_one` | 写入一次，或调用 `ctx.skip("原因")` | 提交结果，或显式确认该帧被过滤 |
| `one_to_many` | 写入零次或多次，最后调用 `ctx.complete()` | 一次提交该输入对应的整个输出批次 |

这些帧操作由同一业务线程执行。失败和取消通过 C ABI 返回共享运行时，`StreamStopped` 保留其停止语义。不要在吞掉端口异常后继续提交同一输入的结果。

仅实现 `serve()` 时，每个外部请求调用一次该方法，方法内部可以读取 Stream 帧并写入结果；请求身份与帧身份分别保存。输入帧到达后由 Stream 通道排队，服务请求仍由外部调用方提交。需要由数据到达持续驱动推理时，可以使用上面的 `execute()` 循环。

### 旧式 Stream 与广播汇总

已有原语如果省略 `stream.processing`，可以实现与 Python 对应的兼容接口。以下接口用于旧式声明和广播汇总，标准的分区处理路径继续使用 `execute()` 或 `serve()`。

```cpp
r2r::Json process_stream(const std::string& input_port,
                         const r2r::Json& message,
                         r2r::StreamContext& ctx) override {
    // 以输出端口名为键，返回对应消息的字段映射。
    return {{"actions", {{"json", message.at("json")}}}};
}

r2r::Json aggregate_stream_results(const r2r::Json& results,
                                   r2r::StreamContext& ctx) override {
    // 每项包含 member 和 outputs；根据业务选择或合并副本结果。
    return results.at(0).at("outputs");
}
```

`StreamContext` 提供 `input_id`、`partition_key`、`sequence`、`generation` 和调用身份，`affinity_key` 与分区键一致。消息和结果均使用字段映射，C++ 中的字节数组字段采用整数数组表示；调度适配路径与直接运行的 Native Worker 保持相同表示。运行时根据端口声明将返回字段转换为对应消息类型。

广播模式需要实现 `aggregate_stream_results()`，并使用省略 `processing` 的旧式 Stream 声明。普通端口处理采用 `input_mode: partitioned`。包探测阶段会核对这些实现与端口声明，使缺少接口或端口不匹配的问题在包验收时得到反馈。

## 启用任务调度

在已有的数据源和结果消费步骤之间绑定计算服务，并对该服务启用自动调度即可。

```yaml
services:
  inference:
    primitive: R2R.Example.CppInference@1.0.0
    scheduling: {enabled: true}
    inputs: {frames: observations}
    outputs: {actions: actions}
steps:
  - step_id: activate
    service: inference
    request: {}
  - step_id: camera
    action: R2R.Example.ObservationSource
    depends_on: [activate]
    outputs: {frames: observations}
  - step_id: consumer
    action: R2R.Example.ActionSink
    inputs: {actions: actions}
```

数据源和消费原语由应用工程提供。指定设备的采集、驱动步骤继续使用相应的设备约束，计算服务则由调度器选择实例。候选节点需要具有兼容的完整 C++ 原语包、权重和依赖；架构、版本及契约核对沿用包分发机制。原语 ID、语言及其余契约字段共同参与副本兼容性核对。

## 实现有状态服务

请求式服务通过 `InvocationContext::affinity_key` 获取当前分区，通过 `replica_id` 获取实例身份。有状态原语还需声明 `stateful_handoff`、`state_format` 和 `state_model`，并实现对应的状态接口；构建探测和加载都会检查这些接口。

```cpp
#include <r2r/primitive.hpp>
#include <map>

class Counter final : public r2r::Primitive {
    std::map<std::string, int> counts;
public:
    r2r::Result serve(const r2r::Json&, r2r::InvocationContext& ctx) override {
        return ctx.result({{"count", ++counts[ctx.affinity_key]}});
    }
    r2r::Json export_state(const r2r::StateContext& ctx) override {
        // 分区状态只导出指定 affinity_key，不携带其他调用方的状态。
        return {{"count", counts[ctx.affinity_key]}};
    }
    void import_state(const r2r::Json& state, const r2r::StateContext& ctx) override {
        counts[ctx.affinity_key] = state.at("count").get<int>();
    }
};
R2R_EXPORT_PRIMITIVE(Counter)
```

该示例对应 `routing_mode: affinity`、`state_model: partitioned` 和应用自定义的 `state_format`。迁移在当前请求完成后导出状态，目标实例确认导入后切换所有权；不同分区可以并行。`StateContext` 包含 `affinity_key/version/epoch/state_format/request_id/replica_id/update_id`，其含义与 Python 相同。

`state_model: mergeable` 还需实现 `Json export_delta(const StateContext&)` 和 `void merge_state(const Json&, const StateContext&)`。增量合并须满足交换律、结合律和幂等性，并由业务定义最终一致的结果。所有状态钩子在实例业务线程的请求边界执行，迁移失败或状态不确定时不会自动重放可能已修改状态的业务请求。

原语同时实现仲裁能力时，调度适配层保留 `arbitrate()`。v1、v2 调用均传递当前调用身份与取消状态，v2 的响应还会与冻结上下文核对后再被接纳。

使用状态迁移或 Stream 兼容接口前，需要通过当前 SDK 重新构建原语。ABI 通过 `struct_size` 和能力位检查新增的可选尾部；已有的 v1 执行原语，以及只包含状态接口而尚无 Stream 尾部的原语，仍可按各自已实现的能力加载。

## Stream 读写性能

使用当前 C++ SDK 重新构建原语后，`Context::read()`、`Context::write()` 和 `Context::cancelled()` 会与 Worker 协商结构化 C ABI 通路。双方支持该能力时，运行时直接在 C++ 值和 Python 消息字段之间转换，省去逐帧 JSON 文本编码、解析及 ctypes 回调；原语开发者继续使用原有接口，任务编排也沿用相同声明。既有插件或尚未提供该能力的宿主会自动使用原有 JSON 通路，因此升级可以按设备逐步进行。

这项优化作用于 C++ 插件与共享运行时之间的数据转换。端口操作、帧完成确认、排序和副本调度仍由共享 Python 运行时处理，其中 Python 操作需要获取 GIL，而 C++ 业务计算和结构化值接收期间会释放 GIL。原始字节接口继续按原有通路传输；结构化消息仍会创建字段对象和必要的数据副本，性能收益取决于负载大小、字段结构以及模型计算和网络传输所占的比例。

可以在源码目录运行下面的对照测试。脚本用同一份 C++ 插件交替测量旧通路与结构化通路，并检查输出和处理数量；结果以每次读写循环的微秒数表示，默认取五轮中位数。该测试采用进程内模拟端口，测量范围包含适配层转换，不含网络、分布式帧账本或模型推理，因此完整任务的吞吐量仍需通过真实 Daemon 和业务负载验收。

```bash
/usr/bin/python3 tests/performance/native_stream_benchmark.py --build build-e2e
```

## 构建与测试

C++ 原语沿用 `r2r build`、`r2r pack`、`r2r install` 的完整包流程。重新构建会同步 `assets/` 的当前内容：删除的权重或配置文件会从暂存包和后续归档中移除，整个 `assets/` 被删除时也会清理对应目录。

本地有限调用可以使用 `r2r::testing::PrimitiveTest<T>::execute()`；请求式原语继续使用 `invoke()`。两者共用配置、初始化、资源建立及关闭过程。需要端口或其他传输时，为测试助手提供宿主 mock。原语声明、请求 schema、结果通道及跨节点行为通过真实 Daemon/Worker 集成测试核验。

从 R2R 源码目录运行：

```bash
/usr/bin/ctest --test-dir build-e2e --output-on-failure \
  -R 'native_adapter|native_replica_e2e|native_message_codec|native_handlers_e2e|native_primitive_e2e|replica_e2e'
```

`native_adapter` 验证 C ABI 边界、请求身份、取消、状态接口及显式帧完成。`native_replica_e2e` 将 Python 副本验收用例中的计算原语替换为编译后的 C++ 包，使用本机多个真实 Daemon 验证跨节点迁移、自动发现、扩缩容、归总分流观测与有序输出。硬件资源和模型使用 mock，ARM 实机验收另行执行。
