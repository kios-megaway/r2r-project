# 原语契约、开发上下文与可信执行

R2R 将原语代码视为本机可信代码。Worker 进程隔离用于故障控制；它不构成文件、网络、设备访问沙箱。AI 生成的代码与人工编写的代码使用同一套声明、校验和发布验收流程。接入真实设备前仍需控制器联锁和停机验收。

## 开发流程

已有原语继续使用 `summary/args/inputs/outputs/waits/emits` 六字段及原有身份元数据。新增能力均不增加必填声明，不要求维护第二份能力清单、手写锁文件或为普通执行启动额外服务。

- 参数、端口、请求和结果从现有 spec 读取。`semantic/execution/extensions` 按需要声明；未使用这些字段的原语保留原有调用方式。
- 能力清单、消息定义和计划锁由工具生成，供 AI Coding、离线检查或发布流水线选用。源声明仍是唯一维护入口。
- Worker 环境及资源上限由节点部署者配置，原语作者无需添加启动和权限管理代码。
- SDK 和 Native 使用相同校验规则。错误字段在校验阶段报出，避免拼写错误或未实现的安全声明被静默忽略。

## 声明与扩展

`summary/args/inputs/outputs/waits/emits` 继续完整必填。未知顶层、参数、端口和结果字段报错。`permissions`、`sandbox` 等尚未实现的字段也会报错，不能把声明视为权限限制。

描述性扩展放在 `extensions` 对象中，键使用命名空间，例如 `com.acme.model`。扩展在 SDK、Native 声明和能力目录之间保留，只承载信息，不触发权限授予、执行策略或安全保证。包管理字段 `entry/assets/dependencies` 与 SDK 兼容字段 `stream_inputs/stream_outputs` 保留现有用途。

端口可声明 `semantic`：

```json
{"name":"pose","type":"geometry_msgs/msg/PoseStamped",
 "semantic":{"unit":"m","frame":"map","clock":"robot","shape":[7],"max_age_ms":100,"rate_hz":30}}
```

建议围绕共享消息类型、标准单位和统一坐标约定编写原语，在系统边界使用独立适配器转换，避免为每一对上下游另写协议。

支持 `unit/frame/clock/encoding/shape/max_age_ms/rate_hz`。输入端声明的约束要求生产端提供对应保证。单位、坐标、时钟、编码和 shape 精确匹配；生产端 `max_age_ms` 不大于消费要求，`rate_hz` 不小于消费要求。检查在计划校验阶段完成，不逐帧检查值。声明是作者的保证，实际时效和内容需要集成测试验证。

`execution` 支持：

```json
{"side_effects":["device-motion"],"idempotent":false,"retry":"never","cancellation":"controller_confirmed"}
```

`retry` 为 `never/safe`，`safe` 要求 `idempotent:true`。声明了执行契约后，缺省为禁止自动重试；计划与执行器拒绝与声明冲突的重试配置。`cancellation` 为 `unsupported/cooperative/controller_confirmed`，描述作者提供的保证，不会自动实现设备停止。

## 请求和同步结果

请求与配置的受限 JSON Schema 新增数值上下界 `minimum/maximum/exclusiveMinimum/exclusiveMaximum`，字符串长度 `minLength/maxLength` 和数组长度 `minItems/maxItems`。约束必须配合对应类型使用。长度按 Unicode 字符计数，数组按元素计数。

`pattern` 限于一个锚定 ASCII 字符类，例如 `^[A-Za-z0-9_-]{1,64}$`、`^[0-9]+$`。重复限定支持 `+/*/?/{n}/{n,m}/{n,}`，不支持分组、回溯和任意表达式。拒绝不支持的语法，避免复杂正则进入调用热路径。

`result_channels` 的每个通道可增加 `schema`，递归检查成功返回数据。若同时声明顶层 `type`，它须与 schema 一致。输出校验不修改业务返回值。

## AI Coding 的离线上下文

```python
from r2r import CapabilityClient
import json

snapshot = CapabilityClient().export()
with open('developer-context.json', 'w') as output:
    json.dump(snapshot, output, ensure_ascii=False, indent=2)
```

导出要求完整声明；未解析占位条目会使导出失败。快照保留所有契约及端口引用的消息定义和嵌套依赖，并带确定性的 SHA-256 内容摘要。摘要用于识别上下文，不是制品签名。导出本身只查询能力，但 Python describe 会导入原语模块；不得用它加载不可信代码。

直接从 Daemon 一次生成快照，再离线检查任务，无需整理能力目录：

