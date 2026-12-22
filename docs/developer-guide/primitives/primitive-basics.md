# 原语定义与生命周期

使用脚手架创建原语后，可以沿着发现、实例化和执行的过程检查生成代码，并按要实现的生命周期补齐业务逻辑。创建方式见[脚手架与接口选择](scaffolding.md)，输入与返回字段见 [spec 契约](primitive-spec.md)，更多实现入口见[原语开发](README.md)。

> **通过脚手架创建**：`r2r_cli new primitive` 自动生成文件名、装饰器、spec 和
> `UserPrimitive`，平铺落盘后执行 `py_compile` 语法检查。省略 ID 可进入 menuconfig 式向导，
> 也可通过命令参数一次创建。用法见 [r2r_cli 使用指南 §2](../system/cli.md)，
> 下文说明生成代码的结构与执行过程，便于继续开发。

## 1. 原语的组成

新开发的请求处理原语推荐使用 `serve(request, context)`。同一实现可执行普通步骤，也可作为任务中的共享服务。最小声明仍需完整填写 `summary/args/inputs/outputs/waits/emits` 六字段；未使用的数组显式写为 `[]`。

```python
import r2r

@r2r.primitive(name="R2R.Example.Echo__demo", version="0.1.0", author="demo",
    spec={
        "summary": "回显文本",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "request_schema": {
            "type": "object", "additionalProperties": False,
            "required": ["text"], "properties": {"text": {"type": "string"}},
        },
        "result_channels": [{"name": "text", "type": "string"}],
    })
class Echo(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        return {"text": request["text"]}
```

- 装饰器声明身份和接口，并自动注册模块中的 `UserPrimitive`。单文件可直接使用自动注册；目录包的 `__init__.py` 仍需显式重导出原语类。
- 基类通过同一 `serve()` 入口执行单次请求或维护服务循环。
- 正常返回业务字典；显式失败使用 `context.result(success=False, message="原因")` 或 `r2r.Result.failure("原因")`。业务字典中的 `success` 字段也是业务数据。
- `r2r.Result`、`r2r.PrimitiveResult` 和 `r2r.primitive_result.PrimitiveResult` 指向同一类型。
- 持续采集或自定义执行流程可覆盖 `execute()`，通过 `r2r.is_cancelled()` 协作退出；请求处理函数通过 `context.cancelled()` 检查本次取消。

参数按用途划分，声明的名字及类型由 SDK 校验：

| 声明 | 用途 | 读取方式 |
|---|---|---|
| `config_schema` | 模型、设备、加载选项等实例配置 | `self.config` |
| `request_schema` | 单次调用输入 | `request` |
| `result_channels` | 返回结果的名字和类型 | 返回业务字典 |
| `args` | 既有参数与初始化选项，保留兼容 | `self.params` |

普通步骤的实例配置放在 `params.config`，请求字段放在 `params`；共享服务的配置放在 `services.<id>.params.config`，每次输入放在调用步骤的 `request`。声明 `request_schema` 后，普通调用会将 `args` 中的初始化字段与请求分开；同名字段应只选定一种用途。

生命周期采用 `configure(config)` → `setup()` → `serve()` → `teardown()`。普通步骤处理一次请求后释放资源，共享服务在多次请求之间复用实例。`configure()` 接收已校验的配置，资源在 `setup()` 获取，在 `teardown()` 释放；后者还需要处理初始化进行到一半的情况。

已有 `init(config)/cleanup()` 属于 Worker 缓存实例生命周期，与每次有限调用及共享服务的生命周期不同。新教程中的模型和设备资源优先使用 `setup()/teardown()`；只有需要跨调用缓存且能正确处理重用时，才使用 Worker 层钩子。

### 函数式请求处理

无实例状态的业务也可使用函数，声明仍采用完整 spec，打包时继续离线读取字面量或模块常量：

