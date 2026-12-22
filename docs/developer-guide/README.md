# R2R 开发者手册

[English](../en/developer-guide/README.md) · [简体中文](README.md)

本手册面向使用 R2R 0.8.0 开发机器人应用的工程师。首次开发可从环境准备开始，用现成任务验证运行链路，再实现原语、编排任务并完成应用接入和部署。

先完成[开发速查指南](quick-reference.md)，可以在单篇文档中从 Runtime ZIP 安装 SDK，创建工程、原语和任务，再通过 CLI、SDK 与 WebSocket 验证结果，最后完成打包和重新安装。文中代码和命令行脚手架截图来自同一文本处理工程；熟悉流程后，可按下表进入专题。

## 开发主线

| 阶段 | 阅读与操作 | 完成后应能确认 |
| --- | --- | --- |
| 1. 准备环境 | [安装与升级](system/installation.md) | 已选择源码或 Runtime ZIP，Daemon、Worker 与 Python 版本匹配 |
| 2. 运行示例 | [快速上手](getting-started.md) → [核心概念](concepts.md) | 两个 Mock 任务成功完成，能区分任务定义、步骤与会话 |
| 3. 开发原语 | [应用开发实践](development-workflow.md)的原语实现与本地测试部分 | 自己的原语能处理请求，契约与返回结果通过验证 |
| 4. 编排任务 | 继续完成[应用开发实践](development-workflow.md#任务编排)，再查阅[任务编排](tasks/README.md) | 普通调用、结果依赖和共享服务均能在真实 Worker 中运行 |
| 5. 接入数据与应用 | [数据通信](data-communication/README.md) → [应用接口](api/README.md) | 为实际输入选择通道，应用能启动任务、观察完成状态与处理失败 |
| 6. 测试与部署 | [应用测试与交付](deployment.md) | 配置、原语包、依赖和验证结果足以在目标节点复现 |

第 3、4 阶段在同一个文本整理工程中完成原语创建、任务运行和打包。完成这几个步骤后，可以沿用示例中的接口接入模型和设备，并按业务需要加入动态任务。操作过程见[应用开发实践](development-workflow.md)。

## 按开发阶段查阅

开发过程中需要查询字段、接口或高级用法时，可按当前工作查阅对应章节。

| 主题 | 基础内容 | 按需扩展 |
| --- | --- | --- |
| [原语开发](primitives/README.md) | 脚手架、Python 生命周期、spec、测试 | C++、权重资源、Memory、信号与取消 |
| [任务编排](tasks/README.md) | 步骤图、结果引用、服务、子流程 | 组合服务、共享输入、动态仲裁、热重载 |
| [数据通信](data-communication/README.md) | 机制选择、端口类型、读写与连接 | Blob、Pub/Sub、ROS 2、跨节点传输 |
| [应用接口](api/README.md) | SDK 连接、校验、启动、会话与事件 | 实例配置、资源安装、Memory、底层协议 |
| [部署与运行](system/README.md) | 配置、Python 环境、CLI、排障 | 节点分组、安全、Job、内部执行模型 |
| [Studio](studio/README.md) | 导入、编辑、检查、导出任务 | 属性面板、递归子流程、Bridge 接入 |

## 示例与问题定位

熟悉基本开发流程后，可按基础调用、数据处理、模型资源或动态交互找到目标场景，根据各示例的阅读前提进入源码。见[示例导航](examples.md)。

副本池和流调度配置见[调度运行时指南](../../r2r/docs/developer/scheduling-runtime.md)。升级前可先核对版本变更。遇到安装或启动故障时，按运行时排障流程检查环境和连接。如果节点能够连接，但原语执行失败，再按原语调试流程检查业务代码和会话结果。见[0.8.0 版本说明](../../r2r/docs/developer/changes-0.8.0.md)、[常见问题与排障](system/troubleshooting.md)和[测试与调试](primitives/testing-and-debugging.md)。

## 文档约定与贡献入口

执行命令前，先按安装方式进入各章指定的工作目录。源码示例使用完整工作区 `r2r/` 下的 `build-e2e/bin/`，Runtime ZIP 则使用包内 `bin/`，其启动方法见包根目录的 `QUICK_START.md`。将示例用于实际部署时，请按部署信息替换设备 ID、作者名和文档专用地址。

应用开发所需的原语契约和公共 SDK 入口都可在本手册查阅。需要了解架构或维护发行包时，可从总索引进入相应资料。外部规划 Sidecar 以及既有 Operation 或 Workflow 项目另有接入文档，见[文档索引](../README.md)、[LLM 规划层](llm-agent/README.md)和[扩展编排接口](system/workflows.md)。
