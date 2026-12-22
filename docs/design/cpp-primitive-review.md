# C++ 原语设计、编译与加载审视

本文保留重构前的审视证据与原设计提案。独立 SDK、精简模板、Native Worker、构建/打包/安装和相关修复现已实施；当前用法及边界以 [C++ 原语开发](../developer-guide/primitives/cpp-primitives.md) 为准。

审视范围：`r2r/` 当前工作树，包括外部 C++ 原语接口、独立 CMake 示例、CLI、发布打包、插件加载、工程切换、调度与数据通道。不将原生 ROS2 节点或 Python 扩展模块当作 C++ 原语。

## 1. 结论

当前 C++ 原语提供了一条源码环境下可跑通的 Echo 路径，但缺少面向使用者的开发和分发闭环。问题涉及运行契约，不能仅靠简化 CMake 或补文档解决。

最先需要解决的功能问题是：流通道配置不兼容、插件更新不生效、工程切换保留旧代码、加载失败仍报告成功、预热误走 Python，以及注册 ID 与执行 ID 不一致。

建议的最终方向是：独立 C++ SDK、统一原语包、明确的版本化插件入口、独立 Native Worker。开发者只负责包描述、业务源码和少量标准 CMake；进程、通信、取消和加载由 R2R 管理。

## 2. 当前链路

```text
手写 IPrimitive 子类
  → name / estimate_cost / spec / execute_internal
  → REGISTER_PRIMITIVE 静态构造注册
  → 手写独立 CMake，引用 r2r_core/include
  → 编译 .so，允许保留未解析的运行时符号
  → 手动复制到 extensions.cpp_primitive_dir 的顶层
  → 手工配置 manifest 的 capabilities 和任务 action
  → daemon dlopen(RTLD_NOW | RTLD_GLOBAL)
  → 静态构造修改进程级 PrimitiveFactory
  → 按 manifest 实例化，存入 PrimitiveRegistry
  → 调度器取共享实例，generic_execute 再创建异步线程
  → 在 daemon 内执行
```

`r2r new primitive` 生成 Python 源码；`r2r pack/install` 要求 Python 包结构。C++ 开发者不能沿用现有工具完成同一条链路。

主要入口：

- [C++ 示例](../../r2r/primitives/cpp/example/R2R_Example_CppEcho.cpp)、[示例 CMake](../../r2r/primitives/cpp/example/CMakeLists.txt)。
- [IPrimitive / PrimitiveContext](../../r2r/r2r_core/include/r2r/core/primitives.hpp)。
- [静态注册宏](../../r2r/r2r_core/include/r2r/core/primitive_factory.hpp)、[插件加载器](../../r2r/r2r_core/include/r2r/core/plugin_loader.hpp)。
- [工程加载](../../r2r/r2r_core/src/core/r2r_context.cpp)、[执行注册表](../../r2r/r2r_core/src/core/primitive_registry.cpp)、[能力目录](../../r2r/r2r_core/src/core/primitive_catalog.cpp)。
- [CLI 包工具](../../r2r/r2r_core/src/cli_pack.cpp)、[发布脚本](../../r2r/packaging/build_dist.sh)。

## 3. 已确认的问题

### 3.1 P0：真实流配置在进入业务代码前就失败

调度器生成如下结构：

```json
{
  "__tunnels": {
    "out:data": {
      "type": "shm",
      "topic": "review/topic",
      "direction": "output",
      "primitive_port": "data"
    }
  }
}
```

而 `IPrimitive::generic_execute()` 将每项转换为 `DataTunnelConfig`；`types.hpp:88` 对 `type` 调用 `get<int>()`。当前调度器使用的 `"shm"`、`"websocket"` 都不满足这个要求。

使用真实入口和上述编译产物形状复现，结果为：

```text
normal_execute=1
compiled_tunnel_execute=0
JSON Parse Error: [json.exception.type_error.302] type must be number, but is string
```

即使单独修正类型，端口查找仍有第二处不一致：调度器写入 `out:data` / `in:data`，`PrimitiveContext::open_output("data")` / `open_input("data")` 却直接按裸端口名查同一张表。探针结果：

```text
open_output_data=0 open_output_out_data=1
```

依据：`task_scheduler.cpp:1096,1113`、`primitives.hpp:140`、`types.hpp:87`、`primitives.cpp:15,28`。Python 执行分支已经单独转换方向和端口名，C++ 分支没有对应适配。

