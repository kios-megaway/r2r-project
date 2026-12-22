# 工作区结构与公开分发

工作区、运行时和 SDK 使用同一个 Git 仓库。发行时以一个提交固定全部源码与文档。

## 目录职责

| 路径 | 职责 | Git 管理 |
| --- | --- | --- |
| `r2r/` | 独立运行时源码及其示例、配置与测试 | 跟踪源码 |
| `config/` | 可公开的工作区配置模板 | 跟踪模板 |
| `docs/developer-guide/`、`docs/en/developer-guide/` | 当前版本开发者手册 | 跟踪 |
| `docs/architecture/`、`docs/design/`、`docs/reference/` | 可公开的架构、设计与协议资料 | 跟踪，与当前源码同步 |
| `docs/guides/` | 工作区和文档维护规范 | 跟踪 |
| `examples/` | 需要根目录目录布局的集成示例 | 跟踪源码 |
| `scripts/`、`tests/` | 工作区检查、构建辅助和对应回归测试 | 跟踪源码 |
| `.local/` | 实际部署、运行输出、迁移备份 | 忽略 |

`config/` 是根目录唯一的配置模板入口。`r2r/config/` 和各示例自身的 `config/` 是独立项目内部布局，不应跨项目合并。配置内相对路径相对于配置文件所在目录解析，不依赖终端当前工作目录。

## 开发文档

[中文手册](../developer-guide/README.md)和[英文手册](../en/developer-guide/README.md)使用相同的主题路径。提交前同步检查页面、截图和命令示例。

## 配置与本机文件

公开仓库维护通用模板、标准化示例和必要源码，实际部署配置保存在本机。开发时复制 `config/node.example.yaml` 为 `config/node.local.yaml`；文件保持在同一目录时，沿用模板的相对路径。复制到其他目录时，按新位置调整路径。

当前目录中的独立项目、媒体和课程可以继续保留在本机，根级忽略规则将其排除在提交范围之外。虚拟环境、模型、密钥、抓包、数据库和日志也不进入公开提交。

## 分发检查

`python3 scripts/check_public_workspace.py` 检查当前候选文件，`--staged` 检查实际暂存内容；两种模式都覆盖 `r2r/` 下的源码。文档链接与导航由 `python3 scripts/check_developer_docs.py` 检查。可复现的测试方法保留在源码中，测试输出写入 `.local/` 或临时目录。