```bash
python -m r2r.contracts export --output developer-context.json
r2r_cli lint --contracts developer-context.json --tasks tasks.yaml --json
python -m r2r.contracts export --task reception --output plan.locked.json
```

`--task` 从 Daemon 读取已有任务，源文件可以保持 YAML，无需手工转换。SDK 也可使用 `CapabilityClient().lock("reception")`，或向 `lock()` 传入计划字典。任务锁定只解析实际引用的原语，其他原语的导入或声明问题不会阻塞当前任务。

离线 lint 读取快照中的完整声明和消息定义，不加载 Python 模块或 Native 插件；它验证快照描述的接口，部署前仍需由实际执行节点复核。

也可以处理已保存的 JSON 能力目录，全程不导入原语：

```bash
python -m r2r.contracts export catalog.json --output developer-context.json
python -m r2r.contracts export catalog.json --plan plan.json --output plan.locked.json
python -m r2r.contracts diff before.json after.json
```

`diff` 的两个输入为完整的单个原语声明 JSON。它对接口变化保守报告，退出码 1 表示需要兼容性审查，不能据此推断变化一定破坏兼容。只增加版本号不会掩盖接口变化。

锁定计划为每个 action 写入 `requires.version` 和完整 `requires.contract`。计划校验与执行节点启动调用前均复核，阻止版本或声明漂移。它不锁定实现代码、模型内容、外部依赖或系统镜像；可复现部署仍需制品摘要、模型资源描述和环境锁文件。生成器递归覆盖共享 service、子流程、foreach、仲裁准备图与 Milestone 评估器；内部实例转换保留这些锁，无需另写一份定义。

Milestone 默认继续使用内置评估原语，可通过 `milestone.evaluator.primitive` 选择遵循同一输入及参数契约的替代评估器，锁定工具自动覆盖该选择。目标来源仍受现有单会话冻结协议约束。

规划 Sidecar 保留简短能力索引，并向模型提供 `describe_primitive` 工具按需读取完整声明。代码生成器应取得完整契约与相关类型定义，不能只依赖摘要。

## 原语版本共存

原语声明中的 `id` 保持稳定，`version` 标识发布版本。任务引用可以写为 `R2R.Vision.Detect__acme@2.0.0`，也可以继续使用稳定 ID 并通过 `requires.version` 指定精确版本：

```yaml
steps:
  - step_id: legacy
    action: R2R.Vision.Detect__acme
    requires:
      version: "1.0.0"
  - step_id: current
    action: R2R.Vision.Detect__acme@2.0.0
```

这两种写法共用版本选择与执行校验；同时填写时必须一致。服务绑定的 `primitive` 同样支持 `ID@version`，也可以在绑定上填写 `requires.version`。原语作者仍只维护原有的 `id` 和 `version`，Python 类名、装饰器名称以及 C++ 插件导出的 ID 不加版本后缀。

首次安装保留原有无后缀目录。再次安装同 ID 的其他版本时，CLI 自动使用 `R2R_Vision_Detect__acme@2.0.0/`，保留旧安装。相同目标版本已存在时需要 `--force`，该选项只替换目标版本；不会因为安装另一个版本而更新默认版本。包也可以直接存放在带版本后缀的目录中，目录后缀必须与声明一致。版本引用允许 1–128 个 ASCII 字符，以字母或数字开头，其余字符为字母、数字、点、下划线、加号或连字符，不支持版本范围或 `latest` 的自动解析。

未指定版本的任务继续使用原有无后缀安装，不自动选择最新版本。`describe ID@version` 可以定位无后缀安装声明的相同版本；找不到精确版本时拒绝执行，不回退到另一个版本。Python 各版本使用独立模块命名空间和实例键，保留包内相对导入；C++ 各版本使用独立 Native Worker 环境，并共享节点原有的进程预算。

`list primitives --warm` 返回各安装的稳定 `id`、`version` 和可调用的 `reference`，CLI 展示与补全保留版本后缀。SDK 的 `CapabilityClient.describe("ID@version")`、`export()` 和 `lock()` 支持多版本。在线锁定沿用 Daemon 当前默认安装；离线目录包含同 ID 多版本时，需要在计划中指定版本，或显式向 `lock_plan(..., default_versions={...})` 提供默认映射，避免依赖目录顺序。

集群竞价在调用策略前检查本节点是否提供精确版本，策略继续按稳定能力 ID 评分，重新竞价也保留版本引用。声明、契约和结果校验使用所选版本。版本选择发生在任务编译、竞价和调用启动阶段，消息传输及原语业务循环不进行版本扫描或制品哈希计算。

