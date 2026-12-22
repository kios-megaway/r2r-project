# R2R

[English](README.md) · [简体中文](README.zh.md)

R2R 是面向机器人应用的任务运行时。开发者通过原语实现采集、推理和控制，通过任务连接数据与控制依赖；Daemon 负责调度，Worker 承载 Python 或 Native 原语，节点之间使用 Zenoh 通信。

当前版本为 **0.8.0**（0.7.0 为首个开源分发版本）。普通步骤、常驻服务调用、组合子流程和意图仲裁共享 Task / Session 模型。

## 开发入口

完整工作区中的分主题手册位于 `docs/developer-guide/README.md`（与本运行时源码目录同级的文档树）；独立运行时包中使用包内同路径的手册入口。首次运行、原语、任务、数据、部署、API 与 Studio 分别提供阅读路径。

- [开发者 API 与运行示例](docs/developer/api.md)：能力查询、任务校验、会话、动态输入、资源和实例配置。
- [Python SDK](python_sdk/README.md)：安装与标准库管理客户端。
- [Studio](studio/README.md)：分层任务编辑、配置导出与运行观测。
- [多任务示例](examples/multi_task_runtime/README.md)：同一 Daemon 选择任务和热重载。
- [动态接待示例](examples/reception_arbitration/README.md)：mock 语音、视觉、服务组合、追问和流程切换。
- [资源与配置示例](examples/configurable_resource_service/README.md)：更换模型资源、安全重启和故障修复。
- [贡献与验证](CONTRIBUTING.md)：开发规范和发布前检查。
- [0.8.0 版本说明](docs/developer/changes-0.8.0.md)：动态调度、Stream 副本、状态同步与自动缩容。
- [0.7.5 版本说明](docs/developer/changes-0.7.5.md)：在线调试、运行观测与 Python/C++ 原语接口更新。
- [0.7.0 版本说明](docs/developer/changes-0.7.0.md)：首个开源版本的新增能力与鉴权迁移重点。

应用开发通常使用 `CapabilityClient`、`TaskClient`、`SessionClient`、`ResourceClient`。单个原语实例的配置沿用 `StepClient`，底层 `DaemonClient.call()` 保留扩展入口。

应用开发的连续阅读路径见[开发者手册](../docs/developer-guide/README.md)，创建、测试与编排练习见[应用开发实践](../docs/developer-guide/development-workflow.md)。

## 构建

从仓库根目录先执行 `cd r2r`。以下命令均在该目录运行。

项目使用 C++17 和 CMake。Linux 构建依赖 Eigen3、spdlog、nlohmann-json（≥3.7.3）、yaml-cpp、Boost、websocketpp、Protobuf、gRPC、libwebsockets、OpenSSL、SQLite3、readline 和带开发头文件/共享库的 Python。Ubuntu 22.04 的依赖可按以下步骤安装；与 `packaging/Dockerfile.build` 保持一致：

```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential cmake git ca-certificates curl patch pkg-config zip unzip patchelf \
  libeigen3-dev libspdlog-dev nlohmann-json3-dev libyaml-cpp-dev \
  libboost-system-dev libboost-thread-dev libwebsocketpp-dev \
  protobuf-compiler libprotobuf-dev libgrpc++-dev protobuf-compiler-grpc \
  libwebsockets-dev libssl-dev libsqlite3-dev libreadline-dev \
  python3-dev python3-venv python3-pip
```

CMake 最低版本为 3.16，执行下文的 `ctest --test-dir` 及完整发布门禁需要 CTest ≥3.21。SDK 使用 Python 3.9–3.12。CMake 首次配置通过 FetchContent 获取 pybind11，需要网络或预先提供依赖缓存。

