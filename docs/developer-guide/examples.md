# 示例导航

示例沿用快速上手中的任务与会话概念。首次开发可先完成从原语实现到打包的练习，再按应用场景选例。见[快速上手](getting-started.md)、[核心概念](concepts.md)和[应用开发实践](development-workflow.md)。

## 基础调用与编排

| 顺序 | 示例 | 关注内容 | 验证重点 |
| --- | --- | --- | --- |
| 1 | [多任务运行](../../r2r/examples/multi_task_runtime/README.md) | 同一 Daemon 注册、选择和重载多个任务 | `policy_once` 与 `policy_service` 的结果分别为 3、5 |
| 2 | [单文件原语](../../r2r/examples/single_file_primitive/README.md) | 同一 `serve()` 的普通调用与共享服务调用 | 文本结果正确，共享实例保留调用计数 |
| 3 | [开发者 API](../../r2r/examples/developer_api/run_demo.py) | 能力查询、计划校验、任务启动和事件读取 | 用返回的 `session_id` 查询真实完成状态 |

## 数据、模型与设备接入

| 场景 | 示例 | 阅读前提 |
| --- | --- | --- |
| 连续数据生产与消费 | [简单 Stream](data-communication/examples/simple-stream.md) | 端口声明、任务连接和 Python 原语 |
| 观测与命令反馈 | [双向 Stream](../../r2r/examples/stream_feedback/README.md) | 两个 Worker 并行运行并互相收发类型化消息 |
| 并行采集与推理汇合 | [VLA 两种调用方式](../../r2r/examples/vla_task/README.md) | 结果引用与服务调用；先使用 Mock |
| 权重安装与运行配置切换 | [可配置资源服务](../../r2r/examples/configurable_resource_service/README.md) | 资源安装、实例配置与模型加载验收 |
| C++ 与外部动态库 | [C++ Mock 推理](../../r2r/examples/native_mock_inference/README.md) | CMake、C++ SDK 和目标架构依赖 |

## 动态交互与综合应用

这些示例依次从服务的公共契约展开到动态仲裁和内部步骤图，适合在掌握服务、子流程与数据源之后阅读。

| 顺序 | 示例 | 关注内容 |
| --- | --- | --- |
| 1 | [契约驱动仲裁](../../r2r/examples/schema_driven_arbitration/README.md) | 由服务请求契约生成仲裁输入，多步骤服务和按钮触发 |
| 2 | [迎宾接待](../../r2r/examples/reception_arbitration/README.md) | 组合服务、追问、意图切换和检查点恢复 |
| 3 | [综合迎宾接待](../../r2r/examples/comprehensive_reception/README.md) | 主动监测、共享服务、普通步骤、嵌套子流程及统一外部输入输出 |

综合示例中的 `tasks.yaml` 适合从任务入口逐层展开：先查看 `services` 和数据源，再沿主步骤图进入子流程，最后核对实际原语实现。模型和设备 Mock 验证通过后，再接入真实实现，并补充控制器反馈和失败测试。

完成示例后进入[应用测试与交付](deployment.md)，将验证方法用于自己的任务。
