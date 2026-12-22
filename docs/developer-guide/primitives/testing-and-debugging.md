# 原语测试与调试

开发原语时，先用本地测试确认请求契约与生命周期，再检查节点配置及原语发现。真实 Worker 跑通最小任务后，再加入故障场景和目标设备，逐步验证应用交付条件。完整练习见[应用开发实践](../development-workflow.md)，相关章节见[原语开发](README.md)和[应用测试与交付](../deployment.md)。

## 本地验证请求与生命周期

用 SDK 夹具验证原语的输入、输出和资源钩子时，可从模块导出的 `Echo` 类开始。下面先通过 `invoke()` 执行一次完整生命周期，再用 `PrimitiveTest` 连续调用同一个实例。

```python
from R2R_Example_Echo__demo import Echo
from r2r.testing import invoke, PrimitiveTest

# 普通步骤：完整执行配置、setup、一次请求和 teardown。
report = invoke(Echo, {"text": "hello"})
assert report["success"]
assert report["data"] == {"text": "hello"}

# 共享实例：首个合法请求触发 setup，退出 with 时 teardown。
with PrimitiveTest(Echo) as service:
    assert service.call({"text": "first"})["data"]["text"] == "first"
    assert service.call({"text": "second"})["data"]["text"] == "second"
```

`invoke()` 和 `PrimitiveTest()` 接受原语类、实例，或设置 `request_handler=True` 的装饰函数；可传 `config={...}` 与初始化 `params={...}`。返回值是标准 `success/message/data` 字典，输入或输出契约错误、初始化和处理异常直接抛出，便于使用 `pytest.raises`。无效请求不会触发 `setup()`，部分初始化失败也会尝试 `teardown()`。

可以传入 `PrimitiveTest(..., cancelled=callback)` 模拟取消，或在 `service.call(..., context=InvocationContext(...))` 中指定调用身份与授权。夹具按 SDK 生命周期释放资源管理器，退出时恢复线程上下文。本地测试中用替身提供设备和数据流依赖，Daemon 路由、任务调度、传输、Worker 的 `init/cleanup` 缓存钩子和复用，以及真实停止回执，都应在集成测试中验证。

## 连续推理边界测试

[连续策略参考](../../../r2r/examples/stream_policy/README.md)使用真实 SDK 的请求校验、结果封装和生命周期，配合模拟时钟与数据流验证总预算、发布节拍及失败边界。从运行时源码根目录执行 `python3 examples/stream_policy/test_stream_policy.py`，即可核对预算 6／分块 4 恰好提交 6 次、块边界保持间隔、两次请求身份与计数独立，以及取消、断流、过期观测、非法动作和写入失败。

这些断言检验应用层策略行为。完成本地验证后，继续在真实 Worker 中检查端口路由与编解码，并在目标模型及设备上核对推理期限、授权和停止证据。实现与审查的完整要求见 [AI 编写原语](ai-authoring.md)。

## 配置与发现检查

本地测试通过后，执行 `r2r lint --config <节点配置>`，核对原语实现目录、Manifest 能力与任务引用。启动节点后检查能力发现结果，再运行调用该原语的最小任务。文件相对路径以节点配置文件所在目录为基准。

Python 版本或第三方库问题按[Python 环境](../system/environments.md)排查。先确认解释器和 Worker ABI，再决定是否调整环境变量；正常安装会自动配置 SDK 搜索路径与动态库路径。

## 真实 Worker 验证与隔离

