# Python 与 C++ 请求原语

Native SDK 支持 `serve(request, context)`、`arbitrate(event, context)` 与受管理的生命周期。相同的 `serve()` 实现可用于普通有限步骤、任务共享服务以及子流程内部的常驻实例。任务、Studio 和 Daemon 使用现有管理命令访问两种实现。

## 编写请求原语

```bash
r2r new primitive R2R.Example.Model --lang cpp --service --author acme
```

脚手架的 Python/C++ 参数和契约校验共用同一流程。默认无端口的有限模板生成 `serve()`；`--service` 补充 `setup/serve/teardown`，`--operation` 生成受管理的请求式常驻实例，`--resident` 生成持续数据处理循环，三种生命周期选项互斥。未实现的请求或有限步骤明确失败；持续模板仅等待业务实现，不发送占位业务数据。

工程内创建原语会自动登记能力，创建任务会自动接入任务源。C++ 实现后运行 `r2r build <原语目录>`，构建验证通过的本地源码包即可供工程启动或重载使用；分发仍使用 `build/package`。Python 命名环境属于解释器部署选项，不适用于 C++。

在生成的 `r2r_package.yaml` 中维护六字段声明，并按业务补充 `request_schema`、`result_channels`、`config_schema`。框架从实际导出的类方法推导服务和仲裁能力，无需重复填写 `supports_service`、`supports_arbitration` 或协议版本。显式填写时必须与实现匹配。

```cpp
#include <r2r/primitive.hpp>

class Model final : public r2r::Primitive {
public:
    void configure(const r2r::Json& config) override { scale_ = config.at("scale"); }
    void setup() override { /* Open the model or device. */ }
    void teardown() override { /* Close the model or device. */ }
    r2r::Result serve(const r2r::Json& request, r2r::InvocationContext& ctx) override {
        if (ctx.cancelled()) return ctx.result({}, false, "cancelled");
        return {{"value", request.at("value").get<int>() * scale_}};
    }
private:
    int scale_ = 1;
};
R2R_EXPORT_PRIMITIVE(Model)
```

声明示例：

```yaml
request_schema:
  type: object
  properties:
    value: {type: integer, default: 1}
  additionalProperties: false
result_channels:
  - {name: value, type: integer}
config_schema:
  type: object
  properties:
    scale: {type: integer, default: 2}
  additionalProperties: false
```

`init()` 继续接收实例初始化参数。托管调用按 `configure → setup → serve → teardown` 执行；常驻实例的多次请求共享一次初始化。普通有限调用在 `setup()` 前完成请求校验。配置以完整对象暂存，显式重启在当前请求结束后的空闲边界应用，不取消或重放业务工作。`configure()` 负责保存配置，设备打开和关闭放在 `setup()` 与 `teardown()` 中。

## 接口覆盖

| 能力 | Python | C++ Native SDK |
| --- | --- | --- |
| 有限步骤 | `execute()` / `serve()` | `execute(Context&)` / `serve(Json, InvocationContext&)` |
| 共享服务与内部常驻实例 | 同一 `serve()` | 同一 `serve()` |
| 仲裁 | `arbitrate(event, context)` | `Json arbitrate(const Json&, const Json&)`；需要运行接口时可重载为 `Json arbitrate(const Json&, const Json&, InvocationContext&)` |
| 请求身份 | `context.invocation_id/parent_id/batch_id` | 同名只读成员 |
| 业务结果／显式状态 | 对象／`context.result()` | `Result` 对象／`context.result()` |
| checkpoint | `context.result(checkpoint=...)` | `context.result(data, success, message, checkpoint)` |
| 请求取消 | `context.cancelled()` | `context.cancelled()` |
| 停止证据 | `context.stopped(evidence=...)` | `context.stopped(evidence)` |
| 配置、状态与重启 | `StepClient` / `step_*` | 相同管理接口与状态版本 |
| 节点本地设备互斥 | `acquire_exclusive_device()` | `acquire_exclusive_device()` |
| 信号 | `emit_signal()` / `wait_signal()` | `emit()` / `wait_signal()` |
| Topic | `advertise/publish/subscribe/unsubscribe` | 相同名称；另有同步 `receive()` |
| 任务动态输入 | `emit_task_event()` | `Context::emit_task_event()` |
| 持久化 LLM 历史 | `self.memory()` / `MemoryClient` | `Context::memory()` / `memory_request()` |
| 本地业务测试 | `r2r.testing.PrimitiveTest` | `<r2r/testing.hpp>` 的 `r2r::testing::PrimitiveTest<T>` |