```python
@r2r.primitive(name="R2R.Example.FunctionEcho__demo", version="0.1.0", author="demo",
    request_handler=True,
    spec={
        "summary": "函数式文本回显",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "request_schema": {
            "type": "object", "additionalProperties": False,
            "required": ["text"], "properties": {"text": {"type": "string"}},
        },
        "result_channels": [{"name": "text", "type": "string"}],
    })
def echo(text: str, *, context=None):
    if context.cancelled():
        return r2r.Result.failure("Cancelled")
    return {"text": text}
```

启用 `request_handler=True` 并声明 `request_schema` 后，函数式原语沿用类式原语的请求校验、结果处理和服务调用路径，并返回业务字典或 `Result`。SDK 在声明时解析一次签名，用 `request_schema.properties` 对齐参数名。如果函数接受 `context` 且 schema 未声明该字段，SDK 会注入上下文。签名可使用普通参数、仅位置或仅关键字参数，声明 `*args/**kwargs` 会触发校验错误。输入类型以 schema 为准，运行时校验原值，Python 类型标注供阅读和编辑器使用。

未设置 `request_handler=True` 的旧函数继续保留原来的有限执行生命周期、类型转换和协议字典返回语义，包括已经声明 `request_schema` 的旧函数。新建请求处理函数显式选择该模式，并完整声明请求与结果接口。

## 2. 命名规则（三处必须一致）

| 层次 | 例子 | 规则 |
|------|------|------|
| 文件名 | `R2R_Sensors_HeadCamera.py` | `R2R_<域>_<动作>.py`，下划线分隔 |
| 类名 | `class R2R_Sensors_HeadCamera` | 与文件名一致（约定，非强制，但强烈建议） |
| 装饰器 name | `name="R2R.Sensors.HeadCamera"` | **点号**分隔，能力目录/manifest/任务里都用这个 |

装饰器 `name` 是权威标识：manifest 的 capability `id`、任务 `action`、
计划校验都使用该标识。文件名和类名采用下划线形式，遵循 Python 模块命名约束。

**作者后缀**：不带后缀的 `R2R.<域>.<动作>` 是官方原语。第三方原语在末尾加 `__作者`，
id 和文件名写法一致，同名的官方原语和各家实现可以装在同一个工程里：

| id | 文件名 / 包目录 |
|---|---|
| `R2R.Vision.Detect` | `R2R_Vision_Detect.py`（官方） |
| `R2R.Vision.Detect__acme` | `R2R_Vision_Detect__acme.py` 或 `R2R_Vision_Detect__acme/` |

任务里写完整 id（`action: "R2R.Vision.Detect__acme"`），不带后缀就是官方实现。
作者后缀位于 ID 末尾，数量为一个，由 ASCII 字母数字组成；Python 和新 SDK C++ 包使用相同 ID 规则，脚手架与运行时都会校验。spec 中的 `author` 元数据仍必填。

CLI 新建原语时默认自动拼接作者后缀，Python 与 C++ 的行为一致：

```bash
r2r new primitive R2R.Perception.Inference --author acme --package --dir primitives/python
```

生成目录为 `R2R_Perception_Inference__acme/`，装饰器 `name` 和包清单 `id` 都是
`R2R.Perception.Inference__acme`，任务使用相同的完整 `action`。
新建第三方原语的 `author` 必须只含 ASCII 字母数字，区分大小写；空格、中文、下划线、
连字符和控制字符均会报错，不会自动删改。ID 已有后缀时不重复拼接，显式 `--author`
必须与后缀一致；未传作者时优先使用已有后缀，否则依次尝试 Git `user.name` 和 `$USER`。
自动取得的作者不合规时，需显式传入 `--author acme`。

创建官方原语使用 `--official`，保留无后缀 ID，例如：

```bash
r2r new primitive R2R.Example.CppEcho --lang cpp --official --author "R2R Team" --dir src/cpp
```