另外，当前 C++ 流工厂直接创建 Zenoh 流，不根据 `DataTunnelConfig::type` 选择 SHM；修改 JSON 类型不能自动获得与 Python Worker 一致的传输行为。C++ 与 Python 混合流的编解码、就绪和取消需要另做端到端验证。

### 3.2 P0：替换 .so 并重载，仍执行旧版本

加载器不管理库句柄和代码版本。工程重载只重复 `dlopen`，没有使已加载模块重新初始化的流程。

真实 daemon 复现：

1. 加载 A 工程的 `echo.so`，执行返回 `{"echo":"review"}`。
2. 编译修改后的插件，预期返回 `{"echo":"v2:review"}`。
3. 使用临时文件加原子 rename 替换同一路径的 `echo.so`，避免改写旧映射。
4. 再加载 A 工程，接口报告成功。
5. 再执行仍返回 `{"echo":"review"}`。

这会使开发者无法判断当前运行的是哪次构建。仅增加文件哈希显示也不足以修复实际代码更新。

### 3.3 P0：工程切换保留上一工程的插件

`R2RContext::reload_manifest()` 清理的是 `PrimitiveRegistry`，进程级 `PrimitiveFactory::creators_` 没有清理。能力目录又枚举全部 Factory 注册项。

真实 daemon 复现：A 工程加载 Echo 后，切换到插件目录为空、但声明相同能力的 B 工程。B 的 `list_primitives` 仍包含 Echo，任务也执行成功，返回 A 的结果。

此问题与同路径更新不同：即使新工程根本没有该二进制，也会受到旧工程影响。失败加载也可能因历史注册而被掩盖。

依据：`r2r_context.cpp:164`、`primitive_factory.cpp:11`、`primitive_catalog.cpp:27`。

### 3.4 P0：插件加载失败，工程仍报告加载成功

`PluginLoader::load_plugins()` 返回 `void`；`dlopen` 失败只写日志，不传播失败，也不验证库是否注册了预期原语。

真实 daemon 加载一个包含损坏 `echo.so`、manifest 声明 Echo 的工程，`load_project` 返回 `success: true`，但目录内没有对应 C++ 原语。

`stsa_bidder.cpp:268` 仍从 manifest 判断节点能力，这也使“声明存在”与“实际可执行”脱节。

期望错误至少包含：原语 ID、库路径、加载阶段、底层原因，并使依赖该原语的工程加载失败。可选插件是否允许失败，应由显式配置决定。

### 3.5 P1：C++ 预热被送去 Python import

`warmup_task()` 对本机原语统一调用 `PythonProcessPool::preload_primitive()`，没有按执行后端分流。普通与动态任务的显式 `preload` 也存在同样的问题。

真实 daemon 对可正常执行的 C++ Echo 调用 `warmup_task`，返回失败：

```text
ModuleNotFoundError: No module named 'R2R_Example_CppEcho'
```

依据：`task_scheduler.cpp:1640,1818,2031`。现有 C++ 接口也没有与 Python 等价的 `init(config)` / `cleanup()` 生命周期，因此不能仅将预热改为“返回成功”。

### 3.6 P1：目录 ID 与执行 ID 可以不一致

Factory 允许按 ID 注册 creator，`describe()` 也明确将注册键作为权威 ID；执行注册表却按实例的 `name()` 存储。

探针以 `R2R.Test.Alias` 注册一个 `name()` 为 `R2R.Test.Canonical` 的实现，得到：

```text
catalog_id=R2R.Test.Alias
alias_executable=0
registry_key=R2R.Test.Canonical
```

这说明自描述可以声称原语存在，调度器却无法按该 ID 执行。应建立唯一的 ID 来源；是否支持别名也必须明确。

依据：`primitive_factory.cpp:88`、`r2r_context.cpp:44,55`、`primitive_registry.cpp:8`。

### 3.7 P1：没有独立 SDK 与完整的编译、安装入口

示例直接引用 daemon 内部头文件，间接要求 Eigen、nlohmann/json、spdlog/fmt。其 CMake 没有统一的 SDK target，也不完整声明运行时链接依赖。

本机独立编译示例成功，但 ELF 仍有 `PrimitiveFactory::register_primitive`、`PrimitiveSpec::stub` 及 `fmt::v8` 等未定义符号，依赖宿主进程已加载的库来满足。成功产出 `.so` 并不能证明在目标 R2R 发行包内可以加载。

源码明确要求头文件版本一致，但没有机器可校验的 SDK/插件 ABI 握手。跨边界类型包含 C++ 虚表、STL、`std::function` 和 JSON 对象。

其他缺口：

