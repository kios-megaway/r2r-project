# R2R Runtime

R2R 提供机器人节点通信、任务调度和 Harness。包内 `VERSION` 记录发行版本、架构、源码提交及最低 glibc 要求，`ENVIRONMENTS` 记录 Python 运行环境。目标 Linux 使用匹配架构和符合要求的 glibc，Python 与运行库由本包提供。

## 首次运行

解压后在当前包目录执行：

```bash
./setup.sh
./run.sh config/quickstart_single.yaml
```

Daemon 自动识别安装目录，使用包内 Python、SDK 和默认环境依赖；宿主的 Python 路径和用户 site-packages 不会加入 Worker。命名环境按节点配置选择各自的 Python 和依赖。`./run.sh config/quickstart_single.yaml` 使用相同的启动流程；省略配置时，脚本选择 `config/r2r_config.yaml`。直接执行 Daemon 时应传入应用配置，或使用其已保存工程与空态启动方式。

另开终端，在同一目录运行：

```bash
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_quickstart_sock"
./bin/r2r_cli --locale zh --url ws://127.0.0.1:30928 status
./bin/r2r_cli --locale zh --url ws://127.0.0.1:30928 run quickstart_add --wait
# 将 SESSION_ID 替换为上一条命令返回的会话 ID。
./bin/r2r_cli --locale zh --url ws://127.0.0.1:30928 session SESSION_ID
```

该 mock 任务验证 Daemon、Worker 与原语调用。在会话的已完成步骤中查看 `result.sum`，预期为 `5.0`。结束时在 Daemon 终端按 Ctrl+C。两步依赖链示例使用 `config/quickstart_chain.yaml` 和任务 `quickstart_chain`。

管理 WebSocket 默认监听 `127.0.0.1:30928`，管理命令默认要求令牌。CLI 通过上面的令牌文件连接 WebSocket；同一用户的 Python SDK 按 Socket 自动读取 Daemon 生成的凭据。远程访问在节点配置中显式设置 `network.visualization.host`，并向客户端提供令牌。

## 开发与集成

- [开发速查指南](docs/developer-guide/quick-reference.md)：安装 SDK、运行示例、创建工程与原语、编排任务、外部调用和打包后重新安装，附完整代码与命令行脚手架截图。

- [开发手册](docs/developer-guide/README.md)：按准备环境、运行示例、原语、任务、接入和交付顺序阅读。
- [应用开发实践](docs/developer-guide/development-workflow.md)：同一原语的创建、测试、编排、运行与打包。
- [示例导航](docs/developer-guide/examples.md)：按场景和阅读前提选择完整示例。
- [应用测试与交付](docs/developer-guide/deployment.md)：目标环境验证与交付材料。
- [公共 API](docs/developer/api.md)：任务、会话、外部输入输出和资源管理。
- [综合迎宾](examples/comprehensive_reception/README.md)：仲裁、常驻服务、数据源、子流程与外部交互。
- [Schema 驱动仲裁](examples/schema_driven_arbitration/README.md)：调用输入声明与模型仲裁。
- [单文件原语](examples/single_file_primitive/README.md)：创建、打包与安装。
- [平台与发行约定](docs/developer/platform-support.md)：平台、ABI、依赖和部署用途。
- [0.8.0 更新说明](docs/developer/changes-0.8.0.md)。

使用 `./bin/r2r_cli new` 创建开发工程；安装原语包时由包管理器生成版本化目录。任务通过原语标识及版本选择实现。应用专用依赖安装到对应的命名 Python 环境。

## 目录

| 路径 | 内容 |
| --- | --- |
| `bin/`、`lib/` | Daemon、CLI、各 ABI Worker、共享库 |
| `python/<ver>/`、`wheels/<ver>/` | Python 解释器、标准库、离线安装依赖 |
| `python_runtime/`、`sdk/` | Python SDK 与 C++ SDK |
| `bridge/`、`ros2/`、`msgs/` | ROS 桥、ABI 扩展和消息定义 |
| `config/`、`primitives/`、`examples/` | 节点配置、示例原语和完整开发示例 |
| `docs/` | 离线开发文档及引用文件哈希 |
| `licenses/` | 依赖清单、许可证、NOTICE 与依赖源码材料 |

集群部署使用独立生成的证书、私钥和访问令牌。节点安全与网络配置见开发手册。R2R 原创代码采用 Apache-2.0，许可证见 `LICENSE`、`NOTICE` 和 `THIRD_PARTY_NOTICES.md`。