`--official` 与带作者后缀的 ID 互斥。官方原语的 `author` 可填写展示名称，控制字符会被校验拒绝。
已有原语的运行时 spec 与 `edit primitive` 继续支持展示作者，编辑时保留原 ID。

> **命名环境原语**：若原语要跑在特定 Python 版本 / venv，除了放进
> `venvs/<env>/primitives/` 目录（§3），还应在 spec 里声明 `environment: "<env>"`
> 作权威声明。daemon 与 `lint` 会交叉校验「目录」与「spec 声明」一致，防止放错
> 目录。字段用法见 [primitive-spec.md §5.5](primitive-spec.md)，完整机制见
> [命名环境](../system/environments.md)。

## 3. 放置位置：两种形态（单文件 / 包目录）

原语放在**它所属环境的原语目录**里，有两种形态，daemon 都能发现：

1. **单文件**：`<dir>/R2R_A_B.py`（多数原语，简单场景）。
2. **包目录**：`<dir>/R2R_A_B/`，一个目录里含 `__init__.py`（暴露 `UserPrimitive`）
   + 内部模块 + 资源 + 文档。用于代码变复杂、需拆分模块、携带模型权重/配置/数据文件
   的原语。详见 [原语包](#9-原语包folder-based-package)。

到底有哪几个原语目录，取决于配置声明了哪些命名环境：

- **默认环境**（多数原语）：放 `extensions.python_primitive_dir` 指向的目录
  （本仓库是 `r2r/primitives/python/`）。
- **命名环境**（需要不同 Python 版本 / 独立 venv 的原语）：放
  `venvs/<环境名>/primitives/`。daemon 据**所在目录**判定原语属哪个环境
  并路由到对应 worker，详见 [命名环境](../system/environments.md)。

```
r2r/primitives/python/               ← 默认环境
├── R2R_Test_Marker.py               ✓ 单文件形态
├── R2R_Sensors_HeadCamera.py        ✓
├── R2R_Vision_Track/                ✓ 包形态（名为 R2R_* 且含 __init__.py）
│   ├── __init__.py                  ←   暴露 UserPrimitive
│   ├── primitive.py
│   ├── assets/model.bin
│   └── r2r_package.yaml
└── vision/
    └── R2R_Vision_Detect.py         ✗ 普通子目录不含 __init__.py，不被发现

venvs/vision-py311/primitives/       ← 命名环境 "vision-py311"
└── R2R_Vision_Detect.py             ✓ 会被发现（环境 vision-py311）
```

Daemon 逐个扫描**默认目录和每个命名环境目录**，在各目录的顶层识别两类条目：
`R2R_*.py` 文件，以及**名为 `R2R_*` 且含 `__init__.py` 的目录**（包形态）。上例中的
`vision/` 属于普通子目录，扫描到此结束。`venvs/<env>/primitives/` 则是独立的环境发现目录，
放入其中的原语归属对应命名环境。

> 每个原语 ID 对应**一个**环境目录，并在单文件与目录包中选择一种形态。同名冲突时
> daemon 报 `跨环境同名原语冲突`，只保留先扫到的那个。

## 4. 发现与注册（daemon 启动时）

daemon 启动扫描 `python_primitive_dir`，对每个 `.py`：

1. **Factory 发现**：日志 `[Factory] Found Python script: .../R2R_X.py — 将在 worker 进程执行`
   （Python 原语一律在 Worker 子进程执行，不在 daemon 进程内实例化）。
2. **能力激活**：`Capability activated (Python): R2R.X -> [python(1 profiles)]`
   —— 前提是 manifest 里声明了同名 capability。

装饰器如何让 C++ 找到类：`@r2r.primitive` 在装饰时**自动**把 `UserPrimitive` 注入
调用者模块的全局命名空间（`sys._getframe(1).f_globals`），并把 spec 同时挂到你的类和
注入体上。Worker 在 `import` 后即可取得带 spec 的类。原语文件末尾也可显式写
`UserPrimitive = <类>`，用开发者定义的类覆盖自动注入的内部子类。两种方式执行语义一致，
推荐保留显式别名，使类入口清晰可见。

> spec 保存在类属性 `__r2r_spec__` 上，daemon 的 `describe` 直接读取类属性。
> 实例化与设备初始化在执行生命周期中进行。

**多环境扫描**：daemon 依次扫描默认目录与各命名环境的
`venvs/<env>/primitives/` 目录。原语属哪个环境由**它所在的目录**决定
（默认目录 → 默认环境，`venvs/vision-py311/primitives/` → 环境 `vision-py311`），
加载器直接从路径确定环境归属，派发任务时据此将原语路由到对应环境的 Worker 桶。若 spec 里
也写了 `environment`，daemon 会与目录交叉校验，不一致则拒绝加载。见
[命名环境](../system/environments.md)。

### manifest 声明

capability 必须在节点 manifest 里声明，且带 `implementations`，否则节点自评分
为 0、任务分配失败（日志 `Capability declared but not found` 或 `Allocation failed`）：

```yaml
capabilities:
  - id: "R2R.Test.Marker"          # = 装饰器 name
    description: "..."
    implementations:
      - name: "python"
        profiles:
          - name: "default"
            quality: 1.0
            costs: { energy: 0.1, compute: 0.1, latency: 0.1 }
```

## 5. 执行生命周期

原语在 **Worker 子进程**里执行（多进程模式，见 §6）。调度器把步骤派给某个
Worker，Worker 实例化原语并调用基类的 `execute_wrapper(params_json)`，其流程：

1. **解析参数**：`self.params = json.loads(params_json)`。剥离内部键
   `__port_mappings__`（端口→信号名映射，见信号文档）。
2. **建执行上下文**：挂到线程局部 `_current_context`，供流/取消 API 使用。
3. **校验 spec**：`__r2r_spec__` 的六个必需字段 `summary/args/inputs/outputs/
   waits/emits` 必须都在、类型正确（`summary` 是 str，其余是 list），否则
   `RuntimeError`。提取 `emits`/`waits` 声明，自动并入系统信号。
4. **初始化 logger**：`self.logger`（级别可由参数 `log_level` 控制，默认 INFO）。
5. **注入信号路由器**：Worker 模式下挂上 `_signal_router`/`_signal_waiter`。
6. **调用基类执行路径**：请求原语执行配置、初始化、单次 `serve()` 和释放；覆盖 `execute()` 的原语执行自定义逻辑。
7. **收尾**：`PrimitiveResult` 自动转 dict；关闭上下文里注册的流；清理线程局部。

覆盖 `execute()` 时，其返回值推荐使用 `self.create_result(success, message)`（可
`.add_data(k, v)`）。也可直接返回 dict，或返回 `None`（视为成功）。

```python
def execute(self):
    if "target" not in self.params:
        return self.create_result(False, "missing param: target")   # 失败
    result = self.create_result(True, "ok")
    result.add_data("count", 42)
    return result
```

步骤成功/失败由此结果决定，调度器据此自动发 `__success__`/`__failure__` 系统
信号（见信号文档）。

## 6. 多进程 Worker 模型（重要）

R2R 一律在 Worker 子进程执行 Python 原语：daemon fork→exec 出 N 个 Worker
子进程。默认池按节点配置从 `worker_pool_min` 起步并按需扩容；
`worker_pool_size > 0` 或 `R2R_PROCESS_POOL_SIZE` 可指定固定数量，详见[环境与 Worker 池](../system/environments.md#worker-扩缩与亲和性)。原语代码跑在 Worker 里，
不在 daemon 主进程。这带来几个必须知道的事实：

- **Worker 加载 `r2r_core/python_runtime/r2r/` 中的运行时包**，本节介绍该包的执行行为。
  `python_sdk/r2r/` 和 site-packages 中的包分别服务于对应安装与开发环境。
- **Stream/Blob/信号/取消 API 是 Worker 启动时注入基类的**（`r2r_worker_stream.install()`）。
  基类 `base.py` 里同名方法是 daemon 进程内的回退版，Worker 中被注入版覆盖。
- **每个原语独占一个 Worker 直到 `execute()` 返回**。写 `while True:` 不退出会
  永久占住一个 Worker，占满进程池后整池失效 —— 循环必须查 `r2r.is_cancelled()`
  或有明确退出条件（见信号文档「协作式取消」）。
- **原语崩溃**只影响该 Worker，不会带垮 daemon；但崩溃的 Worker 会被回收、
  池容量减一（当前无自动 refork）。

## 7. `PrimitiveResult` 结构

`create_result(success, message)` 返回一个构建器：

```python
r = self.create_result(True, "processed 100 items")
r.add_data("count", 100)         # 链式：r.add_data(...).add_data(...)
r.set_message("new msg")         # 也可后改
return r                          # 框架自动 to_dict()
```

序列化后为 `{"success": bool, "message": str, "data": {...}}`。

## 8. C++（Native Worker）原语

C++ 原语使用独立 SDK，在 Native Worker 中执行。普通原语只需业务函数、一行导出宏、
包描述和四行标准 CMake。完整流程见 [C++ 原语开发](cpp-primitives.md)。

```bash
r2r new primitive R2R.Example.CppEcho --lang cpp --official --author "R2R Team" --dir src/cpp --arg message:string=hello
r2r build src/cpp/R2R_Example_CppEcho
r2r pack src/cpp/R2R_Example_CppEcho --out echo.tar.gz
r2r install echo.tar.gz --config config/node.yaml
```

新 SDK 包通过 `r2r_package.yaml` 声明原语 ID 与 spec；加载、执行、预热均在 Native
Worker 中完成，Python 与 Native 共享节点进程总上限。旧顶层 `.so` 的 `REGISTER_PRIMITIVE`
机制仅保留兼容，修改这类旧库仍需重启 daemon。

## 9. 原语包（folder-based package）

当原语从单个文件长成需要拆分内部模块、携带资源（模型权重/配置/数据）、附文档时，用
**包形态**：一个目录代替一个 `.py` 文件。单文件形态完全不变、向后兼容——包是可选升级。

### 结构

```
R2R_Vision_Track/                 # 目录名 = id 把 '.' 换 '_'，必须 R2R_ 前缀
├── __init__.py                   # 必须：暴露 UserPrimitive
├── primitive.py                  # 主原语类（@r2r.primitive + spec）
├── tracker.py                    # 内部模块，相对导入 from .tracker import ...
├── assets/                       # 随包资源
│   └── model.bin
├── README.md                     # 原语文档
└── r2r_package.yaml              # 包清单（pack/install 校验 + 人读）
```

`__init__.py` 只需再导出主类（loader 只认 `UserPrimitive` 这个名字）：

```python
from .primitive import UserPrimitive
__all__ = ["UserPrimitive"]
```

内部模块用**相对导入**：`from .tracker import Tracker`。命名/发现/spec/执行与单文件
完全一致——模块名都是 `R2R_A_B`，daemon 的 import、describe、派发均无区别。

### 定位包内资源：`self.asset_path()`

包内资源（如 `assets/`）通过基类的 `asset_path()` 相对原语所在目录定位，
使路径解析适应不同的 Worker 启动目录：

```python
def execute(self):
    weights = self.asset_path("assets", "model.bin")   # → <包目录>/assets/model.bin
    data = weights.read_bytes()
    ...
```

`self.package_dir`（`pathlib.Path`）是原语所在目录：单文件形态是原语目录本身，包形态是
包目录。`self.asset_path(*parts)` = `self.package_dir.joinpath(*parts)`。

### 创建、打包、安装

```bash
# 生成包骨架（缺省仍生成单文件；加 --package 才生成包目录）
r2r new primitive R2R.Vision.Track --official --author "R2R Team" --package --summary "多目标跟踪" --dir primitives/python

# 打成可分发归档（.tar.gz + .sha256）
r2r pack primitives/python/R2R_Vision_Track            # 或 r2r pack R2R.Vision.Track --config <conf>

# 目标机安装到原语目录（装完需 daemon reload 才生效）
r2r install R2R_Vision_Track.tar.gz --dir primitives/python
```

`pack` 同时接受单文件路径、目录路径和原语 ID。单文件会在临时目录中封装为含 `__init__.py` 和自动生成清单的标准包，原源码保持不变；目录包会携带内部模块与资源。两种形态使用相同的语法和公共 spec 校验，声明应使用字面量或模块常量，校验期间不会导入业务模块或加载模型。完整示例见[单文件原语](../../../r2r/examples/single_file_primitive/README.md)。

```bash
# 单文件分发，目标机仍使用同一个安装入口。
r2r pack primitives/python/R2R_Example_Text__demo.py --out text.tar.gz
r2r install text.tar.gz --dir primitives/python
# 本机也可直接安装 .py，安装结果同样为目录包。
r2r install /path/to/R2R_Example_Text__demo.py --dir primitives/python
```

- `pack` 检查全部 Python 模块语法、原语 ID 与文件名或目录名、公共 spec，以及已有清单中的身份和资源文件。省略包清单时根据单文件的接口声明自动生成。
- `install` 先在临时目录校验归档路径、条目类型、可选 `.sha256` 边车、代码与契约，再替换目标内容。归档仅接受单一 `R2R_` 目录、普通文件和目录，上限为 10000 个条目及 2 GiB 解压内容。
- 同 ID 的文件或目录默认拒绝覆盖；`--force` 在校验后替换旧形态。新建源码时，即使使用 `--force`，也会拒绝在同目录生成另一种同 ID 形态，迁移时应先整理原源码。
- **依赖不随包走**：`install` 不装第三方库。原语若需 numpy/opencv 等，在目标机 venv
  自行 `./venv/bin/pip install <pkg>`（包代码组织 vs 依赖管理分离）。
- 装完/改完包后，daemon 需 `project reload` 或重启才重新扫描发现（worker 池重建、清
  `sys.modules`）。

> `r2r_package.yaml` 用于 `pack`/`install` 校验与包信息展示。Python 装饰器是接口的权威声明，运行时由 Worker 导入后读取 `__r2r_spec__`，单文件与包形态采用相同方式。

## 下一步

- [primitive-spec.md](primitive-spec.md) — 把 spec 写对
- [signals-and-sync.md](signals-and-sync.md) — 步骤间协调
- [testing-and-debugging.md](testing-and-debugging.md) — 验证你的原语


## 通用资源管理

模型权重、配置文件、设备句柄及连接统一按 [通用资源开发](resources.md) 接入。该章提供 Python/C++ 资源描述、解析器与加载器接口、句柄生命周期、缓存容量和标准开发流程，并配有可运行的双模型切换示例。

资源目录可用 `r2r new resource NAME --source PATH --loader NAME --package-dir <原语包目录>` 创建，生成器同时登记 `assets` 文件清单。命令参数与加载示例见 [资源包脚手架](resources.md#创建资源包脚手架)。

## 服务与在线配置

Python 请求原语可在 `setup()` 中准备模型或设备，在 `serve(request, context)` 中按 `request_schema` 处理输入，并通过 `result_channels` 返回命名结果，最后由 `teardown()` 释放资源。采用基类执行路径时，普通步骤处理一次请求，常驻服务由框架维护请求循环。自行实现 `execute()` 时，也可调用 `execute_once()` 复用请求处理逻辑。

运行中可修改的麦克风、设备选项或资源引用通过 `config_schema` 和 `configure(config)` 暴露。配置先暂存，再由外部接口显式重启实例，开发流程见[实例配置与生命周期](../api/instances.md)。普通与服务任务的对应写法见[服务定义与调用](../tasks/services.md)。
