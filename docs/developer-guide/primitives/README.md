# 原语开发

理解任务、步骤和会话之后，可以开始实现 Task 要调用的算法或设备能力，并通过 spec 声明参数、输入输出和信号。Python 和 C++ 原语分别由 Python Worker 与 Native Worker 执行，两种实现共用能力 ID 和基础 spec 校验规则。首次开发可跟随完整练习，遇到具体字段或扩展能力时再回到本目录查阅。见[核心概念](../concepts.md)和[应用开发实践](../development-workflow.md)。

## 类型与用法

| 接口能力 | 用途 | 调用方式 |
| --- | --- | --- |
| `serve(request, context)` | 推理、查询、设备指令等单次业务请求 | 普通 `action` 或常驻共享 `service` |
| `execute` | 有限流程、Blob／信号处理，或持续采集循环 | 普通步骤，按需要配置端口和后台执行 |
| `arbitrate(event, context)` | 根据事件和任务上下文选择、更新或取消业务活动 | 具名仲裁器绑定与 `arbiter` 意图入口 |
| Python `monitor(sample, context)` | 仲裁器内主动检测视觉或传感器条件 | 仲裁绑定的标准输入与条件配置 |

表中的各项都是同一原语可以实现的接口能力。任务可以根据调用方式声明服务以复用实例，也可以用组合服务封装多个原语的调用过程。接口覆盖范围和生成命令见[原语类型与脚手架](scaffolding.md)。

## 标准开发流程

1. 定义能力 ID 和作者标识，使用 CLI 脚手架创建原语或原语包。
2. 声明初始化参数、请求契约、命名结果及需要的 Stream／Blob 端口。
3. Python 请求原语优先实现 `serve(request, context)`，同一处理函数用于普通调用与常驻复用；持续采集或自定义流程覆盖 `execute()`。
4. 需要权重或设备配置时，将外部文件接入资源层，将可修改字段声明为配置契约。
5. 完成契约、普通调用、服务调用、取消和失败路径测试，再打包安装到目标环境。

任务作者通过契约选择原语和填写参数，Studio 也据此生成表单与引用选项，因此声明时应将业务输入和初始化参数分别描述，使调用者能直接获取各字段的用途。

## 基础阅读

| 文档 | 内容 |
| --- | --- |
| [原语类型与脚手架](scaffolding.md) | 接口选择、契约模板、共享服务、多步骤任务与仲裁生成 |
| [Python 基础与生命周期](primitive-basics.md) | 装饰器、命名、`UserPrimitive`、单文件与包目录、普通执行及打包 |
| [spec 契约](primitive-spec.md) | 必填字段、作者、参数、请求、命名结果和端口规则；[request_schema 编写规范](primitive-spec.md#request_schema-编写规范)包含支持范围、模板与验收要求 |
| [测试与调试](testing-and-debugging.md) | 契约检查、真实 Worker 测试及失败排查 |
| [AI 编写与人工审查](ai-authoring.md) | 字段归属、显式失败、调用身份及连续推理参考与测试 |

## 扩展参考

完成基础调用后，再按实现语言和业务依赖选择：

| 文档 | 内容 |
| --- | --- |
| [C++ 开发](cpp-primitives.md) | 独立 SDK、精简模板、CMake、外部动态库及 Native Worker |
| [资源开发](resources.md) | 资源描述、加载器、缓存、句柄和复用 |
| [LLM 会话 Memory](memory.md) | Python/C++ 统一历史、跨原语共享、并发提交、持久化与管理 |
| [信号与取消](signals-and-sync.md) | 业务信号、触发依赖及协作式取消 |

## 普通执行与服务能力

Python 请求原语在 `setup()` 中加载模型，由 `serve(request, context)` 处理每次请求，最后用 `teardown()` 释放资源。普通步骤由基类执行一次请求，常驻服务用同一实现连续处理请求，由框架管理排队、身份关联、取消和期限。框架可根据 `serve()` 派生 `supports_service`。生命周期与任务写法见[Python 基础](primitive-basics.md)和[服务定义与调用](../tasks/services.md)。

初始化选项使用 `args`，运行中可修改的实例配置使用 `config_schema`，本次业务输入使用 `request_schema`，命名返回使用 `result_channels`。配置更新与安全重启的完整流程见[实例管理](../api/instances.md)。Python 与 C++ 的接口签名及支持范围见 [Python 与 C++ 请求原语](../../../r2r/docs/developer/native-handlers.md)。

## 命名与安装

完整能力 ID 贯穿装饰器或包清单、能力目录、Manifest 和任务 `action`。第三方原语使用 `__作者` 后缀，例如 `R2R.Vision.Detect__demo`；CLI 新建时自动拼接并校验，任务中使用完整 ID。spec 的 `author` 元数据与 ID 后缀分别管理，规则见[命名规范](primitive-basics.md#2-命名规则三处必须一致)。

原语既可采用单文件，也可使用带 `__init__.py` 入口的包目录。它们应位于所属环境的发现目录：默认环境由 `python_primitive_dir` 指定，命名环境由部署配置声明。模型文件可通过资源包独立安装，供多个原语复用同一份权重。

## 后续开发与扩展

原语完成本地测试后，进入[任务编排](../tasks/README.md)与其他能力连接，再按[应用测试与交付](../deployment.md)在真实 Worker 和目标环境中验收。

- 仲裁、普通原语与共享服务在同一任务中的组合：[综合迎宾接待示例](../../../r2r/examples/comprehensive_reception/README.md)。
- 不同 Python 版本或依赖隔离：[命名环境](../system/environments.md)。
- 连续数据、一次性二进制和自由广播：[数据通信](../data-communication/README.md)。
- 相同原语的普通／服务调用：[VLA 对照示例](../../../r2r/examples/vla_task/README.md)。
- 运行中切换模型资源：[可配置资源服务](../../../r2r/examples/configurable_resource_service/README.md)。
- 多层动态库依赖：[C++ Mock 推理示例](../../../r2r/examples/native_mock_inference/README.md)。

已有 Operation 原语的接入保留在[常驻操作模块](../../../r2r/config/resident-operations/README.md)，与 Task 服务的关系见[扩展编排接口](../system/workflows.md)。
