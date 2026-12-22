# 快速上手

完成[安装与升级](system/installation.md)后，先运行发行包自带的加法任务，通过 WebSocket 查询会话，再用交互式工程菜单创建自己的应用。[开发速查指南](quick-reference.md)提供从安装 SDK 到原语实现、任务编排、外部调用及打包重装的完整代码和命令行菜单截图。

## 环境与目录

以下命令均在解压后的 SDK / Runtime 包根目录执行。终端 A 用于运行节点，终端 B 用于操作 CLI；两个终端进入同一包目录。首次安装时，在终端 A 执行：

```bash
./setup.sh
```

`setup.sh` 使用包内 Python 建立 `venv/` 并安装 SDK。后续使用包内的 `./bin/r2r_cli`、`./venv/bin/python` 和 `./run.sh` 即可继续操作。源码开发环境按[源码构建说明](../../r2r/README.zh.md#构建)准备，发行包安装及可选校验见[开发速查指南第 1 章](quick-reference.md#1-安装发行包与-sdk)。

## 启动与任务选择

在终端 A 启动示例节点：

```bash
./run.sh config/quickstart_single.yaml
```

在终端 B 的包根目录设置该节点的令牌文件，再查询状态、列出任务并执行加法任务：

```bash
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_quickstart_sock"
./bin/r2r_cli --locale zh --url ws://127.0.0.1:30928 status
./bin/r2r_cli --locale zh --url ws://127.0.0.1:30928 task list
./bin/r2r_cli --locale zh --url ws://127.0.0.1:30928 run quickstart_add --wait
```

任务完成后，状态为 `COMPLETED`，加法结果为 `5` 或 `5.0`。将返回的会话 ID 填入下面的 `SESSION_ID`，即可查看此次执行：

```bash
./bin/r2r_cli --locale zh --url ws://127.0.0.1:30928 session SESSION_ID
```

## 通过交互式菜单创建工程

完成示例后，在终端 A 按 Ctrl+C 停止节点，再按[开发速查指南第 3 章](quick-reference.md#3-通过脚手架创建工程)创建 `textlab` 工程。终端 B 保持在包根目录，执行：

```bash
./bin/r2r_cli --locale zh project create projects/textlab
```

该命令打开工程配置菜单（menuconfig）。用 ↑/↓ 选择字段，Enter 进入或编辑，按底部提示返回，最后按 s 保存工程。后续通过同一菜单添加能力和任务：

```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

在“能力与原语”中创建普通原语、请求原语和仲裁原语，生成源码后完成实现与本地测试；再进入“任务”，选择模板并配置步骤与数据传递。[第 4～5 章](quick-reference.md#4-创建与测试原语)逐项说明字段填写、生成文件及预期效果，单独的参数式生成命令列在[第 8 章的可选参考](quick-reference.md#8-脚手架参数与生成文件)中。

## 公共 SDK 调用

CLI 验证通过后，可以在应用中通过 `TaskClient` 启动任务，再用 `SessionClient` 等待完成并读取步骤结果。完整示例见[开发速查指南第 7 章](quick-reference.md#7-通过外部接口调用)，其中包含 Python SDK、外部事件和可选的 WebSocket 客户端代码。

## 定义修改与热重载

修改工程中的任务 YAML 后，对运行中的工程节点执行以下命令，再启动新会话验证：

```bash
./bin/r2r_cli --locale zh --url ws://127.0.0.1:30928 task reload
```

已有会话沿用启动时的任务定义；修改原语实现后，重新启动工程节点，让新的 Worker 加载实现。具体操作见[执行任务并检查结果](quick-reference.md#6-执行任务并检查结果)。

## 后续开发

需要梳理原语、任务与会话之间的关系时，阅读[核心概念](concepts.md)；需要继续完成应用交付时，沿[开发速查指南](quick-reference.md)完成 SDK 调用、打包与重新安装。普通调用与共享服务的对照示例见[多任务运行](../../r2r/examples/multi_task_runtime/README.md)。