源码开发目录与安装目录可以分开：不同版本在各自源码目录中开发、打包，再安装到同一原语目录。默认归档名包含 `@version`，例如 `R2R_Vision_Detect__acme@2.0.0.tar.gz`；`--out` 可覆盖归档名。

## Worker 启动约束

以下环境变量由节点部署者设置，对本 Daemon 启动的 Python 和 Native Worker 生效，普通调用不重复执行检查：

| 变量 | 含义 |
| --- | --- |
| `R2R_WORKER_ENV_ALLOWLIST` | 逗号分隔的可继承变量名；未设置时保留兼容继承。空值表示只保留运行必需变量。 |
| `R2R_WORKER_MEMORY_BYTES` | Worker 地址空间硬上限，基于 `RLIMIT_AS`。 |
| `R2R_WORKER_CPU_SECONDS` | Worker 累计 CPU 秒数硬上限，基于 `RLIMIT_CPU`。 |
| `R2R_WORKER_OPEN_FILES` | Worker 文件描述符硬上限，至少 12。 |
| `R2R_WORKER_NO_NEW_PRIVS=1` | 阻止 exec 获得新的权限。 |

allowlist 始终允许解释器、动态库路径和编码设置；`R2R_ZENOH_CONFIG` 等内部运行信息由父进程单独注入。限制失败时 Worker 不执行用户代码。CPU 上限对复用 Worker 的累计生命周期生效，内存上限不等于 RSS、GPU 或整棵子进程树配额。需要这些隔离时使用节点容器或系统服务 cgroup，并配置文件、网络、设备访问限制。

这些设置减少意外资源耗尽与凭据继承，仍不提供不可信代码沙箱。

## 集群 RPC 认证

`security.require_auth:true` 启用版本化认证帧，绑定目标 selector、发送者、时间戳、随机 nonce 和完整二进制请求体。文件、Blob 和普通 RPC 统一在处理前验签；拒绝篡改、跨目标复用和进程生命周期内的请求重放。

nonce 由随机发送实例标识和递增序号组成。每个发送实例使用 4096 位滑动窗口，在窗口内接受乱序、拒绝重复和过旧序号；持续请求不累积逐请求缓存。最多保留 65536 个发送实例，满时拒绝新实例，空闲超过 601 秒后定期回收。接收节点重启不保留窗口。时间窗为正负 300 秒。密钥申请维持独立的 bootstrap 校验。共享集群密钥不提供每个节点的细粒度权限隔离。响应与自由数据流的完整性、保密性仍取决于加密和传输配置。

`security.encrypt:true` 采用兼容明文的载荷加密策略：持有会话密钥后发送 AES-256-GCM 帧，发送端尚未领到密钥时仍发送明文；接收端接受非加密帧，对缺钥或认证失败的加密帧予以丢弃。`require_auth` 独立校验 RPC 请求，因此生产部署应分别检查认证、密钥就绪和实际链路加密状态。严格保密的链路由部署层配置 VPN/TLS 隧道及访问控制。

启用认证的集群必须统一升级，旧 RPC 认证信封不能代替新帧。认证关闭时保持原请求格式和快速路径。

## 验证建议

框架统一执行声明、请求、成功结果与计划契约检查，新增检查随现有测试运行，不要求开发者另外维护契约测试清单。原语业务测试可根据实际依赖覆盖正常调用、非法输入、成功输出结构、部分初始化失败、取消和清理、复用调用，以及 mock 上下游组合。用 `r2r.testing.invoke/PrimitiveTest` 执行 Python 本地测试，路由、故障恢复、设备停止使用实际 Worker 与控制器集成测试。记录普通模式的性能基线，调试、监控和抓包开销分别测量。

C++ Native SDK 已提供 `serve/arbitrate`、请求身份、请求级取消、显式结果、checkpoint、停止回执，以及配置与安全重启。服务能力从实际导出方法生成，普通 `execute()` 与旧 ABI 保留。接口映射、测试范围和语言差异见[Python 与 C++ 请求原语](native-handlers.md)。ROS Service/Action 已提供双向桥接、稳定请求身份、反馈与取消、可选持久化账本。配置、QoS 与时间坐标契约见 [ROS 请求接口](../../ros2/services-actions.md)。

普通 SDK 调用的基线、原始测量与复现方法见[原语编写接口性能验证](authoring-performance.md)。