能力语义对齐不代表两种语言的语法、返回容器或 SDK 工具完全相同。Python 提供装饰器、动态消息对象和日志上下文；C++ 使用导出宏、JSON、字节缓冲与 RAII。表格覆盖请求原语公共执行链路，旧的进程内 C++ 插件不属于 Native SDK。

## 取消与结果

C++ 中普通 `Result` 对象是成功的业务数据，即使字段名是 `success` 或 `data`，也不会改变调用状态。需要明确失败或检查点时调用 `ctx.result(data, success, message, checkpoint)`。成功结果由 Worker 按 `result_channels` 校验；检查点必须是对象，兼容版本仍由业务声明和恢复逻辑决定。

`ctx.cancelled()` 同时检查任务取消与当前请求取消。取消一个请求后，其余请求可继续使用该服务。控制端查询和相同请求重传只重发已有终态，不重做业务；同 ID 的冲突请求和过期实例消息被丢弃。内存历史有容量上限，不构成跨进程持久化或 exactly-once 保证。

`ctx.stopped()` 只格式化当前 activation 和设备 grants 的停止回执，应在控制器确认停止后调用。取消、超时、Worker 退出均不自动产生停止证据。

C++ `acquire_exclusive_device(stable_device_id)` 与 Python 使用相同的用户级文件锁。托管 `teardown()` 成功后框架释放租约。清理失败会保留租约并禁止该 Worker 内的后续初始化，需回收 Worker 后再接入设备；文件锁不能替代硬件控制器的 fencing 和停机确认。

## Topic 与本地测试

```cpp
auto sub = ctx.subscribe("robot/state", [](const r2r::Json& state) {
    // Update synchronized application state.
}, "std_msgs/msg/String");
ctx.publish("robot/command", {{"data", "start"}}, "std_msgs/msg/String");
sub->rethrow_if_failed();
```

回调使用后台线程，返回的句柄离开作用域、步骤结束或 `unsubscribe()` 时停止并回收。持有句柄期间，回调捕获的数据也必须保持有效。同步 `subscribe(topic, type)` 与 `receive()` 继续可用。类型省略时可接收 JSON 和带类型的 R2RM 帧，二进制原始数据使用 `receive_raw()`。订阅队列有消息数、字节数和溢出策略限制。回调异常可通过句柄检查；后台订阅与回调访问的业务状态需要同步。

Topic 默认使用 `drop` 发送拥塞策略，适合允许更新覆盖旧帧的实时数据流。需要逐条确认的通道在首次发布前调用 `advertise(topic, "block")`；发送队列拥塞时，发布调用会等待队列腾出空间。配置只作用于该发布端，步骤结束时随发布端一起释放。同一发布端重复声明相同策略是幂等的，已声明后更换策略会报错。收发双方各自发布的方向分别设置，例如请求发布端和回显发布端都需要设置。

```python
self.advertise("robot/command", "block")
self.publish("robot/command", {"data": "start"}, "std_msgs/msg/String")
```

```cpp
ctx.advertise("robot/command", "block");
ctx.publish("robot/command", {{"data", "start"}}, "std_msgs/msg/String");
```

`block` 控制发送侧反压。接收端仍按 `queue_max_messages`、`queue_max_bytes` 和 `overflow_policy` 管理有界队列，消费者需要及时读取。`publish()` 成功表示本地提交完成；需要确认业务执行结果时，由应用回执或 Service/Action 提供确认。调试镜像流固定使用 `drop`。