- 发布脚本打包了 Python 运行时，但没有安装 C++ SDK 头文件与 CMake package 的流程。
- 把示例移到源码树外，默认构建缺少头文件；当前要手工指定 `R2R_CORE_INCLUDE` 并解决系统依赖。
- `r2r pack` 拒绝没有 `__init__.py` 的目录，无法分发 C++ 原语包。
- 扫描器只加载配置目录顶层的 `.so`，与资源、元数据、私有依赖组织成包的结构没有接通。
- 没有统一生成、构建、打包、安装、平台检查、依赖检查和版本诊断的路径。

应把“能使用源码树编译”和“发行版用户能开发原语”作为两个不同的验收场景。

### 3.8 P1：执行与资源生命周期没有明确契约

当前 manifest 中每个 C++ 能力创建一个实例，注册表反复返回相同 `shared_ptr`。并发任务会进入同一个实例；`generic_execute()` 只增加执行线程，没有实例租用或串行保护。

同时缺少统一初始化配置、失败后清理、缓存失效、资源预热和实例重建协议。作者只能在构造函数、首次执行或自己的锁里分散处理。

业务代码在 daemon 内执行，崩溃可终止 daemon；取消只有协作检查，没有通过回收专属 Worker 终止失控原语的机制。超时返回不能保证后台执行已结束。构造、`spec()` 和 CLI 的 `lint/doctor` 加载也会执行插件代码。

依据：`primitive_registry.cpp:13`、`primitives.hpp:114`、`task_scheduler.cpp:3472`、`cli_lint.cpp:258`、`cli_doctor.cpp:318`。

## 4. 建议的使用方式

以下命令和 API 是目标提案，当前 CLI 尚未实现 C++ 对应支持。

```bash
r2r new primitive R2R.Example.CppEcho --lang cpp --package
r2r build ./R2R_Example_CppEcho
r2r pack ./R2R_Example_CppEcho --out echo.tar.gz
r2r install ./echo.tar.gz --config config/node.yaml
```

默认包只要求三类作者文件：

```text
R2R_Example_CppEcho/
  r2r_package.yaml      # ID、语言、版本、参数与端口声明
  primitive.cpp        # 业务实现
  CMakeLists.txt       # 标准 SDK 入口
```

包描述负责唯一 ID 和自描述，避免作者重复填写注册宏、`name()` 和 `spec().id`。节点 manifest 仍负责“该节点提供哪些能力及其实现/成本”，由生成或安装工具辅助更新，不能由扫描库文件擅自发布节点能力。

标准构建入口示意：

```cmake
find_package(R2RPrimitiveSDK CONFIG REQUIRED)
r2r_add_primitive(CppEcho SOURCES primitive.cpp MANIFEST r2r_package.yaml)
```

SDK 负责 C++ 标准、明确的依赖 target、导出入口、链接检查、包内库定位及产物元数据。支持自定义 CMake，以便接入 OpenCV、设备 SDK 等依赖；简单原语不必理解 daemon 的构建体系。

## 5. 建议的运行边界

```text
原语包 → SDK 构建 → 带平台/ABI 元数据的二进制包
  → install 预检并安装
  → 隔离的探测进程验证可加载性、ID 和自描述
  → 工程能力目录
  → 调度器选择 Native Worker
  → Worker 加载包、init、execute、cleanup
```

### 5.1 公开 SDK 与版本化插件入口

对作者提供 C++ 类或函数包装；底层使用版本化 C 入口交接描述、创建、执行和销毁。插件边界不传 STL、JSON C++ 对象、C++ 异常或隐式跨模块内存所有权；缓冲区必须由约定的释放入口或所属分配器管理。

初期只支持明确的 Linux 平台和工具链组合即可，不承诺任意编译器二进制兼容。包元数据区分 SDK ABI、架构、系统运行库要求及第三方动态库依赖。C 入口本身不能消除这些平台约束。

避免继续依靠 `RTLD_GLOBAL` 加静态构造修改 daemon 单例。`dlopen` 本身也可能运行静态构造，所以检查入口不能替代隔离探测。

### 5.2 Native Worker

用户 C++ 代码在独立、无需初始化 CPython 的进程里运行。复用已有 Worker 管理中的协议、取消、进程回收和 CPU 策略，保留语言专属的加载器。

实现时应从 Python 进程池中提取共用进程管理部分，逐步接入，避免复制一套池管理器后长期漂移。Python 与 Native Worker 必须共享节点总容量约束，不能各自拥有一份完整上限。

