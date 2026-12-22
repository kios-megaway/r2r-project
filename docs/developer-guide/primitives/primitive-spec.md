# 原语 spec 规范

原语通过 `spec` 声明参数、数据格式和端口传输方式。能力目录展示这些声明，计划校验据此检查调用，运行时按端口的 `type` 和 `method` 组织数据收发。首次编写时可先完成一个原语与任务，再回本页查询字段。完整示例见[应用开发实践](../development-workflow.md)，相关工具见[原语开发](README.md)。

## 声明来源与公共规则

Python 与新 SDK C++ 包采用同一套能力 ID 和 spec 校验规则，具体声明位置与执行入口随实现语言而定。

| | Python | 新 SDK 的 C++ 包 |
| --- | --- | --- |
| 权威声明 | 装饰器 spec；包描述为镜像 | `r2r_package.yaml` |
| ID / 语言 | 装饰器 `name` 回填 `id`，`lang: python` | 显式 `id`、`lang: cpp` |
| 必填元数据 | 非空字符串 `version`、`author` | 同 Python |
| 必填基础字段 | `summary`、`args`、`inputs`、`outputs`、`waits`、`emits` | 同 Python |
| 初始化 | Python `init(config)` | C++ `init(const r2r::Json&)` |
| 执行 | Python Worker | Native Worker |

能力 ID 采用 `R2R.<段>[.<段>...][__作者]`，每段以 ASCII 字母开头且只含字母数字。若添加 `__作者`，它位于 ID 末尾并由字母数字组成，例如 `R2R.Vision.Detect__acme`。`R2R.Vision.Bad_Name`、`R2R.Vision.1Detect` 和 `R2R.Vision.Detect__a_b` 会因不符合这些规则而被拒绝。将合法 ID 转成模块名或安装目录名时，用下划线替换其中的点，并保留作者后缀，得到 `R2R_Vision_Detect__acme`。

**可选的是 ID 的作者后缀，spec 的 `author` 元数据仍必填**；两者不要求相同。
例如官方 `R2R.Example.CppEcho` 可以声明 `author: R2R Team`。
两种脚手架默认版本都是 `0.1.0`，新建时默认将 `--author` 自动拼接到 ID 的 `__作者` 后缀，
并同步文件名、目录和声明。此时 `author` 必须只含 ASCII 字母数字，已有后缀必须与作者一致。
未传作者时优先取已有 ID 后缀，再取 Git `user.name`、`$USER`；取不到或不合规时需显式填写。
创建无后缀的官方原语需传 `--official`，此时 `author` 可使用不含控制字符的展示名称。
这些是 CLI 新建规则；运行时 spec 仍接受非空白展示作者，不强制作者元数据等于 ID 后缀。

两端均检查字段类型、同类名称重复、参数类型/默认值和端口 `method`；
`waits/emits` 会保留在目录和 describe 结果中。Python 在 describe、实例初始化及执行前校验，
C++ 在构建、打包、安装和加载包时校验。端口消息是否在节点类型注册表中仍由计划校验处理。
离线 Python lint 不会导入用户代码，因此静态检查不代替运行时完整校验。

