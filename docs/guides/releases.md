# 发行构建与核验

## 固定源码

`0.8.0-rc` 的 `main` 分支包含工作区、运行时与 SDK。运行时版本为 `0.8.0`。复现发行版本时，检出公告中的提交或标签，在仓库根目录执行：

```bash
git rev-parse HEAD
git show HEAD:r2r/VERSION
git status --short
```

工作树应干净。归档只读取已提交内容。源码来源记录中的 `workspace_commit` 和 `runtime_commit`、Runtime ZIP 的 `workspace_commit` 和 `source_commit` 均指向这一个提交。下文是完整发行的构建要求，不代表源码候选版已提供全部二进制附件。

## 构建和测试

准备[平台依赖](../../r2r/README.zh.md#构建)、[打包依赖及目标架构 Cargo 材料](../../r2r/packaging/README.md)，在每个目标架构上执行门禁：

```bash
bash scripts/release_gate.sh
```

默认执行公开源码、文档、工作区回归、原生构建、CTest 和 Studio 检查。ROS 检查需要对应环境并设置 `R2R_RELEASE_ROS=1`；二进制打包使用 `R2R_RELEASE_PACKAGE=1`，同时提供 `R2R_CARGO_MATERIALS`。各架构使用独立构建和输出目录。门禁开关与依赖见[打包说明](../../r2r/packaging/README.md#080-release-gate-and-persistent-builds)。

从固定提交生成完整源码归档和 SDK wheel：

```bash
python3 scripts/build_source_release.py --output artifacts/releases
python3 -m pip wheel --no-deps ./r2r/python_sdk -w artifacts/releases
```

将两个架构的 Runtime ZIP 放入同一发行目录。使用新目录解压实际发行 ZIP，在隔离环境执行 `setup.sh`、快速上手和综合迎宾回归；探针用法见[离线验证](../../r2r/packaging/README.md#relocation-and-offline-verification)。保存测试输出及其环境说明。

## 发行物对应关系

发行目录应包含：

- `r2r-0.8.0-source.tar.gz` 及其 `.tar.gz.json` 来源记录。
- `r2r-0.8.0-linux-x86_64.zip` 和 `r2r-0.8.0-linux-aarch64.zip`，以及各自的 `.zip.sha256`。
- `r2r_sdk-0.8.0-py3-none-any.whl`。

在用于构建的干净工作区执行：

```bash
python3 scripts/verify_release.py artifacts/releases --commit HEAD
```

检查器核对源码归档内容、来源记录、ZIP 的提交和架构、SDK 文件及各发行物完整性，并输出 SHA-256。该结果与实际解压运行的测试记录一同保存。修改源码或文档后，应从新的固定提交重新生成对应发行物。

## 公开获取验证

仅对公开仓库验证匿名克隆，`origin` 应为无凭据 HTTPS 地址。将 `RELEASE_REF` 替换为实际发布的分支或标签：

```bash
python3 scripts/verify_release.py artifacts/releases --commit HEAD --public-ref RELEASE_REF
```

该检查使用无凭据 HTTPS 克隆，禁用交互和调用者的 Git 配置，并核对获取的提交。若远端仍需要登录，应先处理公开读取权限，再记录该发行引用通过公开获取验证。

发行公告列出版本、发行引用、平台范围、校验值、[版本说明](../../r2r/docs/developer/changes-0.8.0.md)、[安装入口](../developer-guide/system/installation.md)和[反馈渠道](../../SECURITY.md#问题反馈)。