每个 Worker 同时执行一个原语调用；常驻原语独占执行窗口。`init(config)`、配置变更重建、`execute(context)`、`cleanup()` 形成明确生命周期。不同包的依赖隔离和实例缓存键需要包括包版本/代码代次，不能只按 primitive ID 缓存。

工程重载先完成新包预检；旧执行按既有策略退出，再回收承载旧包的 Worker，使新进程加载新代码。避免把通用 `dlclose` 热卸载作为正确性的前提。

### 5.3 统一 Context 和后端路由

执行、预热、describe 都按明确的 backend 分派。不能再根据“文件不存在”猜语言，更不能将全部原语送往 Python 预热。

作者只看到参数、输入/输出端口、Blob、信号、取消与必要的任务标识。通道方向、内部键、SHM/Zenoh 选择和编解码由运行时适配。元数据不应要求作者读取 `__tunnels` 等内部字段。

Native Worker 建立后，CPU 策略可在插件加载和初始化前应用，并在执行边界恢复。这里是后续复用方向，不表示当前 C++ 已具备上一轮 Python Worker 的绑核保证。

## 6. 建议实施顺序与验收

| 阶段 | 工作范围 | 完成判据 |
| --- | --- | --- |
| 1：修复现有阻塞点 | 统一通道配置与方向；加载失败传播；唯一 ID；后端预热分流；说明旧加载路径的重启要求 | C++ producer → C++ consumer、C++ ↔ Python 流任务可执行；损坏插件明确失败；别名按约定处理；预热不再误 import Python |
| 2：完成开发闭环 | SDK 安装与 CMake target；C++ 生成/构建；统一 pack/install；平台与依赖诊断 | 仅使用发行包、系统编译器和声明的开发依赖，在源码树外完成生成、编译、安装和执行 |
| 3：统一执行边界 | Native Worker、生命周期、包版本路由、工程代次切换和总容量管理 | 原语崩溃不终止 daemon；失控执行可回收；替换包后运行新代码；切换工程没有旧插件；并发状态不串扰 |

阶段 1 的修复不能宣称解决全部热更新问题。安全的过渡行为可以是检测到旧版进程内插件需更新时明确拒绝并要求重启，而不是继续返回“重载成功”。

关键回归场景：

- 当前 Echo 成功路径，结果须以会话结果验证。
- 含方向前缀和字符串传输类型的输入、输出流；同名输入输出端口。
- 缺失库、损坏库、缺依赖、错误架构、错误 ABI、空注册和重复 ID。
- 包更新后结果变化；A → B → A 切换不复用错误的库。
- C++ 预热与正常执行走同一后端和初始化配置。
- 并发调用有明确的实例占用语义，取消与超时后不保留失控执行。
- 同进程内 SDK 包之外的崩溃在专属 Worker 中复现，daemon 保持可服务。
- 从实际发行包开发并运行；覆盖支持的平台，不能仅以本机构建成功作为证明。

## 7. 本轮验证与证据

本轮使用当前源码真实编译示例，并通过独立 socket、随机网络端口、独立状态目录启动测试 daemon；只结束测试自身启动的进程。没有运行旧脚本中的全局 `pkill r2r_daemon`。

结果：

| 检查 | 结果 |
| --- | --- |
| 示例原始独立 CMake 编译 | 成功 |
| 真实 daemon 执行原始 Echo | COMPLETED，返回 `{"echo":"review"}` |
| 损坏 `.so` 的工程加载 | 复现错误报告成功 |
| 切到没有该插件的工程 | 复现仍可发现并执行旧 Echo |
| 原子替换 `.so` 后重载 | 复现继续执行旧版 |
| C++ Echo 的 warmup | 复现 Python ModuleNotFoundError |
| 真实 C++ 入口解析编译器生成的通道配置 | 复现 JSON 类型错误 |
| 带方向前缀的端口查找 | 复现裸端口名无法打开 |
| Factory 别名进入执行注册表 | 复现目录 ID 可见但对应执行项缺失 |
| 将 C++ 目录交给现有 pack | 拒绝，要求 `__init__.py` |

临时证据位于 `/tmp/r2r-cpp-review/`：`probe.py`、`registry_probe.cpp`、构建日志、`registry.log`、`probe-warmup.log`；第二次 daemon 检查的完整响应位于 `run-e6726267/results.json`。这些是本次会话的诊断材料，不是已注册的项目回归测试，也不保证长期保留。

本节为重构前的诊断记录。后续实现与回归测试见 C++ 原语开发文档和 `native_primitive_e2e`。
