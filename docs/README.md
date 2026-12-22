# R2R 文档

[English](en/README.md) · [简体中文](README.md)

应用开发从[开发者手册](developer-guide/README.md)开始。手册按“准备环境 → 运行示例 → 开发原语 → 编排任务 → 接入数据与应用 → 测试部署”组织，每一阶段都给出操作入口与完成条件。

## 应用开发

- [开发速查指南](developer-guide/quick-reference.md)：用同一工程完成安装、开发、运行、外部接入和交付，附完整代码与命令行脚手架截图。

- [安装与升级](developer-guide/system/installation.md)：选择运行材料、准备 Python 环境并验证安装。
- [快速上手](developer-guide/getting-started.md)：运行现成 Mock，取得会话并确认任务结果。
- [应用开发实践](developer-guide/development-workflow.md)：用同一个原语完成实现、测试、编排和打包。
- [示例导航](developer-guide/examples.md)：按场景选择完整示例，再查阅相关专题。
- [应用测试与交付](developer-guide/deployment.md)：验证业务结果、故障路径和目标部署。
- [常见问题与排障](developer-guide/system/troubleshooting.md)：按安装、连接和执行阶段定位问题。

原语、任务、数据、API、Studio 和运行配置的完整参考目录统一放在[开发者手册](developer-guide/README.md#按开发阶段查阅)。

## 运行时贡献与发行维护

| 工作 | 文档 |
| --- | --- |
| 构建与修改运行时 | [源码与构建](../r2r/README.md) · [贡献说明](../CONTRIBUTING.md) |
| 配置副本调度、最新帧采样与自适应交付 | [调度、副本与状态同步](../r2r/docs/developer/scheduling-runtime.md) |
| 了解工作区与运行时 | [工作区结构与公开分发](guides/workspace-layout.md) |
| 核对版本变化 | [0.8.0 版本说明](../r2r/docs/developer/changes-0.8.0.md) |
| 构建并核验发行材料 | [发行构建与核验](guides/releases.md) |
| 更新与检查文档 | [开发文档维护](guides/documentation.md) |
| 复现性能测试 | [性能探针](../r2r/tests/performance/README.md) |

## 架构与协议资料

[architecture](architecture/)介绍信号、Stream 和 Worker 等子系统；[design](design/)保存公开设计决策与模块方案；[reference](reference/)保存补充协议及历史格式资料。这些材料供理解实现和追溯设计使用，具体开发接口以当前手册和源码为准。
