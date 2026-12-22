# r2r_cli 使用指南

`r2r_cli` 可以在启动 Daemon 前离线检查配置，也可以在 Daemon 运行后连接节点，管理任务并查询会话。日常操作可沿本页命令执行，需要查请求帧和命令全集时再阅读协议参考。见[多任务管理](../tasks/registry.md)和[对外接口](interfaces.md)。

界面语言见[CLI 语言选择](cli-internationalization.md)。使用 `new primitive --kind replica-stage` 和 `new task --service-scheduling` 创建可调度计算阶段，见[副本阶段脚手架](../primitives/scaffolding.md#副本阶段脚手架)。

## 1. 两种使用方式

**一次性命令模式**（推荐，脚本友好）——带参数调用，连接 → 发一条命令 → 打印 → 退出，
退出码随命令成败（成功 0 / 失败 1 / 连接失败 2）：

```bash
r2r_cli status
r2r_cli list tasks
r2r_cli run my_task --wait
```

**交互式 shell**——不带参数进入 REPL，带历史与 Tab 补全，适合手工探索：

补全按光标所在位置选择候选：首词补命令，`list` / `project` / `job` 等补子命令，
`run` / `describe` / `session` 分别补任务名、原语 ID 和会话 ID；支持选项及路径补全。
例如 `list pri<Tab>` → `list primitives`、`project rel<Tab>` → `project reload`、
`run <Tab>` 列出当前工程任务。输入完整命令及空格后会补下一层，不会重新列根命令。
动态名称来自只读 daemon 查询，查询失败或超时则不显示候选；`list_primitives` 不做预热或原语导入。
这是 `r2r>` 内的补全；系统 Bash/Zsh 提示符的补全需由 shell 单独配置。

```bash
$ r2r_cli
r2r> status
r2r> list primitives
r2r> quit
```

两种方式跑的是同一套命令逻辑，行为一致。下文示例用一次性模式书写。

> **连接后端**：`r2r_cli` **默认走 WebSocket**（`ws://127.0.0.1:30928`，端口即 daemon
> config 的 `network.visualization.port`），便于跨机调试。
> - `--url ws://HOST:PORT`：覆盖 WebSocket 端点，连**远端** daemon（如
>   `--url ws://192.0.2.10:30928`）。跨机调试就用它。
> - `--socket PATH`：改走本机 **Unix socket**（如 `/tmp/r2r_daemon.sock`），仅同机可用；
>   同机多 daemon 时用它区分节点。
>
> **全局选项**（任意命令都可带）：
> - `--json`：输出完整 `{success, message, data}` JSON，供脚本用 `jq` 等消费。
>
> 本地命令 `lint` / `doctor` / `new` / `edit` / `env` / `build` / `pack` / `install` 不连 daemon，`--url`/`--socket` 对它们无效；`project load/reload/current` 需要连接 daemon。

### 运行资源监控

```bash
r2r top
r2r top --once --json
r2r top --steps --session SESSION_ID
```

终端中按 `s` 切换 Worker 和步骤，按 `c` 或 `m` 排序，按 `q` 退出。`--node` 可查询指定集群节点，`--gpu` 切换至 GPU 和显存列。Studio 的「运行状态 → 资源监控」使用同一个 `resource_snapshot` 管理接口。打开监控才采集数据，同一节点最多每秒采集一次。

## 2. 生成原语骨架：`new primitive`

默认生成 Python 原语，以下向导和装饰器说明针对 Python。
Python 与 C++ 使用同一套参数解析和契约校验；C++ 通过 `--lang cpp` 生成源码、清单、CMake 和开发说明，详见 [C++ 本地开发命令](#c-原语本地开发命令)。

`new primitive` 按原语契约同步生成文件名、`UserPrimitive` 入口、装饰器与 spec。
文件名由 ID 的点号转为下划线，装饰器 `name` 与 Manifest 的 capability `id` 对应，
spec 的 `id` 由装饰器补齐。生成器先在私有暂存目录校验 Python 语法，通过后再发布目标文件。

新建时默认自动拼接 `ID__author`，并同步文件名、包目录、装饰器 `name` 与包清单 `id`。
`--author acme` 只允许 ASCII 字母数字；已有 ID 后缀须与作者一致，省略作者时优先取后缀，
再取 Git `user.name` 和 `$USER`，不合规会要求显式填写。创建无后缀官方原语使用
`--official`，此时作者可为展示名称。任务的 `action` 应使用生成后输出的完整 ID。

**menuconfig 式向导**（不带 ID 且在终端里运行时自动进入）——方向键移动、Enter 编辑、
`s` 生成、`q` 取消：

```bash
r2r_cli new primitive
```

```
── R2R 新建原语 ──────────────────────────────

  原语 ID        R2R.Vision.Detect
  Cost           0.5
  摘要           检测画面中的物体
  参数           (2) ›
  输入端口       (1) ›
  输出端口       (1) ›
  信号           emit 1 / wait 0 ›
  节点要求       (1) ›
  执行模式       一次性

  ✓ 可生成
  ↑↓ 移动  Enter 编辑  空格 切模式  s 生成  q 取消  ? 帮助
```

进「参数 / 端口 / 信号 / 节点要求」子菜单后可逐条增删改，每个字段单独编辑
（参数含 名/类型/默认/说明/必填/枚举，端口含 名/数据格式/说明/必需，信号含 名/说明）。

**flag 一次性模式**（脚本 / 老手，与向导共用同一个生成器，产出一致）：

```bash
# 最简：一个参数
r2r_cli new primitive R2R.Demo.Hello --author acme --summary "打招呼" \
    --arg who:string=world --dir primitives/python

# 带信号：emit/wait 会写进 spec.emits/waits（execute 里生成配对的收发示例）
r2r_cli new primitive R2R.Sig.Ping --author acme \
    --emit done --wait start --config daemon_config.yaml

# 带数据流端口：生成 get_output_stream/get_input_stream 骨架
r2r_cli new primitive R2R.Stream.Cam --author acme \
    --output frames --arg rate:float=10.0 --dir primitives/python
```

> 生成的 spec 统一包含 `inputs`、`outputs`、`waits` 和 `emits` 四字段，
> 空声明使用 `[]`。无端口与信号的一次性模板使用 `serve()`；数据通信模板在 `execute()` 中生成对应示例代码。

常用选项如下；请求、配置和结果契约可在生成的源码中编辑：

| 选项 | 说明 |
|------|------|
| `--arg NAME:TYPE[=DEFAULT][:SUMMARY]` | 声明参数，可多次；TYPE ∈ string/int/float/bool/array/object/any；`NAME!` 表示必填 |
| `--enum NAME=v1,v2,...` | 给已声明参数附枚举取值 |
| `--input` / `--output NAME[:TYPE][:SUMMARY]` | 声明数据流端口，可多次；TYPE 为数据格式 |
| `--emit` / `--wait NAME[:SUMMARY]` | 声明信号，可多次 |
| `--node-req KEY=VALUE` | 节点要求，可多次（如 `type=VisionSensor`） |
| `--compatible VENDOR[/PRODUCT]` | 适配机型，可多次/逗号分隔；只写厂商 = 该厂商全系，不写 = 不限。调度只派给 manifest `robot` 匹配的节点。见 [compatible](../primitives/primitive-spec.md#12-可选字段compatible适配机型) |
| `--summary` / `--cost` | 摘要 / 成本 0~1 |
| `--resident` | 持续采集/发布，普通协作式 while；兼容旧模板 |
| `--service` | 生成 `setup/serve/teardown`，显式展示配置、请求和命名结果；同一实现支持普通调用与共享服务 |
| `--operation` | 常驻操作：初始化、READY、取请求、单次结果与清理；与 --resident 互斥 |
| `--version VER` / `--author NAME` | 必填元数据；版本默认 `0.1.0`。新建第三方原语的作者只含 ASCII 字母数字，自动生成 `ID__author`；未传时优先取已有后缀，再取 Git `user.name`、`$USER`。写进 spec 和包清单 |
| `--official` | 创建无作者后缀的官方原语，与已有后缀互斥；允许使用不含控制字符的作者展示名称 |
| `--package` | 生成**包形态**（目录 `R2R_A_B/`，含 `__init__.py` + `primitive.py` + `r2r_package.yaml` + README + `assets/`），用于带内部模块/资源/文档的复杂原语；缺省为单文件。见 [原语包](../primitives/primitive-basics.md#9-原语包folder-based-package) |
| `--environment ENV` | 命名环境：spec 写 `environment` 并落盘到 `venvs/ENV/primitives/`（须先 `env create ENV`）。见 [命名环境](environments.md) |
| `--dir DIR` / `--config PATH` | 落盘目录：`--dir` 直接指定，或 `--config` 从 daemon 配置推导 `python_primitive_dir` |
| `--force` | 校验通过后替换生成文件；失败保留原内容，目录包保留自定义文件、资源与清单扩展 |

> 落盘目录优先级：`--dir` > `--environment` > `--config` > 探测。给了 `--environment`
> 时落进 `venvs/<env>/primitives/`（该目录须已由 `env create` 建好），且 spec 会写上
> 与目录一致的 `environment`。

> 生成的 spec 覆盖权威解析器认的全部字段——参数的 `required`/`enum`、端口的
> `type`/`summary`/`required`、信号的 `summary`、`node_requirements`——填错的键不会被
> 静默忽略。int/float 默认值、参数名/端口名/信号名的合法性在生成前就校验。

生成物落进 `primitives/python` 根目录（**平铺**，子目录不会被发现），文件名由 ID
机械派生（`R2R.Vision.Detect` → `R2R_Vision_Detect.py`），并自带 `UserPrimitive`
别名。int/float 默认值在生成前就会校验（不合法直接拒绝，不会产出 import 即崩的文件）。
生成后按提示：填 `serve()` 或所选执行模板里的 TODO → 在 manifest 用 `id:` 声明 → tasks 里
`action:` 引用 → 跑 `lint` 复检（见 §3）。

在已创建工程的任意子目录运行时，默认输出到该工程配置的原语目录，并自动将能力登记进 manifest。`--dir`、`--config` 仍可显式指定输出；工程外生成文件后，需要自行配置加载目录与能力声明。命名环境原语使用 `--environment NAME`；C++ 不使用 Python 命名环境。

参数默认值在生成阶段按声明类型校验。`array/object/any` 支持 JSON 字面量，并兼容 Python 字面量中的 `True/False/None`；不会执行表达式。布尔值接受 `true/false/1/0/yes/no`，浮点数须为有限值。对象和数组内部的冒号不会截断默认值，包含冒号的字符串建议显式引用，例如 `--arg 'endpoint:string="host:7447"'`。无效默认值、成本值、冲突生命周期选项和自依赖会在保存前报错。

普通请求模板提供 `serve()`，持续数据模板使用 `--resident`，请求式常驻操作使用 `--operation`，共享资源服务使用 `--service`。这三种选项互斥。未实现的请求或有限执行模板明确报告失败，不将占位结果作为业务成功。

### 常驻操作模板（2026-09-20）

```bash
# 相机、关节状态等连续数据原语：普通 while，不套请求协议
r2r_cli new primitive R2R.Sensor.Camera --author acme --resident --output frames:bytes --dir primitives/python

# 抓取、导航等按次执行的操作：保留 execute/while，生成 Endpoint 骨架
r2r_cli new primitive R2R.Motion.Pick --author acme --operation --input image:bytes --dir primitives/python
# 可与 --package 组合，primitive.py 使用同一模板
```

省略模式选项、端口和信号时，生成一次性 `serve()`，由基类承接普通调用；带端口或信号的模板保留 `execute()` 示例。`--service` 生成模型生命周期和显式请求契约。TUI 的「执行模式」通过空格/Enter 在一次性、持续采集和常驻操作间切换。
`--operation` 自动写入 resident 和 operation_protocol，生成 `self.operation_endpoint()`、
资源初始化占位、ready、next_request、取消检查、单次结果、finally 清理占位及 UserPrimitive。
不要求 channel 参数或需求入口原语。任务目标由应用的 submit_goal 接口提交。

**未实现的动作默认 `ops.fail(..., "TODO: implement operation")`，不会空跑后返回操作成功。**
初始化占位当前为空资源，作者必须替换成真实初始化再报告 READY，并补真实驱动取消/停止/清理。
Stream 端口保留声明并给出读取/写入注释，不会替用户编造相机、轨迹或假输出。
操作模板生成 Stream 端口；混入 RPC/Blob 端口或 waits/emits 信号时，生成器明确报错并保留用户选项。

### 创建资源包：`new resource`

资源包脚手架统一生成 `resource.json`、资源文件和 Python/C++ 接入说明，离线执行：

```bash
# 打开资源向导（默认独立共享模式）。
r2r_cli new resource

# 创建可直接加载的 JSON 配置骨架。
r2r_cli new resource calibration --kind calibration --dir resources

# 将模型目录嵌入现有原语包，并登记到包清单 assets。
r2r_cli new resource grasp-policy --kind policy --version v2 \
  --source ./models/grasp-policy --loader vla-policy \
  --option 'device="cuda:0"' --cost 8 \
  --package-dir primitives/python/R2R_VLA_Inference__acme

r2r_cli new resource --help
```

`project create/edit` 的可视化主菜单提供“资源包”入口，支持查看共享及嵌入资源、创建新资源。已有参数可用 `new resource NAME --wizard` 预填向导。

独立输出位于 `resources/<NAME>/<VERSION>/`，使用相对描述文件定位的 `bundle://` URI，不同 Python/C++ 原语可读取同一份描述并通过各自管理器使用；工程导出、导入会携带 `resources/`。嵌入模式位于原语包的 `assets/resources/<NAME>/<VERSION>/`。单文件自动计算 `sha256`，目录自动生成文件摘要清单。目录需指定已注册的自定义加载器，内置 `json/bytes` 用于文件。`--force` 只替换身份匹配的目标资源版本，`--dir` 与 `--package-dir` 互斥。

完整参数、独立资源的路径解析、加载器实现和更新流程见 [通用资源开发](../primitives/resources.md#创建资源包脚手架)。

### 2.5 生成任务：`new task`

`new task` 建一个 `<task_id>_tasks.yaml`：**从已有原语里选**、参数按所选原语的
`spec.args` **预填**、步骤依赖用信号名级联。**不连 daemon**——它扫描原语目录并离线
读每个原语的 spec（import 读 `__r2r_spec__`，不实例化）来预填。

**menuconfig 式向导**（终端里不带步骤时进入）：

```bash
r2r_cli new task --primitives-dir primitives/python
```

顶层填任务 ID / 任务名 / 步骤 / 任务模式。默认有限 DAG；也可选择常驻操作。进「步骤」子菜单：`＋ 新增步骤` → 从原语列表选一个
→ 参数自动按 spec.args 填好默认值（可再改）→ 进「依赖 waits」把本步的 wait 信号
连到上游步骤。**依赖支持多上游**：在连接界面里勾选多个上游即可，`←→` 切 AND/OR。

**flag 一次性模式**：

```bash
# 两步链：step2 等 step1
r2r_cli new task --id chain \
    --step s1:R2R.Math.Add --param s1:a=2 --param s1:b=3 \
    --step s2:R2R.Math.Add --param s2:a=10 --wait s2:start=s1 --out-dir config

# 多上游依赖：AND（逗号）/ OR（or: 前缀）
r2r_cli new task --id fanin \
    --step a:R2R.X --step b:R2R.X --step c:R2R.Y \
    --wait c:start=a,b          # c 等 a 且 b（AND）
    # 或 --wait c:start=or:a,b   # c 等 a 或 b（OR）
```

| 选项 | 说明 |
|------|------|
| `--id ID` / `--name TEXT` | 任务 ID（文件名 `<ID>_tasks.yaml`）/ 展示名 |
| `--step ID:ACTION[:ROLE]` | 新增步骤，可多次；ACTION = 原语 id |
| `--param STEP:KEY=VALUE` | 给步骤设参数，可多次 |
| `--wait STEP:WKEY=UP[,UP2…]` | 步骤依赖，可多次；逗号=AND，`or:` 前缀=OR，重复同键追加上游 |
| `--primitives-dir DIR` / `--config PATH` | 扫描已有原语的目录（供选原语） |
| `--out-dir DIR` | 任务文件输出目录（默认 `config/`） |

> 生成的 `waits` 形态与调度器解析一致：单上游 `key: "step"`、多上游 AND `key: [a, b]`、
> 多上游 OR `key: {or: [a, b]}`。语义详见 [任务编排](../tasks/step-graphs.md) §5。

### 简洁操作任务模板

```bash
r2r_cli new task --operations --id pick_pack \
  --step pick:R2R.Motion.Pick --step pack:R2R.Motion.Pack --out-dir config
```

生成 operations.steps 顺序与业务步骤，不生成 roles、waits、channel、入口原语或控制 Stream。
`--param` 仍用于业务参数；与 `--wait`、channel 参数或自定义 role 混用时拒绝生成。
需要相机/关节流与 Milestone 时，在 YAML 中按真实原语端口补充，不根据原语名猜测连接。
脚手架生成任务配置，启动时由 Daemon 验证协议兼容性并等待原语报告 READY。
加载任务后，应用通过 `client.start_task("pick_pack")` 启动，调用 `wait_ready()` 等待就绪，
再通过 `submit_goal()` 显式提交动作目标。完整用法见 [简洁操作任务](../../../r2r/config/resident-operations/SIMPLE_TASKS.md)。

### 2.6 编辑原语 spec：`edit primitive`

`edit primitive` 打开向导编辑一个**已有原语的 spec**（参数/端口/信号/摘要/成本/环境），保存时**只重写 `@r2r.primitive(...)` 装饰器块，`execute()`、`serve()` 及资源钩子正文逐字节保留**。
**不连 daemon**。

```bash
r2r_cli edit primitive primitives/python/R2R_Vision_Detect.py   # 按文件
r2r_cli edit primitive R2R.Vision.Detect --primitives-dir primitives/python  # 按 id
```

进的是与 `new primitive` 同一个向导，预填当前 spec。改完保存后重跑 `py_compile` 校验；
失败则回滚不动原文件。原语 ID 在编辑时保持固定；更换 ID 时通过 `new primitive` 新建，并迁移业务实现。读 spec 需要 Python 解释器（用它 import 原语读 `__r2r_spec__`）。

执行模式在 edit 中只读：精确保留原 resident 和 operation_protocol，包含未识别协议版本；
不会只改模式声明而保留不匹配的 execute 循环。协议、version、author 经预填/重写后不丢失。
要迁移执行模式，请新建对应模板再显式迁移业务实现。包形态可指定包内 primitive.py 编辑。


### 2.7 命名环境：`env`

需要为原语用不同 Python 版本 / venv 时，用 `env` 命令族管理命名环境（**不连 daemon**）：

```bash
r2r_cli env create vision-py311 --python 3.11   # 建 venv + 原语目录
r2r_cli env install vision-py311 numpy          # 装 Python 依赖（pip）
r2r_cli env install-primitive vision-py311 ./R2R_X.py  # 装原语（拷文件）
r2r_cli env list --config daemon_config.yaml    # 列环境状态
r2r_cli env export vision-py311 -o env.tar.gz   # 导出（图形勾选原语）
r2r_cli env import env.tar.gz                    # 导入（跨设备迁移，校验完整性）
```

完整说明（目录即环境、配置、跨设备迁移、限制）见 [命名环境](environments.md)。

### 2.8 分发单个原语包：`pack` / `install`

Python 单文件和目录包共用 `pack/install`。单文件在临时目录中封装为标准目录包并自动生成清单，原 `.py` 保持不变；目录包携带内部模块、资源和文档。打包与安装执行离线语法和公共 spec 校验，不连接 Daemon，也不导入业务模块。声明应使用字面量或模块常量，完整用法见[单文件原语示例](../../../r2r/examples/single_file_primitive/README.md)。

```bash
# 打包：产出 <包名>.tar.gz + .sha256
r2r_cli pack primitives/python/R2R_Example_Text__demo.py --out text.tar.gz
r2r_cli pack primitives/python/R2R_Vision_Track
r2r_cli pack R2R.Vision.Track --config config/r2r_config.yaml --out /tmp/track.tar.gz

# 安装：解到目标原语目录（默认探测 primitives/python，或 --dir/--config 指定）
r2r_cli install track.tar.gz --dir primitives/python
r2r_cli install track.tar.gz --config config/r2r_config.yaml --force   # 覆盖已存在
```

| 命令 | 说明 |
|------|------|
| `pack <原语.py\|包目录\|原语ID>` | 校验 Python 模块语法、spec、身份与资源清单，产出 `.tar.gz` + `.sha256`。`--out` 指定源码目录之外的输出路径，原语 ID 通过 `--dir` 或 `--config` 定位；同 ID 文件与目录并存时拒绝选择 |
| `install <归档.tar.gz\|原语.py>` | 在临时目录校验后安装为标准目录包。`--dir` 或 `--config` 指定目标；同 ID 不同版本自动独立安装，已安装相同目标版本需 `--force`，校验失败保留旧内容 |

同 ID 的不同版本可以安装到同一目录。首次安装保留无后缀路径；其他版本自动存入 `模块名@版本/`，不改变旧任务的默认选择。任务使用 `action: ID@2.0.0` 或 `action: ID` 加 `requires: {version: "2.0.0"}` 选择版本。Python 与 C++ 包遵循相同规则，源码声明中的 ID 保持不变。

```bash
r2r_cli install detect-1.tar.gz --config config/node.yaml
r2r_cli install detect-2.tar.gz --config config/node.yaml
r2r_cli list primitives --warm
r2r_cli describe R2R.Vision.Detect__acme@2.0.0
```

默认打包文件名包含 `@版本`，每个发布版本使用独立归档名；也可用 `--out` 指定。源码可继续在独立开发目录中使用原有文件名，再通过 `install` 汇集各版本。未指定版本的任务沿用无后缀安装，指定但未安装的版本不会回退。

要点：

- **Python 依赖不随包走**：`install` 不装 Python 第三方库。原语若需 numpy/opencv 等，在目标机 venv 里
  自行 `./venv/bin/pip install <pkg>`（见包内 `r2r_package.yaml` 的 `dependencies` 提示）。
- 装完/改完包后，daemon 需 `project reload` 或重启才重新扫描发现（worker 池重建、清
  `sys.modules`）。
- 包结构与 `asset_path` 用法见 [原语包](../primitives/primitive-basics.md#9-原语包folder-based-package)。

### C++ 原语本地开发命令

C++ 包由 `r2r_package.yaml` 的 `lang: cpp` 识别，编译并安装二进制产物，不要求 `__init__.py`。
命令直接在终端执行；以下路径相对应用工程目录：

```bash
r2r_cli new primitive R2R.Example.CppEcho --lang cpp --official --author "R2R Team" --dir src/cpp \
  --summary "回显 message" --arg message:string=hello
r2r_cli build src/cpp/R2R_Example_CppEcho
r2r_cli pack src/cpp/R2R_Example_CppEcho --out /tmp/echo.tar.gz
r2r_cli install /tmp/echo.tar.gz --config config/node.yaml
```

| 命令 | C++ 语义 |
| --- | --- |
| `new primitive ID --lang cpp` | 创建 `primitive.cpp`、包清单和标准 SDK CMake；支持参数/端口/版本选项 |
| `build SOURCE_DIR` | CMake 构建并在独立 Native Worker 中验证；发布到源码包的 `lib/`、`native-build.json`，分发产物位于 `SOURCE_DIR/build/package/` |
| `pack PACKAGE_DIR` | 打包已构建的 C++ 包及显式声明的运行时库；接受源码目录或二进制包目录 |
| `install ARCHIVE --config CONF` | 探测平台、ABI 和依赖，安装到 `cpp_primitive_dir`；不同版本独立保存，覆盖同一目标版本需 `--force` |

`build` 可指定 `--sdk PREFIX`、`--build-dir DIR`、`--jobs N`、`--cmake FILE`。自定义构建目录时，`pack` 也需传同一个 `--build-dir`，或直接打包该目录的 `package/`。
私有 `.so` 在 CMake 的 `RUNTIME_LIBRARIES` 中声明，随包复制；系统运行库由节点部署环境提供。

安装前准备节点配置和 manifest 能力声明。首次启动后，或已有工程重载后，使用普通任务命令验证：

```bash
r2r_cli --socket /tmp/r2r_cpp_echo.sock project reload  # 已加载工程更新后使用
r2r_cli --socket /tmp/r2r_cpp_echo.sock run cpp_echo --wait
```

完整配置、库部署、生命周期与排错见 [C++ 原语开发](../primitives/cpp-primitives.md)。

### 2.9 工程：`project`

一个节点要跑起来，manifest、原语、任务、命名环境本来散落各处，靠 config 里的相对
路径隐式串起来。`project` 把它们收成一个**自包含工程目录** + `project.yaml` 总入口。
工程目录布局：

```
<proj>/
  project.yaml            # 总入口清单（名字/网络/环境清单/各部分路径）
  config/node.yaml        # daemon 配置（相对路径全指向工程内）
  config/manifest.yaml    # 节点 manifest（能力从原语自动登记）
  config/tasks.yaml       # 任务定义
  primitives/python/      # 默认环境原语（平铺 R2R_*.py）
  venvs/<env>/            # 命名环境（env create 就地建）
```

`project` 的子命令分两类：**本地文件操作**（create/edit/export/import/run，**不连
daemon**）与**运行时操作**（load/reload/current，**连 daemon**，见下节）。

#### 2.9.1 本地：创建 / 编辑 / 导出 / 迁移（不连 daemon）

```bash
r2r_cli project create /path/to/proj --name demo   # menuconfig 向导 + 空工程
r2r_cli project create /path/to/proj --robot-name alpha --vendor Unitree --product G1  # 带机器人描述
# 网关拓扑（见 security-and-grouping §4）：
r2r_cli project create robot_a --interface-ip 198.51.100.2 --mode client --connect tcp/198.51.100.1:7447
r2r_cli project create compute_b --interface-ip 192.0.2.2 --listen 198.51.100.1,192.0.2.2 \
        --connect tcp/192.0.2.3:7447
r2r_cli project edit  /path/to/proj                 # 同一向导，预填当前配置
r2r_cli project env create vis --python 3.11 --project /path/to/proj  # 在工程内建命名环境
r2r_cli project export /path/to/proj -o proj.tar.gz # 打包整个工程（含环境依赖）
r2r_cli project import proj.tar.gz --dir /path/to/new  # 校验完整性 + 重建
```

网络参数 `--interface-ip`、`--mode peer|client`、`--connect`、`--listen`（后两个可重复或逗号分隔）
写进 config 的 `network.zenoh`。保存前做与 daemon 启动相同的检查：client 必须有 `connect`；
填了 `listen` 时 `interface_ip` 必须是具体 IP 且出现在 `listen` 里。不通过则拒绝写入（退出码 2），
向导的「网络」子菜单会实时显示这些错误。

`create` 建目录 → 进 menuconfig 向导（工程名/UUID/形态/分组/机器人描述/网络/能力与原语/任务/命名
环境；能力与原语子菜单复用 `new primitive` 向导，任务子菜单复用 `new task` 向导，能力
自动登记进 manifest）→ 保存配置与空的 `tasks.yaml`。工程不会自动生成可运行的 Math.Add 示例；先生成原语并实现业务，再生成任务。
`edit` 从目录上溯找 `project.yaml`，用同一向导预填，只更新实际编辑的字段，保留手工配置、扩展字段和已存在的能力实现。Python 单文件、Python 目录包和 C++ 目录包均参与能力扫描。保存会规范化 YAML 排版，不保留原始注释。

```bash
cd /path/to/proj
r2r_cli new primitive R2R.Demo.Hello --author acme
# 编辑生成的原语，实现 serve() 后再运行任务。
r2r_cli new task --id hello --step s1:R2R.Demo.Hello__acme
r2r_cli lint --config config/node.yaml
# 首次启动：使用 R2R 安装目录中的 run.sh，并传入工程配置的绝对路径。
/path/to/r2r/run.sh /path/to/proj/config/node.yaml
# 已运行 daemon 时，使用 r2r_cli project load /path/to/proj 或 project reload。
```

工程内 `new task` 会自动加入 `tasks.config_paths`，保留原有 `config_path/config_paths` 指向的全部任务源；重复生成不会重复登记。任务 ID 与其他源冲突时拒绝登记并恢复本次输出。工程外使用时，将生成文件加入自己的任务源配置。C++ 原语默认落在 `cpp_primitive_dir`：实现业务后执行 `r2r build <原语目录>`，构建产物自动发布到原语目录，随后启动或重载工程即可。`lint` 可检查未构建源码的契约，并提示运行前必须构建；已构建包仍执行平台、ABI 和加载校验。

**`project env`** 在工程内真正建/装/列命名环境（`create`/`install`/`list`，语义同
[`env`](environments.md)，但 venv 落在 `<工程>/venvs/`、建完**自动登记进 `project.yaml`
与 config 的 `extensions.environments`**——否则 export 会漏掉它）。`create` 还会把包内
`libpython3.X` 拷进 `<工程>/lib/`，使分发包自带解释器的相对 RPATH 在工程内解析。向导的
「命名环境」子菜单只做登记，**真正建 venv 走这个非交互子命令**（建 venv 慢且联网，不宜在
向导原始终端态里跑）。

**导出/迁移**复用命名环境的做法：config/manifest/tasks/原语直接进包；每个命名环境
导出 `requirements.txt` 与离线 `wheels/`，导入端重建 venv 再离线 pip 安装，
让 `pyvenv.cfg` 和脚本 shebang 指向目标机器的实际位置。包内含 `metadata.json` + `SHA256SUMS`，
导入前先校验完整性（篡改即拒）。生成的 config 里命名环境的 `python_worker_bin` /
`python_home` 通过 `${R2R_ROOT}`（包内 Daemon 和 CLI 启动时设置为安装根目录）定位包内 Worker 与标准库。
迁移到兼容架构与系统基线的目标机器后，这些路径按新的安装位置解析。

> **命名环境迁移的目标机前提**：需要该环境对应的 Python 解释器（重建 venv）与 ABI
> 专属 worker（如 `r2r_worker_py311`）——**两者都在分发包里**。只要打包时
> `R2R_PY_VERSIONS` 用 full 模式带了该版本（`R2R_PY_VERSIONS="3.8 3.11"`），目标机
> 可使用包内对应版本的 Python 与 Worker 重建环境并运行依赖。分发包采用 link 模式
> 或省略某个版本时，目标机应提供对应的 `python3.X`。

#### 2.9.2 运行时：切换 / 重载工程，不重启 daemon（连 daemon）

daemon 可**不重启**切换工程或让改过的原语生效——保住进程、Zenoh 对等连接、
WebSocket、节点身份。**连 daemon**：

```bash
r2r_cli project load /path/to/proj        # 切换/首次加载该工程
r2r_cli project reload                     # 重读当前工程（捡起改过的原语/任务/manifest）
r2r_cli project reload --force             # 有任务在跑时也重载（先取消它们）
r2r_cli project current                    # 看当前加载的是哪个工程
```

- **原语代码更新后执行 `reload`**：Worker 在独立进程的 `sys.modules` 中缓存导入的代码。
  `reload` 重建 Worker 池并加载新实现，切换工程时也通过该机制更新原语目录。
- **活跃任务守卫**：有会话在跑时 `load`/`reload` **被拒**，提示先 cancel 或加
  `--force`（`--force` 先 `cancel_all` 再重载，会中断在跑的执行）。
- **运行时 `load` 不改节点身份**：对**已在跑**的 daemon `load` 另一个工程，节点身份
  **保活不变**（Zenoh peering、集群视图靠它），新工程的任务/能力替换旧的（registry 清空
  重载）。**下次重启**时，节点从 state 记住的工程 Manifest 重新确立身份（见下）。
- **持久化 + 启动自动加载（state 无条件优先）**：`project load` 会把工程记入机器全局
  状态文件；**下次启动无条件优先用它**（即便 `run.sh` 传的是占位 config 也被盖过），
  身份从该工程 manifest 确立为 `<工程uuid>@<机器后缀>`。首次无记录则空态起
  （`project current` 显示空态，提示 `project load`）。切换工程应调用 `project load` 更新记忆，
  启动时再按 state 的优先级恢复。完整机制见
  [interfaces §5 节点身份与工程加载](interfaces.md)。

> **进程级 vs 工程级**：网络/端口/socket 在 daemon 启动时固定，工程切换/重载**不改**
> 它们（这正是「保住连接」的前提）——故 `load` 一个工程进已跑的 daemon 时，该工程
> config 里的端口/socket 设置被忽略。切换只换工程内容（manifest/任务/原语/环境）。

> **重载会中断在跑的任务**：`reload`/`load` 重建 worker 池，正在执行的步骤会被打断
> （故默认有活跃任务守卫）。已进 `active_sessions_` 的会话数据不丢，但其执行需重跑。

## 3. 离线检查配置：`lint`

`lint` **不连 daemon**、秒级完成，在起 daemon 之前把静态可判的配置错拦下。R2R 的
配置错大多只在运行期才炸、且症状不直观（最典型：竞价静默失败，日志里几乎无迹），
lint 就是把这些前移到提交前。

```bash
# 推荐：给 daemon 配置，一把带出 manifest / tasks / 原语目录（与 daemon 同一套路径解析）
r2r_cli lint --config daemon_config.yaml

# 或分别指定（--primitives-dir 只指 Python 目录，C++ .so 目录用 --cpp-primitive-dir）
r2r_cli lint --tasks tasks.yaml --manifest node.yaml \
             --primitives-dir primitives/python --cpp-primitive-dir primitives/cpp

# 脚本消费
r2r_cli lint --config daemon_config.yaml --json
```

它检查：

| 检查项 | 严重度 | 说明 |
|--------|--------|------|
| action 不存在 | error | task step 的 `action` 在能力目录里找不到对应原语（拼错等） |
| action 未在 manifest 声明 | error | 竞价按 capability id 匹配 action，未声明则**无人中标、任务静默卡住** |
| capability 将标识写入 `name:` | error | 权威字段是 `id:`；写成 `name:` 时 id 为空，同样导致静默竞价失败 |
| 参数名/端口/依赖错 | error | 复用 daemon 的权威校验器 `validate_plan`（C++ 原语深度校验完整） |
| 原语未平铺 | warning | 子目录里的 `R2R_*.py` 不会被发现（调度器不递归子目录） |
| capability 无实现 | warning | manifest 已声明能力，原语实现尚待安装或名称需要核对 |

退出码：有 error → 1，仅 warning 或干净 → 0，可直接用作 CI/提交 gate。

> **离线边界**：不起 Worker，故 Python 原语只做**存在性**检查；参数/端口的深度校验
> 需要 import 其 spec（起 daemon 后用 `r2r_cli validate`，见 §5）。C++ 原语的 spec
> 在本进程内可得，深度校验完整。lint 输出末尾会重申这条边界。

## 4. 运行任务

```bash
# 异步：下发即返回（daemon 后台跑），不等完成
r2r_cli execute_task my_task
r2r_cli execute_task my_task '{"speed": 0.5}'      # 带 JSON 参数

# 同步：下发并阻塞到会话终态，打印结果；失败时打印首个失败步骤与原因
r2r_cli run my_task --wait
r2r_cli run my_task '{"speed": 0.5}' --wait
```

`run --wait` 封装了「下发 → 定位会话 → 轮询到 COMPLETED/FAILED」的完整闭环，退出码
随会话成败——这是脚本里判断「任务到底成没成」的推荐方式。失败时会提示用
`r2r_cli session <id>` 看完整事件序列。

```bash
# 脚本判据示例
if r2r_cli run my_task --wait --json | jq -e '.success'; then
    echo "任务成功"
fi
```

其他任务命令：

```bash
r2r_cli warmup_task my_task        # 预热：清缓存、预加载原语
r2r_cli cancel                     # 取消所有运行中的任务
r2r_cli inject_plan '<plan_json>'  # 直接注入计划（不经 tasks.yaml，会先校验）
```

## 5. 查询与自省

```bash
r2r_cli status                          # 节点状态（时间、能力、cluster_synced）
r2r_cli list tasks                      # 已注册任务
r2r_cli list primitives                 # 能力目录（原语列表）
r2r_cli list primitives --warm          # 同上，但预热全部 Python spec（较慢）
r2r_cli list nodes                      # 集群节点
r2r_cli list peers                      # 已知邻居
r2r_cli list sessions                   # 最近会话摘要
r2r_cli describe R2R.Motion.Navigate    # 单个原语的完整 spec
r2r_cli session <session_id>            # 单会话报告（摘要 + 事件序列，用于失败归因）
```

> 原语声明的[必填元数据](../primitives/primitive-spec.md#11-必填元数据version--author) `version`/`author`，
> `list primitives --warm` 会在行尾显示 `v<版本> by <作者>`，`describe` 的 JSON 里含
> `version`/`author` 字段。`list primitives`（不带 `--warm`）不含元数据，因为 spec 是懒加载的。

**在线校验计划**（连 daemon，比 lint 更深——能校验 Python 原语参数）：

```bash
r2r_cli validate '<plan_json>'      # 内联 JSON
r2r_cli validate @plan.json         # 从文件读（@ 前缀）
```

`validate` 是干跑，不执行任务；计划不合法时退出码为 1 并逐条列出问题。

## 5.5 实时观测原语：`probe`

`probe` 把单个原语跑起来，并**实时**流式打印它 `self.logger` 输出的每一条日志，直到你
按 Ctrl-C 停止（同时取消该会话）。它用于**检查单个原语的运行状态与日志**，尤其是**常驻原语**（`execute()` 不返回、靠 `while not r2r.is_cancelled():` 轮询）——
那类原语用 `run --wait` 永远等不到终态，日志也压在 daemon 侧，难以观测运行中状态。

```bash
r2r_cli probe R2R.Test.ProbeDemo                 # 跑起来，实时看日志，Ctrl-C 停
r2r_cli probe R2R.Test.ProbeDemo interval_ms=500 # 带参数（k=v，自动推断 int/float/bool）
r2r_cli --url ws://192.0.2.10:30928 probe R2R.Test.ProbeDemo  # 跨机 probe 远端原语
```

典型输出（日志按级别上色，随原语运行滚动而出）：

```
[probe] 原语 R2R.Test.ProbeDemo 已启动 (session sess_dyn_xxxxxxxx)
  实时日志中… 按 Ctrl-C 停止并取消
----------------------------------------------------------------
[R2R_Test_ProbeDemo] INFO: ProbeDemo started
[R2R_Test_ProbeDemo] INFO: tick #1
[R2R_Test_ProbeDemo] INFO: tick #2
...
^C
----------------------------------------------------------------
[probe] 观察结束，正在取消 session sess_dyn_xxxxxxxx …
[probe] 已取消。
```

工作原理：probe 把原语包成最小单步计划下发（等价于 `inject_plan`），认领会话后进入
观察态；原语 `self.logger` 的每条日志在 Worker 里经 Zenoh 旁路实时发回 daemon，daemon
经 WebSocket 推给 CLI。故 **`probe` 仅在 WebSocket 后端可用**（默认即是；若用 `--socket`
走 unix socket 会提示切回 `--url`）。取消用的是全局 cancel，REPL 里同时只 probe 一个原语
即可。原语侧如何用 logger、怎么配合 probe 验证，见
[测试与调试](../primitives/testing-and-debugging.md)。

## 5.6 运行时动态干预任务

Daemon 在工程保持运行时提供三类动态操作：提交临时任务、让步骤等待外部信号触发，
以及按会话取消任务。它们共用 `inject_plan`（提交一份即时计划）
与信号系统。

### 中途插入临时任务

一个任务正在跑，临时来一个别的任务要执行——直接再 `inject_plan` 即可，**当前任务照常运行、
不被打断**。每次 `inject_plan` 都开一个**独立会话**（`sess_dyn_xxxxxxxx`），多会话并发共存。

```bash
# 节点运行期间可插入临时任务：
r2r_cli inject_plan '{"name":"temp_urgent","steps":[
  {"step_id":"urgent","action":"R2R.Test.Marker","params":{"marker_file":"/tmp/m.json"}}
]}'
```

要点：

- 临时任务与原任务**并发推进**，共享可用 Worker。需要协调“A 等待、B 执行、A 继续”时，
  可使用下文的信号门闩控制 A 后续步骤的启动。
- 唯一会拒绝新任务的时机是**工程重载中**（`project load` / `reload` 期间）；正常运行时来者不拒。
- worker 池需够用：并发任务各占 worker，池用的是动态扩容（`worker_pool_min`→`worker_pool_max`，
  见 [interfaces.md §4](interfaces.md)）。应按并发需求与节点资源设置基线和上限，超出基线的空闲进程按回收策略释放。
- 给临时任务起**唯一 `name`**，便于事后 `list sessions` 追踪、`session <id>` 看报告、或单独取消。

### 让步骤挂起、等外部信号触发

任务里某些步骤不想随 DAG 自动跑，而要**按需手动触发**：给该步骤声明 `waits`，等一个任意
自定义信号名，该信号由 CLI 手动广播。步骤在调度器中等待信号，条件满足后再分配 Worker 执行。

```yaml
# 任务/plan 里，需要单独触发的步骤：
steps:
  - step_id: gated
    action: R2R.Xxx.Yyy
    waits: {"start": "go"}     # go 是任意自定义信号名，非某步骤产出
```

```bash
r2r_cli trigger go 0           # 触发信号 go，点亮该步骤（末尾 0 = 立即，见下）
```

要点：

- 承载该步骤的节点 **manifest 必须声明对应原语的 capability `id`**，否则竞价自评分为 0、
  分配失败（`No Winner` / `Allocation failed`）——这看起来像“触发没生效”，实为根本没分配到 worker。
- `trigger <name>` **默认带 500ms 延迟**（它本质是时间屏障触发）。要立即触发用 `trigger <name> 0`。
- 外部自由信号只传递“触发”动作，**不携带上游数据**。若该步骤还需要别的步骤的产出，另用
  步骤间的 `signals`/数据端口连接（见 [数据通信](../data-communication/README.md)）。
- 日志 `信号 go 找不到对应的步骤，跳过 blob 收集` 表示该外部信号直接触发步骤，
  Blob 收集被跳过；需要上游数据时，显式配置步骤间数据连接。

### 取消

```bash
r2r_cli list sessions          # 查各会话 id 与状态
r2r_cli cancel                 # 取消当前全部任务
```

定向取消可使用 `r2r_cli cancel <session_id>`；按任务取消使用 `r2r_cli cancel --task <任务名>`，
省略参数则取消全部运行中会话。Job 管理的会话应通过 `job stop <id>` 停止，
具体协作式取消、强制取消与 Job 重启规则见[取消任务](#取消任务)。

## 6. 跨节点文件传输：`transfer`

在集群节点之间传输文件或整个目录。两端以 **1 MiB 分块流式读写**磁盘，内存占用随分块缓冲管理，
可传输文件大小受可用磁盘、文件系统及传输期限约束。传输期间增量计算 SHA-256，
接收端在校验通过后提交最终文件，校验失败时清理临时内容。

```bash
# 推送（本机 → 远端）
r2r_cli transfer <本机路径> <远端id:远端路径> [-r] [--force]
# 拉取（远端 → 本机）
r2r_cli transfer <远端id:远端路径> <本机路径> [-r] [--force]
```

方向由哪个参数是 `远端id:路径`（含 `:` 且冒号前那段不含 `/`）自动判定，恰好一个远端端。
远端路径可用 `@/` 前缀表示**远端工程根**（`@/primitives/x.py` = 远端 `<proj>/primitives/x.py`），
`@` 相对路径被强制留在工程根内（禁止 `../` 穿越）。

**路径语义**（两端一致，与 `cp`/`scp` 对齐）：

- `~` / `~/` 展开成 `$HOME`。本机端由 CLI 用本机 `$HOME` 展开，远端端由**远端 daemon** 用它
  自己的 `$HOME` 展开（各展各的，互不影响）。
- 目标路径以 `/` 结尾 = **目录**，自动把源文件名拼到末尾。例如
  `transfer ./model.bin node:@/models/` 落成 `@/models/model.bin`；拉取
  `transfer node:@/data/x.bin ~/backup/` 落成 `~/backup/x.bin`。不以 `/` 结尾则把整条路径
  当最终文件名。递归（`-r`）时，目标始终按目录根解析。

| 参数 | 含义 |
|------|------|
| `-r` / `--recursive` | 递归传目录（push/pull 双向）。传目录不加 `-r` 会报错 |
| `--force` | 目标已存在时覆盖（默认拒绝） |

标志可放在任意位置。远端 `id` 用 `list peers` 查。

```bash
# 单文件推送到远端工程根下
r2r_cli transfer ./model.bin r2r_default_node:@/models/model.bin

# 递归拉取远端整个目录到本地
r2r_cli transfer -r r2r_default_node:@/primitives ./primitives_backup
```

**两种后端均支持流式进度与取消**：默认 WebSocket 后端与 `--socket` Unix socket 后端行为一致，
都实时回传多帧进度、支持 Ctrl+C 取消，且**无命令超时**（大文件传输可持续数分钟；WS 侧改用
帧间空闲超时，只要仍在收进度帧就不判超时）。跨机传输直接用默认 WS 或 `--url ws://HOST:PORT`
即可，CLI 通过当前连接执行。

传输期间实时进度打到 **stderr**（stdout 保持干净，`--json` 模式不受污染）：

```
[transfer] ./model.bin  4.0 GiB / 12.0 GiB  (33%)  [Ctrl+C 取消]
```

**符号链接**：`-r` 递归时默认**跳过并告警**，遍历范围保持在源树的普通文件和目录内。
跳过的清单在结束汇总里列出。

**Ctrl+C 取消**：传输由 daemon 执行读写，按 Ctrl+C 会
断开连接 → daemon 在下一个分块边界（≤1 MiB）察觉并中止传输、删除临时文件。CLI 退出码
130。因为落盘用「先写 `<目标>.r2rtmp.*` 临时文件、校验通过才原子改名」，**中途取消或
源崩溃绝不会在目标处留下损坏的最终文件**——只会留一个临时文件，由 5 分钟 TTL 兜底回收
（显式取消时即时删除）。`quit` 用于退出 REPL，传输取消使用 Ctrl+C。

> 注意：`transfer` 需要**两端**都是含流式支持的版本；连到旧版远端会报「Unknown Primitive
> or No Handler」并终止本次传输。当前实现为串行传输（一块传完再传下块），高延迟慢链路上传
> 数百 GB 会偏慢。

## 7. 信号与时间同步

```bash
r2r_cli signal <uuid> [0|1]              # 手动广播信号（默认 1）
r2r_cli trigger <name> [delay_ms]        # 广播时间同步信号（默认 500ms）
r2r_cli wait_for <signal> [timeout_s]    # 阻塞直到集群内某命名信号到达（默认 30s）
r2r_cli wait_until <5s|14:30|@epoch_us>  # 阻塞到某集群时刻
r2r_cli barrier <name> [n] [timeout_s]   # 集合点：阻塞到 n 个节点到达（省略 n = 全部已知节点）
r2r_cli ntp_sync                         # 局域网同步：以本节点时钟为基准对齐集群
r2r_cli ntp_sync_online [server]         # 先向 NTP 授时，再下发全集群
```

这些「等待」类命令会阻塞 CLI 直到完成；时间基于**集群时钟**，若节点从未对齐过，
先跑 `ntp_sync`。详见 [信号与同步](../primitives/signals-and-sync.md) 与
[集群时间](interfaces.md)。

## 8. 典型工作流

开发一个原语、跑通一个任务的完整链路：

```bash
# 1. 提交前静态检查（不连 daemon）
r2r_cli lint --config daemon_config.yaml

# 2. 起 daemon（可选环境变量见 interfaces.md §4）
./build/bin/r2r_daemon daemon_config.yaml > daemon.log 2>&1 &

# 3. 确认原语/任务被正确加载
r2r_cli list primitives | grep MyPrimitive
r2r_cli list tasks

# 4. 下发并等结果
r2r_cli run my_task --wait

# 5. 失败时看会话事件序列归因
r2r_cli session <session_id>
```

## 9. 排查

| 症状 | 处理 |
|------|------|
| `Failed to connect to daemon`（退出码 2） | daemon 没起，或 WebSocket 端口不对；确认 `r2r_daemon` 在跑，端口即 config 的 `network.visualization.port`。连远端用 `--url ws://HOST:PORT`，走本机 unix socket 用 `--socket PATH` |
| `probe` 报「当前后端不支持实时事件推送」 | 你用了 `--socket`（unix socket 无推送能力）；去掉它走默认 WebSocket，或用 `--url ws://HOST:PORT` |
| `run --wait` 报「未能定位到会话」 | 任务已下发但未在超时内匹配到会话（同名任务并发时可能认错）；用 `list sessions` 手动查 |
| `list primitives` 里没有你的原语 | 原语未平铺 / 命名不符 / `.so` 未落进 `cpp_primitive_dir`；先跑 `lint` |
| 任务下发成功却不执行 | 多半是 action 与 manifest capability 不对齐（竞价静默失败）；`lint` 能直接抓出 |
| `transfer` 报 `Unknown Primitive or No Handler` | 远端是旧版包（无流式原语）；两端都升级到含流式支持的版本 |
| `transfer` 目标处只剩 `.r2rtmp.*` 文件 | 传输被取消或源中途崩溃；这是**预期行为**（绝不暴露损坏的最终文件），临时文件由 5 分钟 TTL 回收，或手动删 |
| `transfer` 传目录报「是目录，请加 -r」 | 目录传输必须显式 `-r` |

---

**相关**：[对外接口](interfaces.md)（协议帧 + 命令全集） ·
[配置模型](configuration-model.md)（三处名字对齐） ·
[测试与调试](../primitives/testing-and-debugging.md)

## Job 层与开机自启

`r2r job list|status|run|stop|enable|disable|reset|history` 管理工程 `jobs.yaml` 里声明的自启、守护与定时任务；`./r2r service install` 生成 systemd unit 让 daemon 开机自启。详见 [流程管理](jobs.md)。

## 取消任务

```bash
r2r list sessions              # 查运行中会话的 session_id
r2r cancel <session_id>        # 只取消这一个会话
r2r cancel --task <任务名>     # 取消该任务的全部运行中会话
r2r cancel                     # 取消全部运行中会话
```

都可加 `--force`（`-f`）：连同还在收尾的 Worker 一并强杀，定向取消时只强杀该会话的 Worker。取消是协作式的，原语在 `r2r.is_cancelled()` 返回 true 后自行退出。

此命令面向本节点发起且正在运行的会话，其他会话状态会返回错误。由 Job 拉起的会话会被拒绝并提示改用 `job stop <id>`：直接取消的话，`restart` 策略会马上把它重新拉起。按任务取消时，Job 的会话会跳过，返回里的 `skipped_job_sessions` 会列出来。不带参数的 `cancel` 照旧全部取消，包括 Job 的会话，被取消的 Job 会按各自的 `restart` 策略处理。

RPC：`cancel`，参数 `session_id` 或 `task_name`（二选一，都不给 = 全部）、`force`。

## 数据通道抓包

`r2r capture start SESSION --channel camera:frames --channel detector:objects --duration-ms 10000` 启动调试会话的有界抓取。使用 `capture list/status/read/stop/delete` 管理记录，`capture export CAPTURE_ID --out capture.tar` 分段导出并校验 SHA-256。记录包含公共接收时间轴、源时间戳、原始数据、索引及可用 Blob。SDK、容量限制与时间对齐口径见[数据通道抓包](../../../r2r/docs/developer/channel-capture.md)。
