# 集成测试：客户 SDK 包端到端复现

这个测试模拟**客户拿到打包好的 SDK 后的完整路径**，验证从打包到跑通的整条链路。
它与 `tests/` 下其它测试的根本区别：那些直接用源码树的 `build/bin` 与源码原语，
带着开发机的环境；本测试跑的是**打包产物**，并在**隔离环境**下运行，专门暴露
「只在客户机才出现」的问题。

## 测什么

一条完整的客户路径：

```
打包(build_dist.sh) → 解压到临时目录(模拟客户机) → 叠加环境隔离
  → setup.sh 建 venv(全部离线，来自包内) → 起 daemon
  → 用包内 CLI 跑通内置原语 → 标记文件判据
```

被测对象包括本轮新增的 `r2r_cli` 能力：一次性命令模式、`lint`、`run --wait`、
`--json`。

## 怎么跑

```bash
# 完整：重新打包再测（需先构建 r2r_cli）
cd r2r && cmake --build build --target r2r_cli
bash tests/integration/run_integration_test.sh

# 快速迭代：用现成 tarball，跳过打包
bash tests/integration/run_integration_test.sh --use-existing /path/to/r2r-x.y.z-linux-x86_64.tar.gz

# 成功后保留解压目录（默认成功即清理，失败总保留）
bash tests/integration/run_integration_test.sh --keep
```

前置：打包机需 `patchelf` 与系统 `python3.8`+venv（`build_dist.sh` 会检查并提示）。

## 判据（全部以证据为准）

| 阶段 | 判据 |
|------|------|
| 打包 | 产出 tarball，sha256 自校验通过 |
| 解压 | 包内含 setup.sh / run.sh / r2r |
| setup | venv 建成，`import r2r` 自检通过 |
| lint | 起 daemon **前**静态检查配置通过（不连 daemon） |
| daemon | socket 出现、进程存活 |
| 能力目录 | `list primitives` 含 `R2R.Test.Marker` |
| run --wait | 退出码 0 且输出含 `COMPLETED` |
| **标记文件（金标准）** | Marker 原语写出的 `/tmp/r2r_integration_marker.json` 存在且 `content=integration_ok` —— 证明 Python 原语真的在包内 venv + 包内解释器下执行，而非静默降级 |
| 会话 | `list sessions` 中该任务 status=COMPLETED |

## 为什么要环境隔离

脚本在跑包内 setup/daemon 前，会清掉 `PYTHONPATH`/`LD_LIBRARY_PATH`/`PYTHONHOME`
并置 `PYTHONNOUSERSITE=1`。原因：`packaging/build_dist.sh` 的注释记录了多个真实缺陷
（漏打 websockets、venv 建不出、系统无 python3.8），它们都曾被开发机环境掩盖——
家目录 `~/.local` 里恰好有同名包、系统恰好有 python3.8。隔离后这些缺陷会在本测试里
暴露，而不是等包发到客户机才炸。

> 想确认隔离**确实有区分力**：临时去掉 `PYTHONNOUSERSITE=1`、或在打包脚本里故意漏
> 一个 wheel，本测试应当**失败**。恒绿的测试没有价值。

## 载荷为什么用 R2R.Test.Marker

它零外部依赖（只 `time`/`json`/`os`），执行时写一个标记文件——文件的存在与内容
是最硬的执行证据。fixtures（`fixtures/`）自造一个引用它的最小 manifest + task +
config，完全自包含，不依赖会漂移的默认配置。manifest 用 `id:` 声明 capability
（不是 `name:`），这样 lint 与 STSA 竞价都通过。

## 失败如何排查

脚本失败时**保留解压目录**并打印 `daemon.log` 末尾。常见：

- **打包失败** → 看 `$WORK/build_dist.log`（缺 patchelf / python3.8-venv / SDK）。
- **setup 失败** → 看 `$WORK/setup.log`（wheels 不全、venv 建不出）。
- **daemon 起不来** → 看解压包内 `logs/daemon.log`（路径解析、端口占用）。
- **标记文件没生成但 daemon 说成功** → Python 原语静默降级，多半是绕过 run.sh 或
  包内 python_runtime/venv 有问题。这正是本测试要抓的那类缺陷。

## 目录

```
tests/integration/
├── run_integration_test.sh   # 主编排脚本
├── fixtures/                 # 自包含最小载荷（manifest / tasks / config）
└── README.md                 # 本文档
```

打包产物、解压目录、标记文件都是临时的，不入库（见本目录 .gitignore）。
只有脚本、fixtures、本 README 入仓。
