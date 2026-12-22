# 部署与运行

首次运行 R2R 时，先安装与验证运行时，再用示例检查 CLI、Daemon 和 Worker 能否一起运行。准备交付应用时，按目标节点的能力、环境和安全要求配置部署，随后用实际原语与设备验收。见[安装与升级](installation.md)、[快速上手](../getting-started.md)和[应用测试与交付](../deployment.md)。

部署配置为 Task 的步骤提供节点能力、原语目录、Worker、网络和安全策略。配置时先用能力 ID 对齐任务引用与原语实现，再通过节点约束和设备身份确定执行位置与访问范围。相关对象见[核心概念](../concepts.md)。

## 节点准备

| 文档 | 主要内容 |
| --- | --- |
| [CLI 语言选择](cli-internationalization.md) | 中英文切换、环境变量、离线词表 |
| [安装与升级](installation.md) | Runtime ZIP、源码、独立 SDK 及升级验证 |
| [配置模型](configuration-model.md) | 原语契约、Manifest 能力、任务与节点配置的对应关系 |
| [集群原语自动分发](primitive-distribution.md) | 缺失原语的节点获取、兼容性验证与版本并存 |
| [Python 环境](environments.md) | Python 版本、命名环境、原语目录和 Worker ABI |
| [协议与配置参考](interfaces.md) | 连接方式、请求帧、命令和配置字段 |
| [集群安全与节点分组](security-and-grouping.md) | 身份校验、分组、网络、密钥与本地接入鉴权 |

执行节点的 `requirements`、CPU 白／黑名单和服务位置应由实际部署信息确定。共享设备需要明确逻辑 ID、驱动配置和访问策略；实例的配置契约与安全重启见[实例管理](../api/instances.md)。

## 日常运行

| 工作 | 文档 |
| --- | --- |
| 使用 CLI、脚手架和离线 lint | [CLI 参考](cli.md) |
| 注册多个任务并选择执行 | [任务注册与热重载](../tasks/registry.md) |
| 配置自启、守护和定时运行 | [Job 管理](jobs.md) |
| 通过 SDK 管理任务、资源与运行实例 | [开发接口](../api/README.md) |

任务定义支持热重载，已启动会话保留原定义。网络配置、Worker 环境以及实例模型配置各有独立的生效流程，应按对应管理入口更新。

## 运行模型与排障

Daemon 负责能力发现、任务编译、调度、通信与会话记录；Python Worker 和 Native Worker 负责原语执行。同一节点可承载多个任务，常驻服务会占用实际 Worker 容量，部署时应按公开服务和内部实例共同估算。

[常见问题与排障](troubleshooting.md)提供安装、启动、连接和 Worker 故障的检查顺序及反馈材料。应用问题可从会话报告和步骤状态开始，先定位原语加载、能力匹配、输入校验还是执行失败，再进入内部时序。系统贡献者可继续阅读[部件职责](components.md)、[执行流程](execution-flow.md)，以及[信号架构](../../architecture/signal-system.md)、[流架构](../../architecture/stream-system.md)和[Worker 池](../../architecture/worker-pool.md)。

独立 Workflow 与既有 Operation 适配见[扩展编排接口](workflows.md)。新的动态应用优先使用[Task 服务与仲裁](../tasks/README.md)，按需要复用扩展模块。
