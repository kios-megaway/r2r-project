# 常见问题与排障

先确认正在使用源码构建目录还是 Runtime ZIP，再核对客户端连接的节点。本文中的 `CLI`、`DAEMON` 是当前终端的命令变量，以下示例从对应运行时根目录执行。

源码构建：

```bash
CLI="$PWD/build-e2e/bin/r2r_cli"
DAEMON="$PWD/build-e2e/bin/r2r_daemon"
```

Runtime ZIP：

```bash
CLI="$PWD/bin/r2r_cli"
DAEMON="$PWD/bin/r2r_daemon"
cat VERSION
```

## 安装与启动

| 现象 | 检查方法 | 处理方向 |
| --- | --- | --- |
| `Exec format error` | `uname -m`、`file "$DAEMON"`，ZIP 再查 `VERSION` | 使用匹配架构的发行包；源码构建同时核对 Zenoh 库架构 |
| `GLIBC_x.y not found` | `getconf GNU_LIBC_VERSION` 与包内 `VERSION.glibc_min` | 选择兼容系统或在目标系统基线上重新构建 |
| `libpython` 或其他共享库找不到 | `ldd "$DAEMON"` 及对应 Worker、Python 可执行文件 | 检查包是否完整、解释器与 Worker ABI 是否一致；移动过的安装重建 venv |
| `Runtime startup failed`、`Incomplete R2R package` | 查看报错中的路径，核对 `VERSION`、`ENVIRONMENTS`、`python/` 和 `python_runtime/` | 重新解压完整包；命名环境核对 `python_home` 的小版本与 Worker ABI、`venv_site` 目录 |
| 默认依赖未安装的启动告警或原语报第三方包缺失 | 检查 `venv/lib/python<默认版本>/site-packages`，在对应环境执行导入 | 首次执行 `setup.sh`；应用依赖安装到对应环境。Daemon 可以在仅用原生或命名环境的部署中继续启动 |
| pip 报 `externally-managed-environment` | 确认是否在系统 Python 上直接安装 | 为源码开发或客户端创建 venv，见[安装与升级](installation.md) |
| CMake 找不到 Python 开发组件 | 检查选定解释器、头文件和共享库的小版本 | 安装对应开发包；同时设置 `Python3_EXECUTABLE` 和 `PYTHON_EXECUTABLE`，更换 ABI 时使用新构建目录 |
| CMake 下载 pybind11 失败 | 检查网络或已准备的源码缓存 | 为直接 CMake 配置提供 `FETCHCONTENT_SOURCE_DIR_PYBIND11`；发布门禁可用 `R2R_PYBIND11_SOURCE` |
| Studio Bridge 缺少 `websockets` | 在运行 Bridge 的解释器中执行 `python -c 'import websockets'` | 在该环境单独安装 `websockets`，见 [Studio 启动](../../../r2r/studio/RUNTIME.md#启动) |

排查源码配置时，将示例中的路径替换为实际节点配置，先用 `doctor` 检查部署环境，再用 `lint` 检查能力、原语和任务定义。

```bash
"$CLI" doctor --config examples/multi_task_runtime/config/node.yaml
"$CLI" lint --config examples/multi_task_runtime/config/node.yaml
```

如果离线检查通过，但 Daemon 的运行结果仍异常，可结合下文的 Worker 加载或客户端连接现象继续定位。

## OpenVINO GPU 枚举与系统运行库

如果同一台机器在系统环境中能枚举 OpenVINO GPU，而 R2R Worker 的枚举结果为 CPU，可先检查该 Worker 实际加载的 C++ 库。将下面的 `WORKER_PID` 换为执行推理的 Worker 进程号：

```bash
WORKER_PID=12345
awk '/libstdc[+][+]|libgcc_s/ {print $NF}' "/proc/$WORKER_PID/maps" | sort -u
```

包内 `libstdc++.so.6` 可能优先于系统库加载，而 GPU 插件或驱动需要系统运行库提供的符号。在已交付的 0.7.5 x86_64 ZIP 中，可按下面方式验证预加载系统库后的行为：

```bash
LD_PRELOAD=/usr/lib/x86_64-linux-gnu/libstdc++.so.6 ./run.sh <节点配置>
```

先停止旧 Daemon，再用上面的命令启动，让新建的 Worker 继承该进程的加载环境。随后在实际推理原语中检查 `openvino.Core().available_devices`，枚举到 GPU 后再验证 GPU 模型编译和推理。由于 `venv/bin/python` 和 Worker 分别使用各自进程的加载环境，验收应以实际 Worker 的结果为准。修改环境变量后，需要重启 Daemon 和 Worker 才会生效。

预加载路径应与目标机器的架构和实际库位置匹配。如果遇到 `GCC_* not found`，还应核对配套 `libgcc_s.so.1` 的版本和来源。后续发行包的自动策略会一并检查两者，兼容性不足时沿用包内库。见[自动库选择策略](installation.md#gpu-驱动与-c-运行库)。

## 连接与任务

| 现象 | 检查方法 | 处理方向 |
| --- | --- | --- |
| Socket 不存在或连接被拒绝 | 查看 Daemon 日志与节点配置的 `daemon.socket_path` | 等待节点就绪；在 CLI 显式指定同一路径，不删除其他节点正在使用的 Socket |
| 状态正常但找不到任务 | 对同一 Socket 执行 `task list` | 核对 `tasks.config_path`，再执行 `task reload`；相对路径以节点配置所在目录为基准 |
| 鉴权失败 | 核对节点 `local_auth` 和客户端令牌来源 | 使用该部署分发的有效令牌；SDK 通过 `token` 参数传入，CLI 方式见[安全与分组](security-and-grouping.md) |
| `Primitive not found`、竞价失败或 Worker 启动失败 | 执行 `lint`，检查原语目录、Manifest 能力 ID、Python ABI 和环境声明 | 先修复发现与环境问题，再检查业务参数，详见[原语测试与调试](../primitives/testing-and-debugging.md) |
| 服务等待或无法取得 Worker | 查看会话事件、服务实例与池配置 | 核对所有环境的 Worker 总预算，给内部有限步骤预留容量，见[Python 环境](environments.md#worker-扩缩与亲和性) |
| 管理请求超时或取消后设备仍运动 | 按原 `session_id` 查询会话和设备控制器回执 | 查询已有执行的结果；结合调用身份处理结果不明和协作取消 |

多任务示例的明确连接方式：

```bash
"$CLI" --socket /tmp/r2r_multitask.sock status
"$CLI" --socket /tmp/r2r_multitask.sock task list
"$CLI" --socket /tmp/r2r_multitask.sock session SESSION_ID
```

取得任务启动返回的会话 ID 后，将其填入查询命令，核对终态和业务输出。如果服务或仲裁任务会持续运行，则查看活动结果，再按应用流程取消该会话。

## 反馈问题

公开问题中提供发行版本或两个仓库的提交、CPU 架构、系统与 glibc、Python 版本、使用的启动方式、最小配置、复现命令，以及相关会话的失败事件。日志应覆盖从启动到错误发生的过程；源码编译失败时提供 CMake 的首个错误及选定的 Python、Zenoh 路径。

上传前去除令牌、密钥、实际设备地址和业务数据。安全问题使用[安全说明](../../../SECURITY.md#问题反馈)中的联系渠道。公开测试结果需说明架构和环境；涉及真实设备的故障另附控制器回执与停止状态。
