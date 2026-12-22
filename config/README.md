# 工作区配置模板

本目录是外层工作区唯一的配置入口。模板使用当前运行时字段，不保存本机账户、真实网络地址或部署密钥。运行时独立默认配置位于 `r2r/config/`；带原语的完整示例位于 `r2r/examples/`。

## 本机空节点

从工作区根目录执行：

```bash
cp config/node.example.yaml config/node.local.yaml
r2r/build-e2e/bin/r2r_daemon config/node.local.yaml
```

请先按 [运行时构建说明](../r2r/README.md)生成二进制；构建目录不同时替换命令中的路径。模板加载空 manifest 和空任务集，不执行设备动作。默认通过回环地址进行本机演示；需要严格网络隔离时，结合 Zenoh 发现配置，在隔离网络环境中运行。

模板配置了 `local_auth: true`，管理请求使用 Daemon 生成的本地令牌，接入方法见[安全与分组](../docs/developer-guide/system/security-and-grouping.md)。集群部署时，按目标网络、节点角色和访问控制要求调整配置。

## 路径规则

`node.local.yaml` 留在本目录时，其相对路径与原模板相同。真实项目建议使用 `r2r_cli project create` 生成独立项目，按[多网段通信](../r2r/docs/developer/networking.md)配置拓扑，并生成独立集群凭据。

- `node.example.yaml`：节点模板。
- `manifest.example.yaml`：空能力声明。
- `tasks.example.yaml`：空任务集。
- `*.local.yaml`：个人副本，Git 忽略。
- `.local/`：运行输出与本机资料，Git 忽略。

不要恢复根级 `configs/`、`tasks/` 或 `primitives/` 并行维护另一套公共示例；为新场景在 `r2r/examples/` 中创建完整、可独立验证的项目。
