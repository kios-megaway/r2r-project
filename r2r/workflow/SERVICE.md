# Workflow 服务与 Python 受管动作

0.7 的流程服务由 Daemon 托管。业务流程引用已注册的能力，能力通过部署绑定调用受管动作。
Python 受管动作在独立常驻 Worker 中执行，流程记录和设备授权保存在同一份 SQLite 日志中。
旧 Task、Operation、Job 和原有 Worker 池继续按原来的接口运行。
旧 Task 直接驱动设备时不会自动参与新授权互斥，接入同一设备的业务应统一经受管设备入口执行。

## 快速创建和运行

从源码根目录构建后执行：

```bash
build/bin/r2r_cli new managed-action R2R.Demo.Echo \
  --author acme --version 0.1.0 --dir managed-actions

build/bin/r2r_daemon config/r2r_config.yaml \
  --workflow-config managed-actions/R2R_Demo_Echo__acme/deployment.json
```

另一个终端启动流程：

```bash
build/bin/r2r_cli workflow definitions --json
build/bin/r2r_cli workflow run example \
  --input managed-actions/R2R_Demo_Echo__acme/input.json \
  --request-key example_001 --wait --json
```

脚手架生成 `primitive.py`、`deployment.json`、`workflow.json`、`capabilities.json`、
`bindings.json`、`input.json` 和 README。示例只进行字符串回传，可以直接运行。
第三方 ID 自动拼接 `__author`，作者标识沿用现有脚手架规则：只含 ASCII 字母和数字，区分大小写，
显式后缀必须与 `--author` 一致。官方无后缀 ID 使用 `--official`。版本单独声明。

Daemon 参数 `--workflow-config` 显式启用服务，配置路径相对启动目录解析。
`--workflow-python /path/to/python3` 可指定安装了业务依赖的解释器；开发及特殊安装布局可用
`--workflow-root /path/to/r2r` 指定包含 `workflow/` 的源码或分发目录。
默认先从 Daemon 安装目录查找模块，再使用构建时记录的源码目录。
分发启动脚本支持 `./run.sh [节点配置] --workflow-config FILE` 并选择包内默认 Python；
直接运行分发 Daemon 时也会读取 VERSION 的 `default_python`。显式 `--workflow-python` 优先。
解释器和设备 SDK 的环境由部署者准备，本批次不使用旧 Worker 池的命名环境调度。

## 执行链路与部署边界

```mermaid
flowchart LR
  CLI[CLI 或已有 Daemon 客户端] --> D[Daemon 鉴权与命令路由]
  D --> S[持久 Workflow 服务]
  S --> A[动作日志与设备授权]
  S --> W[Python 受管 Worker]
  W --> R[资源加载与缓存]
  W --> B[execute / query / cancel]
  B --> V[设备驱动]
  W -->|命令入口校验| A
```

Daemon 通过持久的本地 RPC 连接管理流程服务；服务为每个受管目标启动一个常驻 Python Worker。
Worker 使用私有 Unix socket，拥有独立动作日志，并在重启后禁止重放已入账的调用。
每次设备命令入口须通过 `context.verify_authority()` 向当前协调服务核验授权。
校验要求动作仍处于 RUNNING、未请求取消、设备集合一致，且授权代数和 fence 仍有效。

`deployment.json` 是部署者维护的可信配置，允许指定本地模块和工厂函数。流程、能力绑定、
CLI 启动请求只能引用已注册的目标，不能指定任意模块或脚本。示例：

```json
{
  "schema_version": "r2r.workflow.deployment.v1",
  "state_dir": "state",
  "workflows": {
    "reception": {
      "workflow": "workflow.json",
      "capabilities": "capabilities.json",
      "bindings": "bindings.json",
      "subflows": []
    }
  },
  "targets": {
    "R2R.VLA.Inference__acme": {
      "factory": {"module": "primitive.py", "factory": "create"},
      "author": "acme",
      "version": "1",
      "input_schema": {"type": "object", "properties": {}, "additionalProperties": false},
      "output_schema": {"type": "object", "properties": {}, "additionalProperties": false},
      "devices": ["reception_robot/arm"],
      "resources": ["policy", "robot"],
      "options": {}
    }
  },
  "resources": ["resources/policy/1/resource.json", "resources/robot/1/resource.json"],
  "max_resource_entries": 8,
  "stop_timeout_s": 1
}
```

