# 工作区验证

从工作区根目录运行：

```bash
python3 scripts/check_public_workspace.py
python3 scripts/check_developer_docs.py
python3 -m unittest discover -s tests -v
```

`test_developer_docs.py` 检查模块文档链接、标题、手册导航及分发模板的检查边界。`test_public_workspace.py` 验证配置模板边界、私钥与令牌识别、环境和产物排除，以及暂存区与工作树不一致时的检查行为。`test_baseline_export.py` 检查公开性能证据的路径与测量值。`test_release_verification.py` 在临时仓库中验证源码归档、双架构 ZIP、wheel 和发布门禁的拒绝条件。工作区检查不启动设备，也不修改实际 Git 暂存区。

[历史问题回归工具](bugreport_050/README.md)保留独立进程、通用配置和最小原语 fixtures，运行需另行提供已构建的运行时；输出写入 `.local/`。使用远程节点时显式提供连接地址和所需认证信息。

运行时、网络、原语、任务及 Studio 的完整测试由 `r2r/` 目录维护，参见[贡献与验证](../r2r/CONTRIBUTING.md)。
