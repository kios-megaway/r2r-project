# 开发接口

任务运行验证通过后，可以用公共 SDK 或 Daemon 命令把任务接入外部应用。应用通过这些接口查询能力、启动任务和观察会话，业务请求则由 Task 内的服务调用步骤处理。如果还需更新设备配置、加载模型资源或重启实例，可继续接入运行管理接口。前置验证和后续验收见[任务运行验证](../development-workflow.md#运行与结果核对)和[应用测试与交付](../deployment.md)。

## 首次应用接入

1. 按[快速上手](../getting-started.md#公共-sdk-调用)建立客户端连接，并在应用中固定目标 Socket 与令牌来源。
2. 运行[开发者 API 示例](../../../r2r/examples/developer_api/run_demo.py)，依次查询能力、校验计划、启动任务和读取会话事件。
3. 用返回的 `session_id` 持续查询终态，同时处理失败、超时与取消。服务或子流程内部问题再通过步骤与实例接口定位。
4. 基础流程稳定后，按下表继续接入资源管理、实例配置与其他管理能力。

## 接口选择

| 需要完成的工作 | 公共入口 | 详细说明 |
| --- | --- | --- |
| 导出统一能力契约、执行轨迹与离线断言 | `CapabilityClient.catalog()`、`SessionClient.trace()`、`r2r.harness` | [Harness](harness.md) |
| 查询能力、参数和节点 | `CapabilityClient` | [SDK 接口](../../../r2r/docs/developer/api.md) |
| 注册、校验、选择及启动任务 | `TaskClient` | [任务管理](../tasks/registry.md) |
| 在线断点、暂停、单步和继续 | `TaskClient.run(debug=...)`、`SessionClient` | [在线调试与执行追踪](../../../r2r/docs/developer/debugging.md) |
| 查询仲裁能力、对话与交互回执 | `SessionClient.arbitration_describe()`、`conversation_*()` | [上下文对话仲裁](../tasks/conversational-arbitration.md) |
| 查询会话、事件和取消状态 | `SessionClient` | [SDK 事件与取消](../../../r2r/docs/developer/api.md) |
| 查询 Worker 与步骤资源占用 | `DaemonClient.resource_snapshot()`、`r2r top` | [运行资源监控](../../../r2r/docs/developer/resource-monitoring.md) |
| 多通道抓包、时间关联及导出 | `SessionClient.capture_*()` | [数据通道抓包](../../../r2r/docs/developer/channel-capture.md) |
| 查询跨网段连接与缓存链路指标 | `DaemonClient.network_status()` | [网络诊断](../../../r2r/docs/developer/networking.md) |
| 查询整体步骤与内部关系 | `StepClient.get()`、`children()` | [递归接口](../tasks/interfaces.md) |
| 修改设备或模型配置，重启服务 | `StepClient` | [实例配置与生命周期](instances.md) |
| 导入权重资源包、绑定资源 | `ResourceClient` 与 `StepClient` | [资源接口](resources.md) |
| 管理、共享和恢复 LLM 会话历史 | `MemoryClient`、原语 `memory()`、`r2r_cli memory` | [LLM 会话 Memory](../primitives/memory.md) |
| 浏览器／跨主机接入与高级命令 | WebSocket、`DaemonClient.call()` | [协议与配置参考](../system/interfaces.md) |

Python 管理客户端通过本机 Unix Socket 连接 Daemon。SDK 安装、公共方法、返回值与示例见[源码内公共 API 手册](../../../r2r/docs/developer/api.md)，本目录介绍资源和实例操作的开发流程。

## 标识与数据边界

应用先用 `task_id` 选定要启动的定义，再用 `session_id` 跟踪该次运行。需要查看会话内的步骤时，可按 `step_id` 查询，并通过 `parent_step_id` 和 `children` 展开内部结构。如果要管理实际处理请求的常驻实例，则沿 `service_id` 定位服务拥有者。若同一意图被多次激活，还需根据事件中的实例身份区分各次活动。

启动任务后，应用用响应中的会话 ID 跟踪业务终态。修改实例配置时，先提交待应用配置，再按实例能力显式重启并查询操作终态。资源包导入后，节点已有所需文件，模型是否加载成功由绑定该资源的实例初始化结果确定。

## 连接与错误处理

管理客户端共用 `socket_path`、可选 `token` 和 `timeout` 连接参数，启用 `local_auth` 时应按部署要求提供令牌。浏览器通过 WebSocket 使用相同的命令格式接入，并按该入口的规则携带鉴权信息。

网络超时后应先按原会话或操作身份查询状态，根据已确认的执行进度决定后续处理。同一物理动作应沿用原请求身份。取消请求和会话终态记录软件状态，设备实际停止仍须取得控制器回执。

管理组合子流程时，可先查询整体状态，再根据实时 `capabilities` 和实例归属定位内部常驻实例，执行配置、资源绑定或重启操作。

## 联调示例

[开发者 API 示例](../../../r2r/examples/developer_api/run_demo.py)展示能力查询、计划校验、任务启动和事件读取；[可配置资源服务](../../../r2r/examples/configurable_resource_service/README.md)展示权重安装、配置暂存、重启和失败修复。基本环境准备见[快速上手](../getting-started.md)。
