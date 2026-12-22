# 安装与升级

R2R 0.8.0 的发行材料分为 Runtime ZIP、完整源码和独立 Python SDK wheel。候选版源码不包含预编译附件。按本机要运行任务、修改源码还是连接已有 Daemon，选择下表中的安装材料。

| 用途 | 使用材料 | 本机需要准备 |
| --- | --- | --- |
| 运行已开发的任务或原语 | 对应架构的 Runtime ZIP | Linux、兼容的 glibc、`unzip`，以及应用自身的驱动和依赖 |
| 修改运行时、SDK 或 Studio | 完整工作区源码 | C++17 工具链、CMake、Python 开发包；Studio 另需 Node.js ≥22.12 |
| 从 Python 应用连接已有 Daemon | SDK wheel 或源码中的 `python_sdk/` | Linux、Python 3.9–3.12，以及可访问的管理接口 |

0.8.0 ZIP 的目标 glibc 下限分别为 x86_64 2.35、aarch64 2.30。实际要求以各包的 `VERSION` 为准。

选定安装方式后，请核对目标机器的平台、Python ABI 和 ROS 约定，并按应用依赖准备模型。见[平台与发行约定](../../../r2r/docs/developer/platform-support.md)。运行时安装验证通过后可运行多任务示例，见[快速上手](../getting-started.md)。其他阶段见[手册主页](../README.md)。

## Runtime ZIP

从发行附件中选择 `r2r-0.8.0-linux-x86_64.zip` 或 `r2r-0.8.0-linux-aarch64.zip`，并取得同名 `.zip.sha256` 文件。下面命令以 x86_64 为例，在保存附件的目录执行：

```bash
uname -m
getconf GNU_LIBC_VERSION
sha256sum -c r2r-0.8.0-linux-x86_64.zip.sha256
unzip r2r-0.8.0-linux-x86_64.zip
cd r2r-0.8.0-linux-x86_64
cat VERSION
cat ENVIRONMENTS
./setup.sh
./bin/r2r_daemon config/quickstart_single.yaml
```

解压到最终安装目录后，先将 `VERSION` 中的 `arch` 和 `glibc_min` 与主机架构、glibc 版本核对。确认兼容后执行 `setup.sh`，由脚本使用包内 Python 和离线 wheel 创建默认环境。

Daemon 和 CLI 根据二进制的位置识别安装根目录并设置 `${R2R_ROOT}`，从其他工作目录或经二进制的符号链接启动时同样有效。Daemon 还会设置包内标准库、SDK 和默认环境的依赖路径。默认环境隔离宿主的 `PYTHONHOME`、`PYTHONPATH` 和用户 site-packages，命名环境则按配置读取各自的 `python_home` 和 `venv_site`，使各 Python 版本独立运行。

也可通过 `./run.sh <配置>` 启动。省略配置时，`run.sh` 选择包内 `config/r2r_config.yaml`，直接启动 Daemon 则按原规则恢复已保存的工程或进入空态。

另开终端进入同一个包目录，指定示例节点的令牌文件：

```bash
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_quickstart_sock"
./bin/r2r_cli --url ws://127.0.0.1:30928 status
./bin/r2r_cli --url ws://127.0.0.1:30928 run quickstart_add --wait
```

任务成功后，用返回的会话 ID 替换 `./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID` 中的占位符，在已完成步骤中确认 `result.sum` 为 `5.0`。核对结果后，在 Daemon 终端按 Ctrl+C 结束安装验证。应用开发入口见包内 `QUICK_START.md` 和[开发者手册](../README.md)。

`setup.sh` 会沿用已有 venv，因此移动整个安装目录后，应重新创建默认和命名环境，再按应用依赖清单恢复第三方包。环境迁移与外部 Python 链接见[Python 环境](environments.md)。

## GPU 驱动与 C++ 运行库

R2R 0.8.0 Runtime ZIP 在 daemon、CLI 和 Worker 启动时选择 C++ 运行库。默认 `auto` 策略从当前架构的系统库目录查找 `libstdc++.so.6` 和 `libgcc_s.so.1`，核对其架构与版本符号是否覆盖包内库，再用独立进程检查程序能否完成动态链接。检查通过后重新执行当前程序，让动态加载器使用系统库，Worker 继承这一选择；系统库不满足条件时继续使用包内库。