C++ 具体写法见 [C++ 包描述](cpp-primitives.md#包描述与任务配置)。C++ 通过 `r2r_package.yaml` 声明原语，并使用 SDK 宏导出执行入口。

## 调用输入契约

设计调用接口时，用 `args` 声明初始化参数，用 `request_schema` 把逐次变化的业务输入单独声明出来，供运行时和 Studio 共用。同步返回字段写入 `result_channels`，需要经 Stream／Blob 传输的数据则通过 `inputs/outputs` 声明端口。

```python
@r2r.primitive(name="R2R.Example.Recognize", version="0.1.0", author="R2R", spec={
    "summary": "识别一段音频",
    "args": [{"name": "weights", "type": "string", "required": True}],
    "request_schema": {
        "type": "object",
        "required": ["audio"],
        "additionalProperties": False,
        "properties": {
            "audio": {"type": "object", "description": "音频资源或片段引用"},
            "language": {"type": "string", "enum": ["zh", "en"], "default": "zh"}
        }
    },
    "result_channels": [{"name": "text", "type": "string"}],
    "inputs": [], "outputs": [], "waits": [], "emits": []
})
class Recognize(r2r.R2RPrimitiveBase):
    def setup(self):
        self.model = load_model(self.params["weights"])  # 接入提供者自己的模型加载实现

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        return {"text": self.model.recognize(request["audio"], request["language"])}
```

示例中的 `load_model` 由原语提供者实现，`setup()` 从 `weights` 取得初始化选项，`serve()` 每次接收待识别的 `audio`。普通方式把两类值都写在步骤的 `params` 中，服务方式把 `weights` 放在服务定义中，把 `audio` 放在本次调用的 `request` 中。

```yaml
# 普通步骤：params 同时承载初始化参数和本次输入，框架按声明区分。
steps:
  - step_id: recognize
    action: R2R.Example.Recognize
    params:
      weights: speech-v1
      audio: {from: steps.capture.result.audio}
```

```yaml
# 服务模式：初始化参数放在服务定义，调用输入放在步骤中。
services:
  recognizer:
    primitive: R2R.Example.Recognize
    params: {weights: speech-v1}
steps:
  - step_id: recognize
    service: recognizer
    request:
      audio: {from: steps.capture.result.audio}
```

两段均为局部配置，`capture` 由音频采集步骤提供。省略 `language` 时，原语收到 `zh`；`serve()` 的请求不含 `weights`。普通 `execute()` 的 `self.params` 保留初始化参数及已归一化的调用输入；C++ 普通步骤通过 `Context.params` 获取相同的归一化字段。C++ 包在 `r2r_package.yaml` 声明同名的 `request_schema`；Native SDK 同样支持 `serve(const Json&, InvocationContext&)`、共享服务和内部常驻实例，能力从实际导出的类方法生成。

### request_schema 编写规范

`request_schema` 采用 **JSON Schema 风格的受限子集**，支持下表列出的关键字，以及 R2R 的默认值补齐、顶层字段命名等调用约定。Python 与 C++ 内置校验器负责这些字段的校验；跨字段关系和设备状态等业务规则由原语实现。

#### 支持范围

| 用途 | 支持的关键字与取值 | 编写要求 |
| --- | --- | --- |
| 类型 | `type`：`object`、`array`、`string`、`integer`、`number`、`boolean`、`null` | 请求根节点必须明确为 `object`；每个业务字段也建议明确写出类型 |
| 对象字段 | `properties`、`required`、布尔型 `additionalProperties` | `required` 放在所属对象中，只引用同层已声明字段，名称应唯一 |
| 数组元素 | `items`、`minItems`、`maxItems` | `items` 是所有元素共用的一个 Schema 对象；建议声明元素类型和业务长度上限 |
| 枚举 | `enum` | 非空数组，取值应与字段类型一致 |
| 数值范围 | `minimum`、`maximum`、`exclusiveMinimum`、`exclusiveMaximum` | 用于 `integer` 或 `number`；exclusive 边界直接填写数值，例如 `exclusiveMinimum: 0` |
| 字符串 | `minLength`、`maxLength`、`pattern` | 长度为字符数；`pattern` 仅支持下文限定形式 |
| 说明与默认值 | `title`、`description`、`default` | 前两者为字符串；默认值必须通过该字段自身的约束 |

`type: any` 是 R2R 扩展，表示任意类型；省略字段的 `type` 也采用这一行为。公开业务契约优先使用明确类型，便于人、模型和工具判断参数含义。Schema 的嵌套深度必须小于 32。

`pattern` 仅支持一个首尾锚定的 ASCII 字符集合及一个重复量词：`^[字符集合]+$`，量词可为 `+`、`*`、`?`、`{n}`、`{n,}`、`{n,m}`。例如 `^[A-Za-z0-9_-]{1,64}$`。分组、分支、反向引用、转义字符类等其他正则语法会在声明校验时被拒绝。

当前不接受 `$schema`、`$id`、`$defs`、`$ref`、`oneOf`、`anyOf`、`allOf`、`format`、`examples`、`const`、`multipleOf` 等关键字，也不接受数组形式的 `type` 或布尔 Schema。未知关键字会在声明校验阶段报错。任务配置中的 `{from: ...}` 由调用绑定机制解析。

#### 推荐模板

下面是 spec 中可直接使用的请求契约。Python 使用 `False`，C++ 包描述的 YAML 使用 `false`，字段和校验语义相同。

```python
"request_schema": {
    "type": "object",
    "properties": {
        "beverage": {
            "type": "string",
            "enum": ["water", "coffee"],
            "description": "饮品种类：water 为水，coffee 为咖啡",
        },
        "quantity": {
            "type": "integer",
            "minimum": 1,
            "maximum": 3,
            "default": 1,
            "description": "饮品数量，单位：杯；未指定时为一杯",
        },
    },
    "required": ["beverage"],
    "additionalProperties": False,
}
```

对应调用输入是 `{"beverage": "coffee", "quantity": 2}`，省略 `quantity` 时框架补为 `1`。`required` 是对象级字段名单，不在单个字段中写 `required: true`。schema 中的字段说明与限制用于描述业务输入，仲裁器的 `slots` 与运行上下文由任务层组织。

图版本 2 中，直接调用该服务的仲裁入口若同时省略 `slots` 和 `request`，R2R 会把完整 `request_schema` 提供给仲裁器，并将仲裁选出的参数对象直接传给 `serve(request, context)`。原语与任务直接复用这一份业务契约。需要自定义任务映射时保留显式写法。完整实现见[饮品仲裁示例](../../../r2r/examples/schema_driven_arbitration/README.md)。

新公开的请求原语应声明完整的 `request_schema` 与 `result_channels`，固定请求对象在每一层分别设置 `additionalProperties: False`。运行时保留省略请求契约的旧原语兼容行为，新代码通过显式契约为任务、Studio 和 AI 提供一致依据。字段归属、调用身份与连续推理的实现顺序见 [AI 编写原语与人工审查](ai-authoring.md)。

#### 运行时语义

- 框架先复制、补齐已声明字段的默认值，再检查必填和取值。`default` 在 R2R 中具有实际补值行为；JSON Schema 标准本身把它作为注解。原语可直接读取已补齐默认值的字段。
- 必填表示补值后必须存在。若同一字段既有 `default` 又被列为必填，调用者仍可省略它并使用默认值；要求调用者明确提交的字段应列入 `required` 并省略默认值。
- 未声明字段默认允许。固定结构的业务对象建议在每一层分别设置 `additionalProperties: False`，以便发现拼写错误；确实需要开放键值的对象可显式设为 `True`。该设置不会自动递归到子对象。
- 不做隐式类型转换。`"2"` 不会转成整数，`True` 不视为 `1`，浮点值 `2.0` 也不作为 `integer` 接受。可选字段可以省略；显式传 `None`／`null` 仍须符合其类型。
- 默认值用于补齐省略的字段，已有值保持原样。嵌套字段的补值以父对象存在为前提；省略父对象时，可为父对象声明默认值以启用其内部字段补值。
- 静态输入在计划校验时检查，数据绑定在解析后再次检查；绑定自带的默认值也接受检查。错误包含字段路径，例如 `request.audio.samples[0]`。请求不合法时不会进入该次业务处理函数。

#### 业务字段约定

顶层字段必须匹配 `[A-Za-z_][A-Za-z0-9_]*`，不得使用 `__` 前缀、`channel`、`profile`，也不得与初始化 `args` 同名。对外字段推荐英文 `snake_case`，并保持同一业务概念的名称与单位一致。

例如，将实例默认值命名为 `default_max_steps`，将本次覆盖值命名为 `max_steps`，即可在 handler 中使用 `request.get("max_steps", self.default_max_steps)`。如果默认值统一由 `request_schema` 的 `default` 补齐，则省略同用途的初始化参数，使一个默认值只有一个来源。

每个字段的 `description` 应说明业务含义、单位、枚举含义及必要的坐标系或时间基准。能用数值、枚举或长度表达的限制写入相应约束；跨字段关系、设备实时状态和权限等规则由业务与授权逻辑实际检查。

初始化参数放在 `args`，可在线调整的实例配置放在 `config_schema`，本次调用参数放在 `request_schema`，命名结果放在 `result_channels`，连续图像等 Stream／Blob 数据通过 `inputs/outputs` 描述。服务 handler 接收归一化后的业务对象，不要求调用方提交仲裁内部状态。

#### 开发验收

至少覆盖合法输入、默认值、必填项省略、未知字段、错误类型、枚举越界和边界数值，并检查嵌套对象与数组。Python 可使用 [`r2r.testing.invoke` 或 `PrimitiveTest`](testing-and-debugging.md#本地验证请求与生命周期)，在启动 Daemon 前验证契约与生命周期，再补真实 Worker 集成测试。

声明由原语提供者维护，任务作者按契约填值或连接来源。图版本 2 的直接服务仲裁入口可按前述规则复用契约；需要改变字段名或输入来源时，在任务中显式配置映射。

## 1. 六个必需字段

`spec` 必须包含以下六个键（可以为空，但**必须存在**），否则声明校验失败；Python 会抛 `RuntimeError`，C++ 命令会返回字段错误：

```python
spec={
    "summary": "一行功能说明",   # str，必需
    "args":    [],              # list，参数声明
    "inputs":  [],              # list，输入端口
    "outputs": [],              # list，输出端口
    "waits":   [],              # list，等待的信号端口
    "emits":   []               # list，发出的信号端口
}
```

类型要求：`summary` 是字符串，其余五个是列表。写错类型（如 `args` 写成 dict）
同样报错。装饰器会自动补上 `id`（= name）、`cost`、`lang` 等字段。

### 1.1 必填元数据：`version` / `author`

每个 Python / 新 SDK C++ 原语**必须**声明版本与作者。写在 `@r2r.primitive` 的 kwarg 上（推荐，
与 `name`/`cost` 并列），装饰器会放进 spec：

```python
@r2r.primitive(
    name="R2R.Vision.Track",
    cost=0.5,
    version="1.2.0",     # 必填，非空字符串
    author="alice",      # 必填，非空字符串
    spec={ "summary": "...", "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [] },
)
```

- 二者都**必填**且须为非空字符串，缺任一项时：
  - Python describe、初始化或执行校验会抛 `RuntimeError: Primitive spec validation failed`，
    原语声明**校验失败**（与六个必需字段省略时同级）；
  - `r2r lint` 报 error `primitive-missing-version` / `primitive-missing-author`。
- 不参与竞标/调度，只供人读与工具展示。
- 新 SDK 的 C++ 包同样要求 `version` / `author` 非空白；旧进程内 C++ 插件和目录 stub 保留兼容解析。
- 存量原语迁移：在装饰器里补 `version="0.1.0", author="..."`；或 `r2r edit primitive <文件>`，
  向导会预填默认值，保存即补齐。
- Python 的权威来源是 spec（单文件与[包形态](primitive-basics.md#9-原语包folder-based-package)统一）。包的
  `r2r_package.yaml` 里也有 `version`/`author`，那是 spec 的**镜像**（供 `pack`/`install`
  与人读），运行时通过 `@r2r.primitive` 获取声明。
- 读取与展示：`r2r_cli list primitives --warm` 显示 `<id> [python] v<版本> by <作者>`；
  `r2r_cli describe <id>` 的 JSON 里含 `version`/`author` 字段。`--warm` 是因为元数据随
  spec 懒加载，需 import 原语才解析。
- 脚手架直接带：`r2r new primitive <id> --version 1.2.0 --author alice [--package]`。不给时
  `version` 缺省 `0.1.0`，`author` 优先取已有 ID 后缀、再取 `git config user.name`、`$USER`。
  默认生成 `<id>__alice`，新建作者只允许 ASCII 字母数字；已有后缀需一致。
  自动取得的作者值不合规时，要求显式 `--author`；官方原语通过 `--official` 保留无后缀 ID。

### 1.2 可选字段：`compatible`（适配机型）

声明原语适配哪些机器人型号。型号分两级：**厂商 `vendor`** + **产品 `product`**，
与节点 manifest 的 `robot: {vendor, product}` 匹配。

```python
@r2r.primitive(
    name="R2R.Motion.Walk", version="0.1.0", author="R2R",
    cost=0.5,
    compatible=["Unitree/G1", {"vendor": "AgileX"}],   # 可选，缺省 = 不限机型
    spec={ ... },
)
```

`compatible` 接受 `"Vendor/Product"`、`"Vendor"`、型号对象或由这些条目组成的列表，Python 装饰器会将它们统一为对象列表。也可以将声明放在 `spec={"compatible": [...]}` 中，装饰器同名参数优先。每个对象使用必填的非空字符串 `vendor` 和可选的字符串 `product`，校验器会检查字段名、类型和格式。厂商、产品标识采用大小写敏感的精确匹配，标识两端应保持无空白，字符串简写中的 `/` 后必须填写产品名。只写厂商或将对象的 `product` 留空，表示支持该厂商的全部产品。

通用原语可以显式写 `compatible=[]`，省略该字段也保持不限型号的语义。`null`、空字符串、`[{}]`、`[{"product": "G1"}]` 和 `{"vender": "Unitree"}` 会作为声明错误报告。更新已有原语时，应将用于表达“通用”的空对象或 `null` 改为 `[]`，将硬件原语的缺失厂商补齐。

调度器将原语的 `compatible` 与任务的 `requirements.robot` 求交集，再筛选执行节点。例如，原语支持 `Unitree/G1`、任务要求 `Unitree` 时，最终仍要求 `Unitree/G1`；任务改为 `Unitree/Go2` 时，校验返回 `robot-model-conflict`，并展示两侧声明。任务填写空列表会保留原语自身的限制。节点需要通过 Manifest 的 `robot` 声明满足最终约束，具体写法见[机器人描述](../system/security-and-grouping.md#3-机器人描述robot型号与名称)。

协调节点使用自己的能力目录进行任务校验；执行节点则在本地竞价和执行前，按本机实际解析的原语契约及 Manifest 再次检查。因此，本地已安装、自动分发、服务实例和动态步骤采用相同的型号准入规则。自动分发在安装前也会检查接收节点的型号。受限原语需要节点提供相应的型号信息，通用原语仍可运行在尚未声明型号的节点上。

型号约束参与原语契约摘要。`validate --strict --review` 的 `model_binding` 展示原语声明、任务约束、有效交集和目标选择条件，展开后的服务步骤可在 `review.execution_steps` 中核对。这里的型号依据是部署者配置的 Manifest，实际设备的型号核实和 USB 相机等外设的身份检查由设备驱动或原语实现承担。

在 SDK 目录执行 `./bin/r2r_cli --url ws://127.0.0.1:30928 list primitives --warm` 可以预热目录并查看 `robots=Unitree/G1,AgileX`。交互式脚手架可以填写适配型号，命令式创建也支持 `new primitive <id> --compatible Unitree/G1,AgileX`。

## 2. `args`：参数声明

每个参数是一个对象。原语内用 `self.params.get(name, default)` 取值。

```python
"args": [
    {"name": "rate",     "type": "float",  "default": 10.0, "summary": "发送频率(Hz)"},
    {"name": "count",    "type": "int",    "default": 5,    "summary": "条数"},
    {"name": "topic",    "type": "string", "default": "t",  "summary": "主题名"},
    {"name": "enabled",  "type": "bool",   "default": True, "summary": "开关"},
]
```

字段：
- `name`（必需）：参数名，原语内 `self.params[name]`。
- `type`：`any` / `string` / `int` / `float` / `bool` / `array` / `object`，缺省 `any`。
  兼容别名 `integer` / `number` / `boolean` / `list` / `dict`；未知类型会被拒绝。
  字节载荷通过数据端口的 `bytes` / `blob` 机制传递。
- 参数名为 ASCII 标识符（字母或下划线开头），同一列表内名称应唯一。
- 非 null 的 `default` 必须符合声明类型；布尔值不作为整数/浮点数。
  null 表示无默认值。`required` 必须是布尔值，`enum` 必须是数组。
- `default`：默认值。计划未提供该参数时用它。
- `summary`：说明（给人和模型看）。

> **注意**：运行时 `self.params` 是任务配置传入的原始 JSON 值，框架**不强制**按
> `type` 转换（计划校验阶段才查类型）。原语内取值后按需自行 `int()`/`float()`。
> 实际代码里常见 `int(self.params.get("count", 5))` 就是这个原因。

### 可变长度的设备列表

`args` 支持数组参数。采集原语可声明 `camera_ids` 为 `array`，由各步骤传入所需数量的设备 ID。

```python
"args": [{"name": "camera_ids", "type": "array", "required": True}]
```

```yaml
params:
  camera_ids: [0, 2, 4]
```

原语通过 `self.params["camera_ids"]` 获取列表，并负责设备索引、重复 ID 和打开失败的处理。`args` 校验数组本身的类型。请求接口可用 `request_schema` 的 `items` 约束元素类型。

同一个已注册的任务可以在每次启动时传入不同长度的列表。例如，通过 `TaskClient.run("capture", params={"camera_ids": [0, 2, 4]})` 覆盖该次运行的参数。托管常驻实例可用 `config_schema` 声明列表，通过 `StepClient.configure()` 暂存配置，再用 `StepClient.restart()` 应用。见[实例配置与生命周期](../api/instances.md)。

任务 Stream 的端口和连线在计划编译时确定。相机数量可变时，原语可按相机 ID 发布到独立 Topic，也可以将带来源标识的图像复用到一个已声明的输出端口。内置 `R2R.Perception.CameraStream` 的每个实例采集一个 `device`。

## 3. `inputs` / `outputs`：数据端口

每个端口使用对象声明，包含端口名、类型和通信方法：

```python
"outputs": [
    {"name": "frame", "summary": "图像流", "type": "sensor_msgs/msg/Image",
     "method": "stream", "required": False}
],
"inputs": [
    {"name": "in", "summary": "输入流", "type": "r2r_msgs/msg/Bytes", "required": True}
]
```

字段：
- `name`（必需）：**端口名**，取语义短名（如 `frame`/`in`/`out`）。原语内
  `get_output_stream("frame")` / `get_input_stream("in")` 用它。不要用 `"0"`/`"1"`
  这种下标——代码里难读，也易与任务配置错位。为兼容现有原语，两端仍接受纯数字端口名。
  端口和信号名只含 ASCII 字母、数字和下划线；信号另支持 `"*"` 通配符，各自列表内名称应唯一。
- `summary`：说明。
- `type`：端口的 ROS2 消息类型全名（如 `sensor_msgs/msg/Image`），**必填**，写入时按类型
  校验。缺失、空白或非字符串的 `type` 会使原语声明校验失败。通用载荷可使用
  `r2r_msgs/msg/Bytes`（任意字节）或 `r2r_msgs/msg/Json`（任意 JSON）。
  旧短名会告警后映射（注意 `Custom`/`any` 映射成 Json，不再接受任意二进制）。详见
  [端口数据类型](../data-communication/port-types.md)。
- `method`：传输机制，`stream`（默认）| `rpc`。决定这条连接走流隧道还是
  blob/RPC 依赖通道。详见 [端口 method](../data-communication/overview.md#stream-与-blob)。
- `required`（输入端口）：默认 `true`，计划校验要求步骤绑定该端口。可选输入显式声明
  `required: false`。输出端口可按任务需要接线。

### 端口名 vs 隧道变量名（易错）

spec 里 `inputs`/`outputs` 的 `name` 是**端口名**（原语内用），任务 YAML 里连接
端口用的是**隧道变量名**。两者不同层次：

```python
# 原语 spec —— 端口名 frame
"outputs": [{"name": "frame", ...}]
```
```yaml
# 任务 YAML —— 对象形式 {端口名: 隧道变量名}
outputs: { frame: image_stream }   # 端口 frame → 隧道变量 image_stream
```

**常见错误**：把隧道变量名写进 spec：

```python
"outputs": ["image_stream"]                         # ✗ 这是隧道变量名字符串
"outputs": [{"name": "frame", "type": "sensor_msgs/msg/Image"}]     # ✓ 端口对象
```

> 新原语统一在 spec 的 `inputs`/`outputs` 中声明端口。历史参数
> `stream_inputs=[...]`/`stream_outputs=[...]` 保留旧机制兼容用途，在数组声明写法下不生效。

### 同步返回通道：`result_channels`

一次 `execute()` 或 `serve()` 的业务返回值可以拆成命名通道，供后续步骤按字段绑定。
它与上面的 `outputs` 流端口不同：`outputs` 声明持续传输的 Stream/RPC 端口；
`result_channels` 声明本次调用返回的数据契约。声明后，业务返回值必须是字典，顶层键
应对应已声明通道，必需通道必须存在，值须符合 `type`。失败结果的错误数据不按成功通道校验。

```python
spec={
    "summary": "采集三路相机和关节状态",
    "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
    "result_channels": [
        {"name": "front_image", "type": "object", "summary": "前置相机帧"},
        {"name": "left_wrist_image", "type": "object"},
        {"name": "right_wrist_image", "type": "object"},
        {"name": "joints", "type": "object"},
    ],
}
```

原语直接返回同名键，例如 `return {"front_image": frame, ...}`。通道值可以是业务对象或
Stream/Blob 句柄；大图像通过相应的数据通道传输，结果中保存引用。省略 `result_channels` 保持旧原语行为，
声明空数组则表示成功结果不含业务通道。

### 业务状态与调用结果

handler 返回的普通字典会整体放入成功结果的 `data`，因此 `return {"status": "failed"}` 仍表示运行时成功。业务执行失败时使用 `context.result({"code": "INVALID_INPUT"}, success=False, message="Invalid input")`，使失败进入会话报告并触发相应依赖语义。`status`、`success`、`data` 等业务字段名本身均不改变外层执行状态。

若 `rejected`、`no_match` 等值代表正常完成的业务决策，应把它们作为成功通道返回，并在任务中显式分支。连续发布过部分数据后失败时，错误结果还应包含实际提交数量，供调用方判断恢复方式。完整示例见[业务状态与运行结果](ai-authoring.md#业务状态与运行结果)。

## 4. `waits` / `emits`：信号端口

声明原语会等待 / 发出哪些信号（端口）。系统信号（`__start__`/`__success__`/
`__failure__`/`__progress__`）由框架自动并入。

```python
"emits": [
    {"name": "done", "summary": "处理完成"}          # 自定义信号端口
],
"waits": [
    {"name": "trigger", "summary": "启动触发"},
    {"name": "*", "summary": "任意信号"}             # 通配符：允许等任意信号名
]
```

- 声明后可用**端口模式** `emit_signal("done")` / `wait_signal("trigger")`，框架按
  任务配置的 `emits`/`waits` 映射把端口名翻译成实际信号名。
- 通配符 `"*"` 允许原语用**直接模式**收发任意信号名（不校验）。
- 详见 [signals-and-sync.md](signals-and-sync.md)。

## 5. 完整示例

```python
@r2r.primitive(
    name="R2R.Vision.Detect", version="0.1.0", author="R2R",
    cost=0.5,
    spec={
        "summary": "在图像流上做目标检测，输出检测结果流",
        "args": [
            {"name": "threshold", "type": "float", "default": 0.5,
             "summary": "置信度阈值"}
        ],
        "inputs": [
            {"name": "frame", "summary": "图像流", "type": "sensor_msgs/msg/Image",
             "method": "stream", "required": True}
        ],
        "outputs": [
            {"name": "detections", "summary": "检测结果流", "type": "Detections2D",
             "method": "stream", "required": False}
        ],
        "waits": [],
        "emits": [
            {"name": "done", "summary": "本轮检测完成"}
        ]
    }
)
class R2R_Vision_Detect(R2RPrimitiveBase):
    def execute(self):
        ...
```

## 5.5 可选字段：`environment`（命名环境）

需要让原语跑在特定 Python 版本 / venv 时，在 spec 里声明 `environment`：

```python
spec={
    "summary": "视觉探针",
    "environment": "vision-py311",   # 该原语属命名环境 vision-py311
    "args": [], "inputs": [],
    "outputs": [{"name": "frames", "type": "image"}],
    "waits": [], "emits": [],
}
```

它是原语对「我要在哪个环境跑」的**权威声明**。同时，原语文件必须放在该环境的目录
（`venvs/vision-py311/primitives/`）——daemon 据目录做运行时定位，据 `environment`
声明做校验，两者不一致会被 `lint` 与 daemon 拒绝。不写则属默认环境。

> 完整机制（目录即环境、`r2r env` 命令族、跨设备迁移）见
> [命名环境](../system/environments.md)。

## 6. 未声明与声明无效的区别

使用装饰器的新 Python 原语和新 SDK C++ 包都必须提供完整声明。
Python 装饰器签名中的 `spec=None` 用于 API 兼容，声明校验仍要求六个必需字段及元数据，
缺项会报错。C++ 包执行相同的字段完整性校验。

旧版原语和等待离线工具提取 spec 的目录条目，可表示为
`spec_declared=false` 的 stub。计划校验对这些条目保留存在性检查，使旧任务继续沿用兼容解析。使用新 SDK 的声明执行完整契约校验，
在线计划校验会将声明加载失败报告为 `invalid-primitive-spec` 并附上原因。

## 7. 版本引用与多版本安装

`id` 标识稳定能力，`version` 标识该能力的发布版本，Python 装饰器名称和 C++ 导出 ID 保持稳定 ID。任务可以使用 `action: R2R.Vision.Detect__acme@2.0.0`，或者使用稳定 ID 并增加 `requires: {version: "2.0.0"}`。服务绑定也支持这两种选择方式。

同 ID 不同版本通过 `r2r_cli install` 安装到同一目录时独立保存。首次安装保留无后缀目录，后续不同版本使用 `模块名@版本/`；无版本引用继续使用原有默认安装。SDK 锁定和执行校验使用所选版本，未安装的精确版本不会自动回退。各版本源码可在独立开发目录中维护，沿用原类名和业务接口。

## 下一步

- [signals-and-sync.md](signals-and-sync.md) — waits/emits 怎么用
- [数据通信](../data-communication/README.md) — inputs/outputs 的 type 与 method


## 仲裁与恢复能力

Python 原语覆盖可选 `arbitrate(event, context)` 后，框架生成 `supports_arbitration: true` 与 `arbitration_protocol: r2r.arbitration.v1`。实际方法与显式声明不一致时拒绝加载。仲裁返回契约独立于业务 `result_channels`，字段与 Task 配置见 [Task 仲裁与动态子流程](../tasks/arbitration.md)。

`resumption` 描述恢复能力：`checkpoint_version` 为非空字符串，表示原语可以返回受管检查点；`restartable` 为布尔值，表示原语接受明确的新调用重启。分组选择 `checkpoint` 或 `restart_step` 时会校验声明，设备动作不能通过可重入标记自动重放。检查点封套不占用业务结果通道，资源版本兼容性由原语在恢复入口校验。

## 契约扩展与可信执行

新增能力不增加必填字段，现有六字段及身份元数据继续使用。能力快照、消息依赖与嵌套计划锁由工具自动生成，原语维护同一份 spec。

未知声明字段会被拒绝。描述性元数据使用命名空间化的 `extensions`；端口 `semantic` 可声明单位、坐标、shape 和时间要求，`execution` 描述副作用、幂等、重试和取消保证。请求支持数值范围、长度和受限 ASCII pattern；结果通道可用 `schema` 描述嵌套结构。

完整示例、离线 AI Coding 上下文、计划契约锁定及权限边界见 [原语契约、开发上下文与可信执行](../../../r2r/docs/developer/contracts-and-trust.md)。原语代码仍按可信本机代码运行，声明不会自动建立安全沙箱。
