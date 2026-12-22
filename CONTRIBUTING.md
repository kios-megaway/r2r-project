# 贡献说明

[English](CONTRIBUTING.en.md) · [简体中文](CONTRIBUTING.md)

应用用法在 `docs/developer-guide/` 维护，核心实现与 SDK 在 `r2r/` 目录维护。运行时的代码规范、测试和兼容要求见[运行时贡献说明](r2r/CONTRIBUTING.md)。

## 修改范围

- 工作区配置模板只放在 `config/`；完整示例使用项目自身的 `config/`，路径以配置文件所在目录为基准。
- 原语、任务及硬件适配示例优先放入 `r2r/examples/`；外层 `examples/` 仅保留工作区级集成示例。
- 自动测试代码可以提交，日志、运行报告、数据库、会话、抓包和性能采样原始输出写入 `.local/` 或仓库外。
- 本机部署配置、账户、私钥、访问令牌、真实模型和未授权的设备数据不进入公开仓库。第三方源码及必要依赖保留原始许可和声明。

## 提交方式

在仓库根目录一起提交运行时、SDK、文档和测试。`r2r/` 应始终是普通源码目录。应用开发手册和 CLI 接口变更需同时更新中英文。

## 验证

```bash
python3 scripts/check_public_workspace.py
python3 scripts/check_developer_docs.py
python3 -m unittest discover -s tests -v
python3 r2r/packaging/check_developer_release.py --strict
git diff --check
python3 scripts/check_public_workspace.py --staged
```

检查实际将要提交的内容：

```bash
git diff --cached --stat
git diff --cached --name-only
```

公开分发检查默认同时检查已跟踪且仍存在的文件与未忽略的新文件；`--staged` 直接检查仓库暂存区。提交前运行暂存检查，避免用删除文件或修改忽略规则掩盖已暂存的旧内容。

上述检查不能替代业务回归、人工敏感信息审查或硬件安全验证。贡献按 [Apache License 2.0](LICENSE) 提交，第三方内容按其自身许可处理。