现有脚手架 E2E 测试会生成任务，启动真实 Daemon 和 Worker，等待就绪，再核对会话结果。从运行时源码根目录执行；构建步骤及测试依赖见[源码说明](../../../r2r/README.zh.md#构建)：

```bash
cmake --build build-e2e -j 4
ctest --test-dir build-e2e --output-on-failure -R '^scaffold_e2e$'
```

测试入口是 [test_scaffold_e2e.py](../../../r2r/r2r_core/tests/test_scaffold_e2e.py)，进程与临时配置由 [ArbitrationE2E](../../../r2r/r2r_core/tests/test_arbitration_e2e.py) 管理。新增集成测试可复用其中的等待就绪、会话查询和清理方式：

1. 为本次测试创建独立目录，保存配置、Socket、输出和日志。
2. 在 Manifest 中声明被测能力，任务引用同一原语契约；先对节点配置执行 `r2r_cli lint --config <配置>`。
3. 记录本次启动的 Daemon PID 或进程组，只清理该测试拥有的进程。
4. 轮询状态中的 `ready`，设置截止时间并检测进程提前退出；随后提交一次任务。
5. 等待明确终态，核对业务结果与数据证据；在失败和异常路径也执行清理。

用于手工验证时，可执行 `r2r_cli --socket <本次 Socket> run <任务 ID> --wait`，再通过 `session <会话 ID>` 查看结果及失败事件。持续服务和仲裁任务应按业务条件检查活动结果，最后显式取消。

## 业务结果与故障判据

任务启动返回会话 ID，随后等待终态并读取关键步骤的业务结果。`SessionClient.wait()` 返回终态报告；需要事件时使用 `get(session_id, include_events=True)` 或分页事件接口。可执行的结果断言见[运行与结果核对](../development-workflow.md#运行与结果核对)。

| 验证目标 | 应核对的证据 |
| --- | --- |
| 请求处理 | 返回值、类型、边界输入和请求契约一致 |
| 服务复用 | 多次请求中的实例身份、初始化次数及状态变化符合约定 |
| Stream 数据通路 | 实际接收内容、数量、帧序号及停止行为 |
| SHM 或网络路径 | 在目标拓扑读取传输诊断，并运行对应传输回归，确认实际数据路径 |
| 业务信号 | 分别核对自定义信号的触发条件、手动发送记录与自动 `__success__` 事件 |
| 设备动作 | 软件会话结果与控制器回执均符合预期 |

需要输出文件时，将路径作为测试配置传入，并为每次运行创建独立目录。文件应保存实际业务数据或统计，不以固定的“成功”标记替代处理结果。

补充必填项省略、错误类型、资源加载失败、超时、断流和取消测试。验证失败状态能进入会话报告、资源能够释放、后续合法请求仍可执行。对关键断言，可在隔离测试中短暂破坏相应行为，确认测试会失败，再恢复实现。

## 日志与运行中观察

首先查看会话中的错误类别、失败步骤和异常详情，再对照 Daemon 日志判断故障发生在发现、能力匹配、输入校验还是业务执行。原语中的 `print(..., flush=True)` 用于输出诊断，`self.logger` 可用于结构化运行日志。

需要实时观察持续运行的原语时，可使用 WebSocket 后端的 `r2r_cli probe <原语ID> 参数=值`。它运行原语并显示日志，停止观察时按 CLI 提示取消本次会话。使用前确认节点地址、能力已登记及业务允许执行，演示原语见 [R2R_Test_ProbeDemo.py](../../../r2r/primitives/python/R2R_Test_ProbeDemo.py)。

## 常见故障

| 现象 | 检查顺序 |
| --- | --- |
| 原语未发现 | 实现文件命名、装饰器或包导出、发现目录、Python 环境 |
| 能力分配失败 | 原语 ID、Manifest `implementations/profiles`、任务角色与节点形态要求 |
| spec 校验失败 | `summary/args/inputs/outputs/waits/emits` 及错误提示对应字段 |
| 消费者无数据 | 端口名与连接、消息类型、生产者状态、两个步骤是否并行运行 |
| 下游一直等待 | 是否把持续生产步骤的执行完成当作启动条件、结果或信号是否真正产生 |
| Worker 容量耗尽 | 常驻实例数量、内部服务实例、有界 I/O 和协作取消 |
| 已取消但设备仍动作 | 控制器停止回执、驱动状态与实际授权范围 |

安装、连接与节点故障的完整顺序见[常见问题与排障](../system/troubleshooting.md)。

## 运行时回归参考

以下入口均位于当前源码树。CTest 会使用配置时选定的 Python 及构建目录；从运行时源码根目录执行：

```bash
ctest --test-dir build-e2e --output-on-failure \
  -R '^(developer_api_python|developer_api_sdk|primitive_spec_contract|shm_ring_buffer|signal_integration|local_rpc_contracts|scaffold_e2e)$'
```

| 测试源码 | 覆盖 |
| --- | --- |
| [test_developer_api.py](../../../r2r/r2r_core/tests/test_developer_api.py) | 管理客户端、错误与响应契约，覆盖运行时和独立 SDK |
| [test_spec_validation.py](../../../r2r/r2r_core/tests/test_spec_validation.py) | 原语声明必需字段和契约 |
| [test_shm_ring_buffer.cpp](../../../r2r/r2r_core/tests/test_shm_ring_buffer.cpp) | SHM 顺序、容量、超时、进程间读写及关闭 |
| [test_signal_integration.cpp](../../../r2r/r2r_core/tests/test_signal_integration.cpp) | 信号编译、路由与集成 |
| [test_local_rpc.cpp](../../../r2r/r2r_core/tests/test_local_rpc.cpp) | 本机 RPC 传输契约 |
| [test_scaffold_e2e.py](../../../r2r/r2r_core/tests/test_scaffold_e2e.py) | 脚手架生成任务的真实调度与结果 |

更完整的任务、服务与仲裁回归见[运行时贡献说明](../../../r2r/CONTRIBUTING.md)。验收时核对实际执行与跳过的用例，安装所需原生扩展和依赖后运行对应功能用例。

<a id="9-c-原语的测试与调试"></a>

## C++ 原语验证

C++ 使用 Native Worker 与独立 SDK，按下表检查构建、导出入口和 Native 运行状态。
先按 [C++ 开发流程](cpp-primitives.md) 编译安装，再分阶段检查：

| 阶段 | 检查方式 | 通过证据 |
| --- | --- | --- |
| 编译/链接 | `r2r_cli build SOURCE_DIR` | 产出 `build/package/lib/primitive.so`，构建后的隔离加载探测通过 |
| 私有动态库 | 核对 `LIBRARIES` 与 `RUNTIME_LIBRARIES`；移走源码/构建目录后从归档安装执行 | 运行不依赖开发机目录；缺失直接或间接依赖时报告对应库名 |
| 节点发现 | 安装后对当前工程 `project reload`，再 `list primitives` / `describe ID` | ID、语言 cpp、参数和端口与包清单一致 |
| 执行与复用 | 跑实际任务并查看 session report | 业务数据正确；固定一个 Worker 的测试中，同配置调用保留 `load_id` 与计数 |
| 失败与取消 | 注入异常；执行长任务再 cancel；随后再次运行正常任务 | 错误进入任务报告，daemon 保持可服务，后续调用可取得 Worker |
| 数据通信 | 分别测试 Stream 和 RPC Blob；Blob 消费步骤在生产步骤完成后执行 | 核对实际接收的字节、端口和类型，并结合日志定位问题 |

从运行时源码根目录执行维护中的回归：

```bash
ctest --test-dir build-e2e \
  -R '^(native_primitive_e2e|native_mock_inference_e2e|native_message_codec)$' \
  --output-on-failure
```

- [Native Worker 端到端测试](../../../r2r/tests/native_primitive_e2e/run.py)：模板、SDK、生命周期、绑核、进程容量、更新和跨语言流。
- [mock 推理测试](../../../r2r/examples/native_mock_inference/tests/run_e2e.py)：动态库打包与搬迁、缓存模型、失败恢复、Blob 和取消。
- [消息编码测试](../../../r2r/r2r_core/tests/test_native_message_codec.cpp)：类型与编码边界。

排查顺序建议为 `build → 包内依赖 → lint/doctor → 节点能力 → 任务结果`。先解决构建和隔离加载失败，再调试算法逻辑。
旧 `REGISTER_PRIMITIVE` 原语仍在 daemon 进程内运行，其重启要求和新版边界见 [C++ Worker 与诊断](cpp-primitives.md#worker更新与诊断)。

## 后续验证

数据路径的具体配置见[数据通信](../data-communication/README.md)。原语和任务通过验证后，按[应用测试与交付](../deployment.md)整理目标环境依赖、部署配置与验收材料。
