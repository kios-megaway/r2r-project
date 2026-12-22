# R2R

[English](README.en.md) · [简体中文](README.zh.md)

R2R（Robot-to-Robot）是面向机器人应用的分布式任务运行时。开发者用原语实现采集、推理和控制，用 Task 连接数据与控制依赖；Daemon 负责能力发现与调度，Python 或 Native Worker 执行原语，节点之间使用 Zenoh 通信。

当前版本为 **0.8.0**。R2R 原创代码采用 [Apache License 2.0](LICENSE)，第三方组件保留各自许可，详见[第三方说明](r2r/THIRD_PARTY_NOTICES.md)和[版本说明](r2r/docs/developer/changes-0.8.0.md)。

## 代码获取

从 [GitHub 仓库](https://github.com/kios-megaway/r2r-project) 克隆 **0.8.0 候选版源码**：

```bash
git clone --branch main https://github.com/kios-megaway/r2r-project.git 0.8.0-rc
cd 0.8.0-rc
cat r2r/VERSION
```

本仓库以独立快照起步，运行时和 SDK 直接保存在 `r2r/`，无需初始化子模块。原 Gitee `V0.8.0` 分支继续独立维护。运行时版本号仍为 `0.8.0`，复现构建请固定提交或标签，见[发行核验](docs/guides/releases.md)。

源码不含 Runtime ZIP 或预编译 Zenoh 库。请先参考[源码构建](r2r/README.zh.md#构建)，新调度功能见[副本调度指南](r2r/docs/developer/scheduling-runtime.md)。

## 开发入口

首次开发可直接跟随[开发速查指南](docs/developer-guide/quick-reference.md)，在一篇文档中完成发行包安装、工程创建、原语与任务开发、CLI/SDK 调用和打包后重新安装。指南提供完整代码、预期结果和命令行脚手架截图。按主题深入时，从[开发者手册](docs/developer-guide/README.md)进入以下流程：

[安装环境](docs/developer-guide/system/installation.md) → [运行示例](docs/developer-guide/getting-started.md) → [实现原语与编排任务](docs/developer-guide/development-workflow.md) → [接入数据](docs/developer-guide/data-communication/README.md)与[应用](docs/developer-guide/api/README.md) → [测试交付](docs/developer-guide/deployment.md)。

已有项目可按[示例导航](docs/developer-guide/examples.md)选择场景，遇到故障时进入[常见问题与排障](docs/developer-guide/system/troubleshooting.md)。运行时贡献者从[源码与构建](r2r/README.zh.md#构建)和[贡献说明](CONTRIBUTING.md)进入；架构、工作区与发行维护资料见[文档索引](docs/README.md)。

## 工作区结构

```text
0.8.0-rc/
├── r2r/                    # 运行时、SDK、Studio、示例和运行时测试
├── config/                 # 工作区配置模板，不保存实际部署配置
├── docs/                   # 开发者手册、架构和设计参考
├── examples/               # 工作区级集成示例；原语示例见 r2r/examples/
├── scripts/                # 文档、公开分发检查和构建辅助工具
├── tests/                  # 工作区结构与公开分发规则的回归测试
└── .local/                 # 本机部署、运行输出及迁移备份，不纳入 Git
```

工作区统一使用 `config/`，不再同时维护根级 `configs/`。示例项目内部的 `config/` 属于该项目；运行时的 `r2r/config/` 属于可独立构建的运行时，二者不互相覆盖。

## 任务开发

一次有限计算可直接绑定原语；需要复用模型或设备时，将支持 `serve()` 的原语声明为 Task 服务，通过步骤发起请求。多个步骤可以封装为公开输入输出的子流程，动态业务按事件和仲裁组织切换与恢复。详见[任务编排](docs/developer-guide/tasks/README.md)。

## 公开分发检查

```bash
python3 scripts/check_public_workspace.py
python3 scripts/check_developer_docs.py
python3 -m unittest discover -s tests -v
python3 r2r/packaging/check_developer_release.py --strict
git diff --check
```

提交内容包括通用配置模板、源码、文档和可复现测试。部署配置、凭据、模型权重及运行输出保存在 `.local/` 或仓库外，具体要求见[贡献说明](CONTRIBUTING.md)与[安全说明](SECURITY.md)。

发行时从同一提交生成源码包、SDK wheel 和两个架构的 Runtime ZIP。使用 `python3 scripts/verify_release.py <发行目录>` 校验源码与发行物的提交对应关系。公开仓库可增加 `--public-ref <分支或标签>`，从无凭据环境克隆并核对同一提交。