此片段展示配置结构，流程、资源描述和工厂需由工程提供。所有文件路径相对部署文件目录解析。
`state_dir` 必须为当前用户所有且权限为 0700，路径需足够短以容纳 Unix socket（完整 socket 路径最多 100 字节）。
同一目录只允许一个协调服务写入；同一设备只能由同一权威目录管理。
为同一物理设备创建多个独立目录，无法得到全局互斥。多机统一设备权威留待后续实现。

每个目标包含标准 `input_schema`、`output_schema`、精确设备集合、资源别名以及版本。
绑定的设备和资源别名必须与目标声明一致。部署内容和入口模块摘要参与 Worker 身份，已有 Worker 身份不一致时，
启动拒绝直接复用。升级前先解决未决动作并正常停止 Worker，再修改部署和实现。
间接导入的依赖变化还需通过发布版本管理，入口文件摘要不代替完整软件供应链身份。

## 原语开发流程

1. 通过 `new managed-action` 生成模板，在能力契约中声明输入和业务输出。
2. 在 `deployment.json` 中注册工厂、版本、设备和资源别名，在绑定中选择资源版本及指纹。
3. 实现异步 `execute(context, inputs)`、`query(invocation_id)` 和 `cancel(invocation_id)`。
4. 用 Daemon 和 CLI 验证正常执行、取消、设备争用、资源失败和重启查询，再接入设备驱动。

工厂形式为 `create(options)`，返回实现三个异步方法的对象。
入口模块作为独立包导入，内部模块可使用 `from .helper import ...`，避免不同原语的同名模块互相覆盖。Worker 启动时调用一次工厂，
模型、驱动连接及缓存可在该进程中复用。此模板由受管 Worker 根据部署文件导入，
当前不进入旧 Task 的 `@r2r.primitive` 扫描和 `execute()` 调用路径。已有计算原语可以在适配实现内部复用；
旧 Operation 的全局取消不能替代受管动作的单次停止确认。

```python
from workflow import receipt

class RobotAction:
    def __init__(self, driver):
        self.driver = driver

    async def execute(self, context, inputs):
        policy = context.resource('policy')
        context.verify_authority()
        # 驱动必须保存动作 ID，并在实际发送控制指令的入口校验控制权。
        result = await self.driver.execute(
            invocation_id=context.invocation_id,
            policy=policy,
            inputs=inputs,
            verify_authority=context.verify_authority,
        )
        # result 应由驱动确认设备静止后生成。
        return result

    async def query(self, invocation_id):
        return await self.driver.query(invocation_id)

    async def cancel(self, invocation_id):
        return await self.driver.cancel_and_confirm_stopped(invocation_id)
```

上例中的 driver 是开发者提供的设备接口。三个方法返回
`r2r.action.receipt.v1` 回执，包含原动作 ID、状态、输出和 `stopped`：

- `COMPLETED`、`FAILED`、`CANCELLED` 必须带 `stopped=True`。
- `RUNNING`、`UNKNOWN` 带 `stopped=False`。
- 完成输出必须满足能力契约；错误动作 ID、非法状态或输出不能释放设备。

收到停止请求不等于设备停止。驱动无法确认时返回 UNKNOWN，服务保留设备占用，
实例进入 NEEDS_ATTENTION。协程取消、进程退出和等待超时都不能作为停止证据。
设备动作可跨 Worker 重启持续时，`query()` 必须查询驱动或设备的持久状态。
进程内字典只适用于纯计算或模拟示例。

`verify_authority()` 是同步的本地 RPC，最长等待两秒，异常时必须停止发出新指令。
设备驱动应在真正发送指令时使用校验回调；单纯在业务入口调用一次无法约束其后已经排队的设备命令。
本实现提供本机授权核验边界，仍需具体驱动履行命令入口和停止确认契约。

## 任意资源的加载与共享