已交付的 0.7.5 ZIP 采用手动 `LD_PRELOAD` 方式切换系统 C++ 运行库。遇到 OpenVINO GPU 枚举异常时，按[排障中的预加载方法](troubleshooting.md#openvino-gpu-枚举与系统运行库)验证。

通过环境变量选择运行库策略：

| 设置 | 行为 |
| --- | --- |
| `R2R_CXX_RUNTIME=auto` | 默认。优先使用通过兼容检查的系统库，检查失败时使用包内库 |
| `R2R_CXX_RUNTIME=bundled` | 沿用动态加载器原有的库搜索方式 |
| `R2R_CXX_RUNTIME=system` | 要求系统库通过兼容检查，找不到合适的库时启动失败并提示处理方法 |

```bash
R2R_CXX_RUNTIME=system ./run.sh config/quickstart_single.yaml
R2R_CXX_RUNTIME=bundled ./run.sh config/quickstart_single.yaml
```

显式设置的非空 `LD_PRELOAD` 优先保留。自动策略按当前架构寻找系统库；手动预加载时，库路径应匹配目标机器的架构与安装位置。部署前核对 ZIP 的最低 glibc 要求，并安装应用所需的 GPU 驱动。选择完成后，在实际执行推理的 Worker 中检查 OpenVINO 设备枚举，完成 GPU 模型编译与推理验证。

## 源码工作区

源码安装可直接克隆仓库，或解压完整源码归档。`r2r/` 已包含在同一提交内。分支名与发行提交的关系见[发行核验](../../guides/releases.md)。

从完整工作区进入 `r2r/`，按照[运行时构建说明](../../../r2r/README.zh.md#构建)准备系统依赖、Python 开发环境和匹配架构的 Zenoh 库。首次 CMake 配置需要下载固定版本的 pybind11，Zenoh 构建也需要对应的源码和 Cargo 缓存；离线构建前须提前准备这些材料。

源码路径使用 `build-e2e/bin/`，ZIP 使用 `bin/`。二者的配置模板和启动脚本应分别采用各自材料中的路径。源码构建完成后，可以按[多任务运行示例](../../../r2r/examples/multi_task_runtime/README.md)运行 `policy_once` 和 `policy_service`，预期结果分别为 3 和 5。

## 独立 SDK

在 Python 应用目录创建环境。以下命令在保存 SDK wheel 的目录执行：

```bash
python3 -m venv .venv
. .venv/bin/activate
python -m pip install ./r2r_sdk-0.8.0-py3-none-any.whl
python -c 'import r2r; print(r2r.__version__)'
```

预期版本为 `0.8.0`。wheel 的构建和安装需要的依赖由安装方式决定；管理客户端运行时只使用 Python 标准库。Studio Bridge 的 `websockets`、测试使用的 PyYAML，以及相机或模型依赖，应在使用它们的解释器环境中另行安装。

客户端连接示例及鉴权参数见[开发接口](../api/README.md)。

## 升级与恢复

升级前记录现用包的 `VERSION`、应用任务、Manifest、节点配置和原语包版本；保存应用数据、状态文件及依赖清单。令牌、密钥和设备配置继续按部署位置管理。

1. 将新发行包解压到独立目录，保留旧安装及其运行环境。
2. 在新目录创建环境，迁移应用配置、原语包和依赖，并核对配置中的路径及 Python ABI。
3. 阅读对应[版本说明](../../../r2r/docs/developer/changes-0.8.0.md)，执行 `r2r_cli lint --config <节点配置>`，再在隔离环境校验和运行应用任务。
4. 停止旧节点后切换应用流量，确认任务结果、服务重用、外部交互及设备反馈。
5. 需要恢复旧版时停止新节点，使用保留的旧安装；对新版本写入的状态或数据库，先核对格式兼容性，再决定恢复备份。

设备动作是否结束由控制器回执确认。遇到启动、连接或环境错误时，按[常见问题与排障](troubleshooting.md)收集证据。