`deps/zenoh-c/include`、`deps/zenoh-cpp/include` 和匹配目标架构的 Zenoh 0.11 库需要准备好。默认库路径为 `deps/zenoh-c/lib/libzenohc.so`；构建其他架构时通过 `R2R_ZENOHC_LIB` 指定匹配库。Python Worker 与 Python 扩展必须使用匹配的 Python ABI。源码归档不携带构建好的 Zenoh 库。先按[Zenoh 补丁构建说明](deps/patches/zenoh-0.11-r2r/README.md)准备 Rust/Cargo 与源码缓存，再构建目标架构的库：

```bash
bash deps/patches/zenoh-0.11-r2r/build.sh "$PWD/artifacts/deps/zenoh-0.11-r2r"
export R2R_ZENOHC_LIB="$PWD/artifacts/deps/zenoh-0.11-r2r/zenoh-c-0.11.0/target/release/libzenohc.so"
```

默认输出为 `artifacts/deps/zenoh-0.11-r2r/zenoh-c-0.11.0/target/release/libzenohc.so`。该脚本不安装输出；下方 CMake 命令读取这里设置的 `R2R_ZENOHC_LIB`。已有经过验证且匹配架构的 Zenoh 0.11 库时，可跳过构建步骤，将该变量设置为已有库的绝对路径。

构建运行时和测试目标：

```bash
python3 -m venv .local/developer
. .local/developer/bin/activate
python -m pip install PyYAML websockets pytest
cmake -S . -B build-e2e -DCMAKE_BUILD_TYPE=Release \
  -DR2R_ZENOHC_LIB="$R2R_ZENOHC_LIB" \
  -DPython3_EXECUTABLE="$(command -v python)" -DPYTHON_EXECUTABLE="$(command -v python)"
cmake --build build-e2e -j 4
python -m pip install ./python_sdk
```

配置前确认 `R2R_ZENOHC_LIB` 指向已准备的库。PyYAML、websockets 和 pytest 是测试依赖，安装在选定的开发环境中。

随后启动 mock 示例：

```bash
build-e2e/bin/r2r_daemon examples/multi_task_runtime/config/node.yaml
```

另开终端，在同一运行时根目录启用开发环境：

```bash
. .local/developer/bin/activate
python examples/developer_api/run_demo.py
python examples/developer_api/run_demo.py --task policy_service
```

两个任务复用同一原语，分别使用普通步骤和 service 调用；期望输出为 3 和 5。新增任务文件后用 `r2r_cli task reload` 加载，正在运行的会话保持原定义。

## 运行约定

任务定义标识为 `task_id`，每次启动返回独立 `session_id`。服务调用仍是任务中的 step。模型和硬件配置通过原语声明的 schema 暴露，暂存配置后显式重启服务实例。

客户端对执行和修改操作只尝试一次。网络超时不表示任务失败或设备停止；取消为协作请求，设备是否停止需要控制器回执。开启 `local_auth` 的部署为管理请求提供令牌，令牌和私有证书应保存在源码目录之外。

## 验证与发布

```bash
cmake --build build-e2e -j 4
ctest --test-dir build-e2e --output-on-failure -R 'developer_api|task_journal|task_management_e2e|arbitration_e2e|step_management_e2e'
python3 packaging/check_developer_release.py --strict
```

SDK wheel 可使用 `python3 -m pip wheel --no-deps ./python_sdk -w dist/developer` 生成。原生运行时分发沿用 `packaging/build_dist.sh`，每个发布架构分别构建和测试。

## 许可证

R2R 原创代码采用 [Apache License 2.0](LICENSE)，版权与声明见 [NOTICE](NOTICE)。第三方组件保留各自许可，详见 [第三方说明](THIRD_PARTY_NOTICES.md)。模型、硬件 SDK 及完整原生分发包按各自依赖许可处理。

0.8.0 的调度升级实现范围、副本状态语义及验证方法见[调度运行时开发进度](docs/developer/scheduling-runtime.md)。

可重入开发与动态设备接入见[分割案例](examples/reentrant_segmentation/README.md)，包含完整原语、任务配置和公开 WebSocket SDK 调用。