资源描述和 `ResourceManager` 保持原有通用协议，既可用于权重、配置，也可用于其他自定义对象。
协调服务使用新增 `ResourceManager.inspect()` 解析资源、验证内容指纹并计算缓存身份，
不调用实际 `load()`；Worker 使用 `acquire()` 加载资源，再核对指纹、描述摘要与缓存身份。
资源准备在设备执行前完成，校验失败时不会进入原语设备动作。

Worker 通过 `context.resource(alias)` 获取加载对象。多个能力绑定同一目标时，
相同配置或权重可命中该 Worker 的资源缓存；为同一 `policy` 别名绑定不同资源即可切换 VLA 权重。
不同原语也可引用同一个资源 ID/版本，但各 Worker 分别维护对象缓存，GPU 对象不跨进程共享。

自定义加载器和解析器通过部署文件的可选 `resource_setup` 注册：

```json
{"resource_setup": {"module": "resource_loaders.py", "factory": "register"}}
```

`register(manager)` 调用现有 `register_loader` / `register_resolver`。
该注册函数会在协调服务和 Worker 启动时各调用一次，因此只负责注册，重型对象放在加载器的 `load()` 内创建。
同一目标的资源目录由 `resources` 显式列出。内容在使用期间应保持不可变。
指纹获取和绑定格式见 [受管动作资源绑定](MANAGED_ACTIONS.md)。

## CLI 与 Daemon 接口

命令同时支持现有 Unix socket 和 WebSocket 连接参数，Tab 补全涵盖子命令、流程名、运行 ID 和文件参数。
设置 `local_auth` 后，启动、取消、核对和事件投递沿用 Daemon 的 token 校验。
定义、实例、事件、调用记录和设备状态查询沿用现有只读命令策略。

| CLI | Daemon command | 关键参数 |
| --- | --- | --- |
| `workflow definitions` | `workflow_definitions` | 无 |
| `workflow run NAME --input FILE --request-key KEY [--wait]` | `workflow_start` | workflow, input, request_key |
| `workflow get RUN_ID` | `workflow_get` | run_id |
| `workflow list [--limit N]` | `workflow_list` | limit |
| `workflow cancel RUN_ID` | `workflow_cancel` | run_id |
| `workflow reconcile RUN_ID [--cancel]` | `workflow_reconcile` | run_id, cancel |
| `workflow publish EVENT --correlation KEY --event-id ID --payload FILE [--ttl SECONDS]` | `workflow_publish` | event, correlation, event_id, payload, ttl_s |
| `workflow events RUN_ID [--after CURSOR] [--limit N]` | `workflow_events` | run_id, after, limit |
| `workflow calls RUN_ID` | `workflow_calls` | run_id |
| `workflow devices` | `workflow_devices` | 无 |

输入和事件载荷使用 JSON 文件，最大 64 KiB。`--wait` 在客户端轮询，断开客户端不会停止流程。
相同请求键、定义 revision 和输入复用原实例，改变输入或定义则冲突。
`events` 返回 `next_cursor`，客户端用它增量读取，当前使用轮询，不提供 WebSocket 主动推送。

## 关闭、重启与核对

Daemon 正常关闭时，先结束流程观察并定向请求受管动作停止，再关闭旧 Job 和任务服务。
收到有效停止回执才释放设备。无未决动作的 Worker 正常退出。
未确认停止的 Worker 保留运行，以便继续查询设备并保留资源，不能把强杀 Worker 当作停止设备。
对应 PID 和日志可从私有目录中的 `w-*.sock` 与 `w-*.sock.log` 检查。

协调服务重启后，未决实例保持 NEEDS_ATTENTION，设备占用从日志恢复，旧授权失效。
身份一致的 Worker 可以重新连接；查询或取消时发现 Worker 不可达会尝试重建查询端点。
Worker 重启后同一个动作 ID 不重新执行，只允许查询和取消。
调用 `workflow reconcile RUN_ID` 核对旧动作，全部确认停止后结束为 FAILED；
显式 `--cancel` 则结束为 CANCELLED。该操作不恢复执行后续业务节点。

当前受管通道使用本地 Unix socket，一个目标对应一个常驻 Python Worker。
既有池的自动扩缩、CPU 亲和性和 C++ 受管模板尚未接入该通道。
生产设备驱动、跨机器设备权威、流程断点续跑、Studio 编排及部署热重载仍需后续实现。
