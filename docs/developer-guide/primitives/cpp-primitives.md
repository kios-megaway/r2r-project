# C++ 原语：精简模板、构建与安装

C++ 原语借助独立 SDK 在 Native Worker 子进程中执行。写好使用公开头文件的业务函数后，通过 SDK 宏导出入口，并在包描述中声明一并分发的能力 ID 和契约。

发行包可用 `./r2r` 执行本页的 CLI 命令，源码环境可用 `/path/to/r2r/build/bin/r2r_cli`。除特别说明外，路径均相对应用工程根目录。若创建时省略 `--dir`，脚手架会把源码放入工程配置的 `cpp_primitive_dir` 并登记能力，随后执行 `build` 即可加载。本页的分发示例把源码放在 `src/cpp/`，把安装产物放在 `primitives/cpp/`，便于分别更新开发文件和部署内容。

阅读顺序：[最简模板](#最简模板) → [构建与安装](#构建打包安装) → [节点与任务配置](#包描述与任务配置) → [外部动态库](#外部动态库) → [有状态生命周期](#有状态原语的生命周期) → [mock 实践](#实践外部模型库与批量-mock-推理) → [自动副本与状态同步](#自动副本与状态同步)。

## 最简模板

用已构建的 `r2r_cli`，或分发包的 `r2r` 命令创建：

```bash
r2r new primitive R2R.Example.CppEcho --lang cpp --official --author "R2R Team" --dir ./src/cpp \
  --summary "回显 message" --arg message:string=hello
```

本例通过 `--official` 创建无后缀的官方示例；创建第三方原语时，使用 `--author acme`，CLI 会自动生成 `R2R.Example.CppEcho__acme`，对应目录为 `R2R_Example_CppEcho__acme/`。脚手架生成三个开发文件和一份说明：

```text
src/cpp/R2R_Example_CppEcho/
  primitive.cpp
  r2r_package.yaml
  CMakeLists.txt
  README.md
```

默认无端口的有限模板使用请求处理器，实现后可用于普通任务步骤或共享服务：

```cpp
#include <r2r/primitive.hpp>

class Echo final : public r2r::Primitive {
public:
    r2r::Result serve(const r2r::Json& request, r2r::InvocationContext& ctx) override {
        return {{"echo", request.value("message", ctx.param<std::string>("message", "hello"))}};
    }
};
R2R_EXPORT_PRIMITIVE(Echo)
```

`serve()` 返回业务结果，或用 `ctx.result(...)` 明确指定状态；抛出异常表示失败，错误文本进入任务报告。端口和信号原语仍可使用 `Json execute(Context&)` 与 `R2R_PRIMITIVE(execute)`。`success/message/data` 协议由 Worker 负责；业务结果里的 `success` 字段不会改变任务状态。

`r2r_package.yaml` 是 C++ 原语声明的唯一来源：

```yaml
id: R2R.Example.CppEcho
lang: cpp
version: 1.0.0
author: R2R Team
summary: 回显 message
cost: 0.01
args:
  - name: message
    type: string
    default: hello
inputs: []
outputs: []
waits: []
emits: []
```

`CMakeLists.txt` 只需四行：

```cmake
cmake_minimum_required(VERSION 3.16)
project(CppEcho LANGUAGES CXX)
find_package(R2RPrimitiveSDK CONFIG REQUIRED)
r2r_add_primitive(CppEcho SOURCES primitive.cpp MANIFEST r2r_package.yaml)
```

原语 ID 从包描述注入导出入口，业务代码不用再写一遍。生成器支持 `--arg`、`--input`、`--output`、`--rpc-input`、`--rpc-output`、`--wait`、`--emit`、`--resident`、`--operation`、`--service`、`--enum`、`--compatible`、`--node-req`、`--version`、`--author`、`--official`、`--cost`，也支持 `--config` 定位和校验后 `--force` 替换。参数默认值与 Python 使用相同的解析规则。复杂业务可以直接编辑 YAML 和源码。

`--resident` 生成带协作取消与空转节流的 `execute()` 循环；`--operation` 使用 `serve()`，由运行时管理常驻请求循环和 READY；`--service` 额外生成 `setup/serve/teardown` 与示例请求、配置及结果契约。三者互斥。请求和有限步骤模板在业务实现前返回失败，持续数据模板等待接入实际数据。能力标记随实际导出方法自动推导。

## 请求处理与共享实例

通过 `r2r new primitive R2R.Example.Model --lang cpp --service --author acme` 生成请求模板。

```cpp
#include <r2r/primitive.hpp>

class Handler final : public r2r::Primitive {
public:
    r2r::Result serve(const r2r::Json& request, r2r::InvocationContext& ctx) override {
        if (ctx.cancelled()) return ctx.result({}, false, "cancelled");
        return {{"value", request.value("value", 1)}};
    }
};
R2R_EXPORT_PRIMITIVE(Handler)
```

在包描述中按需填写 `request_schema`、`result_channels` 与 `config_schema`。同一个 `serve()` 支持有限步骤和共享服务；服务及仲裁能力的协议声明由导出方法自动生成。可以增加 `configure/setup/teardown`，由框架负责托管调用顺序；配置更新通过 `StepClient` 或 Daemon 暂存，重启在当前请求结束后的空闲边界应用。

`InvocationContext` 提供 `invocation_id/parent_id/batch_id`、`activation`、`device_grants`、请求级 `cancelled()`、显式 `result()`、checkpoint 和 `stopped()`。`stopped()` 只格式化控制器停止证据。`acquire_exclusive_device()` 在 `setup()` 中获取与 Python 互通的用户级设备锁，托管清理成功后释放；清理失败后 Worker 禁止重新初始化。

C++ 还提供回调式 Topic 订阅、`emit_task_event()` 及 `<r2r/testing.hpp>` 的本地生命周期助手。完整接口和语言差异见 [Python 与 C++ 请求原语](../../../r2r/docs/developer/native-handlers.md)。

构建成功并通过独立 Worker 探测后，CLI 将 `lib/` 和 `native-build.json` 发布回源码包，保留业务源码与资源；配置扫描该目录时即可在启动或重载后使用。分发包仍位于 `build/package/`。`lint` 对构建前的标准源码包检查声明并给出构建提示；完成构建后再进行执行验收。

## 构建、打包、安装

先准备“包描述与任务配置”节的节点与任务配置，再执行安装。`project reload` 用于已有 daemon 加载当前工程；首次运行见该节。

```bash
r2r build ./src/cpp/R2R_Example_CppEcho
r2r pack ./src/cpp/R2R_Example_CppEcho --out ./echo.tar.gz
r2r install ./echo.tar.gz --config ./config/node.yaml
```

`build` 调用 CMake，默认在原语目录下的 `build/` 编译，产出：

```text
build/package/
  r2r_package.yaml
  native-build.json
  lib/primitive.so
```

构建结束后，CLI 会启动独立 Native Worker，验证库能否加载、ABI 是否一致，以及库中的 ID 是否与清单一致。验证后的二进制包可通过 `pack` 生成 `.tar.gz` 与 `.sha256`，也可直接对 `build/package` 执行 `pack`；原语目录中的 `assets/` 会在构建时复制进包。

`install --config` 使用 `extensions.cpp_primitive_dir`；`--dir DIR` 可以显式覆盖目的目录。已有同名包需加 `--force`。安装先在临时目录检查归档路径、校验和、平台、ABI 和实际库加载，再替换旧包。归档不接受符号链接或硬链接。

Node 的配置示例：

```yaml
extensions:
  cpp_primitive_dir: ../primitives/cpp
  python_primitive_dir: ../primitives/python
  worker_pool_min: 1
  worker_pool_max: 4
```

安装结果位于 `cpp_primitive_dir/R2R_Example_CppEcho/`。自动扫描只发现顶层 `R2R_` 包目录，源码示例目录不参与发现。也可让 `cpp_primitive_dir` 直接指向一个已构建包。

节点 manifest 仍需声明该节点提供 `R2R.Example.CppEcho` 的 capability 和实现/profile；任务 `action` 使用同一 ID。安装原语不会擅自修改节点能力、角色或竞价成本。

构建要求 Linux、C++17 编译器及 CMake >= 3.16。SDK 自带 JSON 头文件，构建依赖集中在公开 SDK 与原语自身使用的库。Native Worker 独立执行 C++ 代码；CLI 打包和解包使用 R2R 已有的 Python 标准库与系统 tar。第三方设备或算法库由原语自己的 CMake 显式声明并配置分发。

源码环境的 SDK 自动出现在 `r2r/build/sdk/`。`r2r build --sdk PREFIX` 或环境变量 `R2R_CPP_SDK` 可指定其他 SDK。分发包在包内提供 `sdk/`，也支持：

```bash
cmake --install r2r/build --prefix /path/to/sdk
cmake -S ./my_primitive -B ./my_primitive/build -DCMAKE_PREFIX_PATH=/path/to/sdk
cmake --build ./my_primitive/build
```

可选构建参数为 `--build-dir DIR`、`--jobs N`、`--cmake FILE`。

## 外部动态库

外部库的链接和随包部署分开声明：

```cmake
find_package(Vendor CONFIG REQUIRED)
r2r_add_primitive(Detector SOURCES primitive.cpp MANIFEST r2r_package.yaml
    LIBRARIES Vendor::Engine
    RUNTIME_LIBRARIES Vendor::Engine Vendor::Support)
```

供应商 CMake 配置不在标准位置时，可通过环境变量 `CMAKE_PREFIX_PATH=/opt/vendor` 运行 `r2r build`，或在自己的 `find_package` 中设置搜索位置。

- `LIBRARIES`：原语编译/链接时的直接依赖，可接受普通 CMake 链接项。
- `RUNTIME_LIBRARIES`：需要随原语部署的共享库，必须是 CMake `SHARED` target（也接受 `IMPORTED` target）。显式列出要打包的间接依赖，例如 Engine 依赖 Support 时两者都要列出。SDK 不递归收集整个系统的库。
- 系统或驱动提供的库只需要链接，运行节点上提供兼容版本；不应把节点 GPU 驱动或 glibc 当成普通私有库打包。

构建时 SDK 将指定库复制到 `build/package/lib/`，连同实际文件名和 SONAME 名生成普通文件，因此不依赖归档中的符号链接。`pack/install` 会携带这些文件。旧依赖从声明中移除后，下次构建会清理 SDK 之前管理的对应副本；手工放入的其他文件不在自动清理范围内。

插件的运行时搜索路径包含 `$ORIGIN`，即插件自身所在的目录。非 IMPORTED 的随包库也会用 `$ORIGIN` 作为安装搜索路径。每层动态库都应配置能够找到自身依赖的搜索路径。SDK 不修改 IMPORTED 库的 ELF；供应商预编译库需要已有合适的搜索路径，或在准备随包分发的副本上修正路径。

只有预编译 `.so` 和头文件时，可在原语 CMake 中声明：

```cmake
add_library(VendorEngine SHARED IMPORTED)
set_target_properties(VendorEngine PROPERTIES
    IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/vendor/lib/libengine.so.1.2"
    IMPORTED_SONAME "libengine.so.1"  # 与 readelf -d 的 SONAME 一致
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/vendor/include")
r2r_add_primitive(Detector SOURCES primitive.cpp MANIFEST r2r_package.yaml
    LIBRARIES VendorEngine RUNTIME_LIBRARIES VendorEngine)
```

`RUNTIME_LIBRARIES` 不会隐式为原语增加链接依赖；通过 `dlopen` 加载而不直接链接的库只放在 runtime 列表即可。同一 `lib/` 中的库文件名应唯一；相同文件名对应不同库内容时会报冲突。

构建与安装探测会报告当前加载链中的缺失库、ABI 和系统符号版本不匹配；代码中稍后才 `dlopen` 的可选模块仍需实际业务测试。二进制包需要针对目标 Linux 架构和兼容的系统运行库构建。独立 Native Worker 不会消除供应商 C++ 接口本身的编译器/标准库 ABI 要求。

完整示例见 [外部动态库与 mock 推理](../../../r2r/examples/native_mock_inference/README.md)：原语 → `libmock_engine.so.1` → `libmock_score.so.1`，包含批量任务、模型缓存、RPC Blob 和取消测试。

## 包描述与任务配置

`r2r_package.yaml` 描述原语接口，节点 manifest 声明节点提供的能力，任务文件选择原语并填写参数，三处使用的原语 ID 必须一致。

C++ 与 Python 遵循相同的 [spec 规范](primitive-spec.md)：`id` 使用 `R2R.<段>[.<段>...][__作者]`，每段以 ASCII 字母开头且只含字母数字，可选作者后缀也只含字母数字。`__作者` 后缀可省略，但元数据 `version` 和 `author` 必须是非空白字符串。`summary` 必须是字符串，`args/inputs/outputs/waits/emits` 必须是数组，这些字段均可为空。C++ 还要求 `lang: cpp`，且不使用 Python 命名环境。

旧模板生成的 C++ 清单需补齐 `author`、`waits: []` 和 `emits: []`，再重新构建和打包。仓库中的 Echo 和 mock 推理示例已更新。

脚手架与 Python 一样，默认使用 `version: 0.1.0`，并将作者自动拼接为 `ID__author`，可通过 `--version` 和 `--author` 覆盖默认值。新建第三方原语时，`author` 使用 ASCII 字母数字，并与已有 ID 后缀保持一致；省略作者时，依次读取已有后缀、Git `user.name` 或 `$USER`，自动值不合规时通过 `--author` 指定合规作者。`--official` 用于生成无后缀的官方原语，允许展示作者名称；已有包的运行时作者规则保持兼容。

`r2r build/pack/install` 及包加载都会执行公共校验，拒绝非法 ID、错误字段类型、同类重名、参数默认值类型不匹配和非法端口 `method`。参数类型、端口 `type/method` 遵循通用 [spec 规范](primitive-spec.md)，C++ 包由 Native Worker 执行，`environment` 应省略或留空。`waits/emits` 会保留在目录与 describe 中，可通过脚手架的 `--wait ready:说明` 和 `--emit done:说明` 生成。

应用工程可以按下面的结构组织，开发源码与安装目录分开：

```text
cpp-echo-demo/
  src/cpp/R2R_Example_CppEcho/   # 编辑源码并在这里 build/pack
  config/manifest.yaml
  config/tasks.yaml
  config/node.yaml
  primitives/python/            # 创建空目录即可
  primitives/cpp/               # install 在这里放二进制包
```

先创建 `config/`、`primitives/python/`，再准备以下三个文件，随后执行上节的构建和安装命令。配置中的路径相对 `config/node.yaml` 所在目录解析。

`config/manifest.yaml`：

```yaml
uuid: cpp_echo_demo
morphology: {type: Generic}
capabilities:
  - id: R2R.Example.CppEcho
    implementations:
      - name: native
        profiles:
          - name: default
            quality: 1.0
            costs: {latency: 0.01, compute: 0.01, energy: 0.0}
```

`config/tasks.yaml`：

```yaml
tasks:
  - id: cpp_echo
    type: graph
    steps:
      - step_id: echo
        action: R2R.Example.CppEcho
        params: {message: hello-from-cpp}
```

`config/node.yaml`：

```yaml
node:
  manifest_path: manifest.yaml
network:
  interface_ip: 127.0.0.1
  zenoh: {mode: peer, connect: [], listen_port: 17447}
  visualization: {port: 31928}
tasks:
  config_path: tasks.yaml
  journal_dir: ../sessions
extensions:
  cpp_primitive_dir: ../primitives/cpp
  python_primitive_dir: ../primitives/python
  worker_pool_size: 1
  worker_pool_min: 1
  worker_pool_max: 1
time_sync: {enabled: false}
daemon:
  socket_path: /tmp/r2r_cpp_echo.sock
```

安装完成后先检查，再启动这个工程的 daemon：

```bash
r2r lint --config config/node.yaml
# 分发包使用对应的 bin/r2r_daemon；源码环境使用 /path/to/r2r/build/bin/r2r_daemon。
r2r_daemon config/node.yaml
```

另一个终端在同一工程目录执行：

```bash
r2r --socket /tmp/r2r_cpp_echo.sock list primitives
r2r --socket /tmp/r2r_cpp_echo.sock run cpp_echo --wait
```

使用 `install` 安装原语并在 Manifest 声明能力后，它才可参与任务分配。运行上例时，会话应完成，业务结果为 `{"echo":"hello-from-cpp"}`。

修改保存在 `src/cpp/` 的源码后，依次执行 `build`、`pack` 和 `install --force`，最后用 `r2r --socket /tmp/r2r_cpp_echo.sock project reload` 让当前工程加载新产物。`--force` 的覆盖范围是安装目录。

## 有状态原语的生命周期

只有需要缓存模型、持有设备或执行资源清理的原语才使用类：

```cpp
#include <r2r/primitive.hpp>

class Model final : public r2r::Primitive {
public:
    void init(const r2r::Json& config) override {
        model_path = config.value("model", "default.bin");
        // 在这里加载模型或打开设备。
    }
    r2r::Json execute(r2r::Context& ctx) override {
        return {{"model", model_path}, {"result", 42}};
    }
    void cleanup() override {
        // 关闭设备，停止并 join 自己创建的后台线程。
    }
private:
    std::string model_path;
};

R2R_EXPORT_PRIMITIVE(Model)
```

同一 Worker 串行执行调用并缓存实例，不同并发 Worker 则各自持有实例。首次执行或预热时调用 `init(config)`；后续调用省略初始化配置时保留已有配置，显式提供 `{}` 时使用默认配置。配置变化会先触发旧实例清理，再重新初始化；初始化失败也会尝试清理。

初始化配置放在步骤的 `preload`，执行参数放在 `params`；两者分工不同：

```yaml
steps:
  - step_id: infer
    action: R2R.Example.NativeMockInference
    preload: {model_id: mock-detector-v1, seed: 7, load_delay_ms: 50}
    params: {request_id: first-batch, batch_size: 3, score_threshold: 0.5}
```

后续调用省略 `preload` 时，可以复用该 Worker 已加载的配置；显式提供 `preload: {}` 时，则按默认配置初始化。由于并发调用可能分配到不同实例，且 Worker 回收会释放其资源缓存，业务持久状态应保存在 Worker 之外。

任务步骤的 `preload: {model: ...}` 和 `warmup_task` 走 Native 后端。执行失败由任务报告返回，插件崩溃由进程池回收，后续任务可创建新的 Worker。`cleanup()` 在 Worker 正常退出及清缓存时执行。强制终止进程会跳过清理流程，设备应配置独立的失联保护。

## Context

| API | 用途 |
| --- | --- |
| `ctx.params` / `ctx.param<T>(name, fallback)` | 本次执行参数 |
| `ctx.session_id` / `ctx.step_id` | 当前任务标识 |
| `ctx.cancelled()` | 协作取消检查 |
| `ctx.memory(key, shared, limits)` / `ctx.memory_request(params)` | Daemon 管理的持久化会话历史，范围与并发规则见 [LLM 会话 Memory](memory.md) |
| `ctx.write(port, json)` / `ctx.read(port, timeout_ms)` | JSON/类型化消息；读取返回 `std::optional<Json>` |
| `ctx.write_raw(port, bytes)` / `ctx.read_raw(port, timeout_ms)` | 原始字节，保留完整线上帧 |
| `ctx.input_blob(index)` / `ctx.input_blob(port)` | 本次调用的二进制 Blob |
| `ctx.output_blob(port, bytes, mime)` | 随执行结果返回二进制 Blob |
| `ctx.emit(signal, data)` / `ctx.wait_signal(signal, timeout_ms)` | 当前会话的信号 |

流端口由任务中的 `inputs/outputs` 连接，原语代码只需使用裸端口名，输入、输出可以同名，具体传输由运行时在 SHM 与 Zenoh 之间选择。`read` 在超时或取消时返回空 optional，在端口缺失或编码错误时抛出异常。执行长循环时必须定期检查 `cancelled()`；忽略取消超过配置上限后，Worker 会被终止。

`write` 对结构化消息生成与 Python 兼容的 R2RM JSON 编码帧；`read` 支持 R2RM JSON 和 ROS2 CDR，以及普通 JSON。`read_raw` 保留原始线上字节，适合已有的设备或 ROS 编解码器。当前 `read` 不自动解析 R2RM v2 的内嵌 Blob 引用表；这类帧应使用 `read_raw` 与相应编解码器，或改用 RPC Blob 端口。不要把任意二进制数据交给 JSON `read/write`。

RPC Blob 输入在生产步骤完成后才可用，任务应同时写出端口连接和执行依赖：

```yaml
steps:
  - step_id: produce
    action: R2R.Example.NativeMockInference
    params: {batch_size: 1, return_blob: true}
    outputs: {report: frame_data}
  - step_id: consume
    action: R2R.Example.NativeMockInference
    depends_on: produce
    params: {source: blob, batch_size: 1}
    inputs: {frame: frame_data}
```

对应代码用 `ctx.output_blob("report", bytes)` 和 `ctx.input_blob(std::string("frame"))`。
Stream 任务则按同时运行的步骤数安排 Worker 容量；生产者与消费者都占用执行进程，容量不足时会排队。

任务结束前必须完成本次调用相关的异步工作。`Context` 及其宿主回调的有效期为本次执行期间，后台线程应在调用返回前结束相关访问并释放引用。所有任务创建的可缓存后台线程也属于 Worker 的 CPU 策略范围。

## Worker、更新与诊断

Python 与 Native 共用进程槽位和节点总上限。Native 按包创建按需启动的桶，不为每个已安装包预留一个进程；总容量已满时，可以回收其他后端的空闲 Worker 以换出槽位，不会终止忙碌的任务。实例缓存随 Worker 生命周期复用；需要持久保存的数据应写入独立存储。

CPU 策略在动态库加载/静态构造和初始化前生效，执行后恢复全部线程；恢复失败时退出 Worker，后续执行使用已恢复或新建的 Worker。此机制沿用 Python Worker 的协作式绑核边界。

工程加载先在独立探测进程验证新包，再重建池和能力目录。Native 插件不在 daemon 中 `dlopen`。替换包后执行 `project reload`，新 Worker 加载新库；切到另一个工程后，目录不保留上一工程的包。

`r2r lint` / `r2r doctor` 也会识别 Native 包，并在隔离进程验证加载。常见错误包括：

- `C++ package is not built`：源码目录处于构建前状态；先 build，再 install 到原语目录。
- `incompatible ... build metadata`：架构、平台、SDK ABI 或 ID 不匹配。
- `missing r2r_get_plugin_v1`：动态库缺失新 SDK 的导出入口，需迁移或重新编译。
- `undefined symbol / cannot open shared object`：第三方运行时依赖缺失或版本不兼容。
- `duplicate ... primitive id`：同目录内或 C++/Python 之间存在重复 ID。

旧 `REGISTER_PRIMITIVE` 的顶层 `.so` 保留兼容加载，但仍在 daemon 内执行。检测到这类旧库内容或路径集合发生变化时，工程加载明确要求重启；新项目应使用 SDK 包。

## 实践：外部模型库与批量 mock 推理

[完整示例](../../../r2r/examples/native_mock_inference/README.md) 使用本章的类接口封装独立模型 SDK：

```text
primitive.so → libmock_engine.so.1 → libmock_score.so.1
```

建议按下面顺序阅读：

| 文件 | 观察重点 |
| --- | --- |
| [primitive.cpp](../../../r2r/examples/native_mock_inference/primitive.cpp) | `init` 中创建模型句柄；`execute` 校验并处理批次；`cleanup` 释放资源 |
| [r2r_package.yaml](../../../r2r/examples/native_mock_inference/r2r_package.yaml) | 参数、默认值和 RPC 输入/输出端口 |
| [CMakeLists.txt](../../../r2r/examples/native_mock_inference/CMakeLists.txt) | 直接链接与两层运行时库打包 |
| [tasks.yaml](../../../r2r/examples/native_mock_inference/config/tasks.yaml) | 跨步骤模型复用、Blob 路由及取消任务 |
| [端到端验证](../../../r2r/examples/native_mock_inference/tests/run_e2e.py) | 移走构建目录后的独立运行、错误依赖诊断、配置变化和取消恢复 |

从 `r2r/` 源码根目录运行：

```bash
./build/bin/r2r_cli build examples/native_mock_inference
./build/bin/r2r_cli pack examples/native_mock_inference --out /tmp/native-mock.tar.gz
./build/bin/r2r_cli install /tmp/native-mock.tar.gz \
  --config examples/native_mock_inference/config/node.yaml
./build/bin/r2r_daemon examples/native_mock_inference/config/node.yaml
```

另一个终端执行：

```bash
./build/bin/r2r_cli --socket /tmp/r2r_native_mock.sock run native_mock_batch --wait
./build/bin/r2r_cli --socket /tmp/r2r_native_mock.sock run native_mock_blob --wait
```

`native_mock_batch` 连续执行两批推理后查询统计，在示例固定的单个 Worker 中，`load_id` 保持相同，累计 `requests=2`、`frames=5`。`native_mock_blob` 则通过 `report → frame` 传递二进制数据，并显式依赖生产步骤完成。需要观察取消时，可运行 `native_mock_cancel`，取得 session ID 后执行 `cancel SESSION_ID`。

这些确定性 Mock 展示了外部库调用、批量推理和状态统计。接入真实模型时，可沿用模型句柄与生命周期结构，并根据供应商接口实现推理。

## ROS Topic 与自由发布订阅

Native `Context` 现在提供 `publish/subscribe/receive/unsubscribe` 与 `publish_raw/receive_raw/topic_stats`，通过独立 ROS 桥接进程收发固定 Topic，ROS 依赖由桥接进程管理。用 `ctx.publish("robot/cmd_vel", {{"linear", {{"x", 0.2}}}}, "geometry_msgs/msg/Twist")` 发布结构化消息；订阅后用 `receive(topic, timeout_ms)` 主动读取。完整示例、桥接配置、队列上限、超时和回环边界见 [ROS2 桥接](../../../r2r/ros2/README.md#c-原语)。

该接口与本章 DAG `read/write` 相互独立：自由 Topic 使用跨会话的共享命名空间，DAG 端口登记与端口抓包由 DAG 数据通道管理。订阅在当前 step 结束时清理；`receive(..., -1)` 可响应任务取消，普通接收超时与取消均返回空值。结构化 Topic 使用原生 CDR 编码，支持带 Blob 引用的接收；raw 接口保留完整帧及引用，不自动拉取旁路数据。

不使用 Topic 时不创建相应连接、订阅或后台线程，DAG 热路径保持原有分发顺序。双向桥接的内容摘要、大字节数组的 JSON 转换和 Blob 网络拉取都有实际成本，详细实测及限制见桥接文档。ROS Service/Action 通过 `<r2r/ros.hpp>` 提供双向接口，使用 `ctx.ros_bridge()` 和 `RosProvider`。完整示例、QoS 规则及时间坐标接口见 [ROS 请求与受管数据接口](../../../r2r/ros2/services-actions.md)。

## 验证

从包含 `r2r/` 的工作区根目录运行以下 CTest 命令。`native_primitive_e2e` 覆盖脱离源码树的 SDK 使用、生成模板、构建、归档安装、预热、配置变化、二进制 Blob、全部线程绑核、Python/Native 共享单槽位、崩溃恢复、同路径更新、工程隔离、损坏库拒绝、取消与跨语言流。

```bash
ctest --test-dir r2r/build -R 'native_' --output-on-failure
```

`native_mock_inference_e2e` 覆盖私有/间接动态库、IMPORTED target、模型复用和真实任务路由；`native_message_codec` 覆盖消息类型及编码约束。
编写自己的测试时，应核对业务结果、资源身份和错误响应；判断运行位置可比较返回的 Worker PID 与 daemon PID。
具体测试入口与排错流程见 [测试与调试](testing-and-debugging.md#9-c-原语的测试与调试)。


## 通用资源管理

模型权重、配置文件、设备句柄及连接统一按 [通用资源开发](resources.md) 接入。该章提供 Python/C++ 资源描述、解析器与加载器接口、句柄生命周期、缓存容量和标准开发流程，并配有可运行的双模型切换示例。

资源目录可用 `r2r new resource NAME --source PATH --loader NAME --package-dir <原语包目录>` 创建，生成器同时登记 `assets` 文件清单。命令参数与加载示例见 [资源包脚手架](resources.md#创建资源包脚手架)。

## 自动副本与状态同步

自动副本通过 C ABI 执行编译后的 C++ 业务代码，共用 Python 的调度、Stream 完成确认和状态同步运行时。普通任务继续使用 Native Worker。能力声明、状态接口、帧完成、部署依赖和测试方法见 [C++ 自动副本开发](../../../r2r/docs/developer/native-replicas.md)。

对于图像或 Tensor 等含 `uint8[]` 的 Stream 消息，使用 `ctx.read_packed()` 可将 Python `bytes` 字段保留为 C++ `Json::binary()` 缓冲，再用 `ctx.write()` 写出，从而减少逐元素转换。普通 `ctx.read()` 保留整数数组表示；已有插件继续使用兼容通路。新代码应同时处理 packed 缓冲和旧宿主返回的数组，字段访问、生命周期及用法见 [连续字节读取示例](../../../r2r/docs/developer/native-replicas.md#实现持续数据处理)。