```cpp
#include <r2r/testing.hpp>
r2r::testing::PrimitiveTest<Model> test({{"scale", 2}});
auto outcome = test.invoke({{"value", 3}});
test.close();
```

C++ 本地测试助手覆盖业务结果、取消及生命周期；可注入 `r2r_host_v1` 代替外部 I/O。它不加载包声明或验证 JSON schema，请使用 Native Worker 集成测试验证声明、路由、管理和恢复行为。显式 `close()` 可检查清理异常。

## 兼容与性能

ABI 保持 v1，新增能力和回调位于可选结构尾部。Worker 先读取 `struct_size`，旧二进制插件继续使用原有 `init/execute/cleanup`。同时实现 `execute()` 和 `serve()` 时，普通有限步骤优先 `execute()`，共享服务使用 `serve()`。

C++ 的类型化 Topic 对标量消息可直接在 CDR 缓冲与 ABI 描述之间转换，字符串在同步
调用期间借用缓冲，返回的 `Json` 由原语持有。数组、嵌套类型、宽字符串、JSON 和 Blob
帧继续使用通用编解码器，类型、范围和 schema hash 校验沿用同一契约。

Python/C++ `RosBridgeClient` 和 `RosProvider` 自动协商结构化值传递、RPC 编码和本机传输。
Python 使用 Worker 扩展，C++ 使用可选 ABI 能力，原语调用接口保持一致。
Linux 同机 Provider 可使用 Unix stream RPC，跨主机使用 Zenoh；连接建立前回退、
结果不明和账本持久化语义见 [ROS Service/Action](../../ros2/services-actions.md#pythonc-原生通信路径)。
开发者继续使用现有 API 和任务配置，按部署版本重新构建 C++ 原语即可。

C++ 的 `publish()`、同步 `receive()` 和订阅回调自动使用宿主支持的结构化值接口。该接口通过 ABI v1 可选尾部协商，在一次同步调用期间借用字符串和容器描述，接收结果仍是原语自己持有的 `Json`。宿主与插件之间不传递 C++ 对象，也不保留调用方的指针。旧插件或旧宿主继续走 JSON 文本接口；重新构建原语后即可使用新的传递路径，无需修改原语代码和任务配置。

网络上的类型化 Topic 继续使用 R2RM/CDR，与 Python 和 ROS 桥保持互通。接收期间借用传输缓冲，解码后即释放；字段类型、schema hash、数组和字符串边界、有限浮点数等校验继续执行。大消息优化不增加后台线程或监控采样。

Python/C++ 的自由 Topic 发布在传输层合并惰性声明与发送查找；流撤销、步骤释放后，下一次发布按当前会话重新声明。字符串编码为正文和结束字节一并预留容量，UTF-8 校验按块扫描 ASCII。现有原语接口与任务配置保持一致。C++ 单字符串消息从 8 KiB 起、Python 标量消息的字符串总量从 128 KiB 起，可复用进程内的编码缓冲；两者均只缓存小于 2 MiB 的正文所使用的缓冲。最多保留两个空闲缓冲，每个容量上限为 2 MiB。编码、校验和发送期间由当前帧独占缓冲，缓存锁只保护取还操作。Python 帧及其只读视图全部释放后才回收，C++ 在同步发送返回后回收。活跃帧各自持有快照，空闲缓存合计不超过 4 MiB，不随 Topic 类型数量增长。

C++ 的 Topic 发布与接收在宿主支持结构化参数时借用栈上参数描述，宿主直接读取常见字段，省去参数 JSON 对象的构造与还原。旧宿主继续使用原来的参数路径。Python 发布字段完整的普通 `dict` 时，可直接交给原生标量编码器校验；缺省字段仍通过消息类填充。

Python 标量 CDR 接收直接从当前帧构造 Python 字符串，CPython 的严格 UTF-8 解码器同时完成校验与对象构造，避免再次扫描字符串。该路径覆盖大帧，返回值由 Python 持有。类型名称、schema hash、帧长度、字符串边界和结束字节检查在构造前完成。C++ 插件接收前仍由宿主校验 UTF-8。数组、嵌套消息和不支持的编码继续使用通用路径；校验失败沿用原有错误处理。

Worker 的 Zenoh 数据发送队列默认保留 16 个批次，为分片消息与突发发布提供有界余量。部署侧可在 `R2R_ZENOH_CONFIG` 的 `transport.link.tx.queue` 中显式覆盖；`size` 下各优先级容量范围为 1–16。批次容量与原语订阅队列的消息数、字节数上限分别生效。发布拥塞策略保持原有设置，使用丢弃策略的 Topic 在持续拥塞时仍可能丢帧。默认批次大小下，队列从 4 扩至 16 约增加每个链路数据发送队列 768 KiB 的批次容量；它属于传输资源，不增加业务回调线程。

能力和声明在插件加载时解析并缓存。旧 `execute()` 不启动托管管理线程，不构造请求历史或每次重建声明。选择 `serve()` 的调用承担生命周期、请求与管理成本；订阅回调线程仅在调用回调订阅时创建。关闭调试后不创建调试记录。测量范围与结果见[接口性能验证](authoring-performance.md)。


## 回归覆盖

`native_handlers_e2e` 构建独立 SDK 包，并使用真实 Daemon、Native Worker 和 Python Worker，覆盖：

- 普通有限调用、共享实例、组合服务内部常驻提升和动态仲裁。
- 请求与成功结果校验、显式失败、异常、信号映射、请求身份和 checkpoint。
- 单请求取消及停止回执、取消后的继续调用、重复请求和查询重放、冲突请求与过期实例拒绝。
- 运行中管理查询、配置暂存、空闲边界重启、版本推进、清理失败时保留设备锁并禁止重新初始化。
- 回调 Topic 与自动类型解码、本地业务测试、Python/C++ 设备锁互斥、新模板构建以及原始 ABI v1 二进制加载。

同轮还运行现有 Native、Python 原语编写、组合任务、仲裁、设备动作、生命周期和 Studio 调试回归。测试中的设备和模型为 mock；真实设备的停止和资源释放仍需在对应控制器上验收。

## LLM 会话历史

LLM 历史的 Python/C++ 接入、原子提交和共享范围见 [LLM 会话 Memory](../../../docs/developer-guide/primitives/memory.md)。两种语言使用同一 Daemon 数据库和协议，C++ 通过 `r2r::Memory` 组织读取、推理与提交，Python 另提供 `run()` 便捷回调。Memory 不要求原语实现 `serve()`，有限 `execute()` 也可按需访问。

C++ 仲裁原语需要访问 Memory 或其他运行接口时，实现 `arbitrate(const Json& event, const Json& state, InvocationContext& context)`，通过 `context.memory()` 接入。双参数仲裁回调保留原有行为。

## 同 ID 多版本

C++ 原语通过 `r2r_package.yaml` 中已有的 `version` 区分发布，插件导出 ID 保持稳定。不同版本归档可以连续安装到同一个 `cpp_primitive_dir`：首次安装保留原有目录，其他版本存入 `模块名@版本/`。任务通过 `action: ID@2.0.0` 或 `requires.version` 选择，服务的 `primitive` 绑定也适用。相同目标版本才需要 `--force`；安装其他版本不切换默认安装。每个版本使用独立 Native Worker 环境，共享节点进程预算；修改或安装后按现有流程重载工程。

## 自动副本与状态同步

C++ 自动副本通过 C ABI 插件接入与 Python 相同的副本控制平面，支持请求式并行、分区迁移、可合并状态同步、持续 Stream 分流、自动发现和扩缩容。普通 C++ 任务继续由 Native Worker 直接执行。完整声明、生命周期及 `skip/complete` 示例见 [C++ 自动副本](native-replicas.md)，英文版见 [Automatic C++ replicas](native-replicas.en.md)。
