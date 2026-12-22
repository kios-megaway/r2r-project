# 受管动作、设备授权与资源固定

第三批增加独立的单动作控制接口，处理已提交动作的查询、停止确认、设备占用和资源固定。
本批提供本机 ActionController 和可注入的设备后端，继续保持 Task/DAG、OperationPipeline 与
`submit_goal` 的原有语义。第四批已增加 Daemon 服务与独立 Python 受管 Worker，接入见 [服务开发手册](SERVICE.md)。业务自动续跑仍待后续实现。

## 原语和设备开发者的接入流程

1. 为导航、VLA 或操作设备实现异步 `execute`、`query`、`cancel` 三个方法。
2. 用 `ManagedTarget` 注册精确实现 ID、输入输出契约、实际设备集合和资源别名。
3. 将原有资源描述文件通过 `ResourceSpec.from_file()` 加入 `ResourceCatalog`。
4. 部署绑定选择 `managed_action`，写明设备与资源版本、内容指纹。校验绑定后用 mock 验证成功、取消和未知结果。
5. 设备控制入口执行授权检查；取消/查询必须依据设备实际状态返回停止证明，再连接真实驱动。

原语作者可以将现有算法或设备客户端封装在该接口中。适配层显式注册业务代码，不在流程文件里 import
原语模块，也不会在协调器内自动调用任意原语的 `execute()` 来替代 Worker 管理。

可直接运行的模型策略切换示例位于
[managed/demo.py](../examples/reception_workflow/managed/demo.py)。它通过同一个 mock VLA 后端
依次选择开门与咖啡策略，共用机器人配置，展示资源目录、部署绑定及取消核对过程。

## 绑定与注册

```yaml
schema_version: r2r.workflow.bindings.v1
capabilities:
  open_door:
    adapter: managed_action
    config:
      target: R2R.VLA.ManagedMock__acme
      version: '1'
    devices:
      - reception_robot/arm
    resources:
      policy:
        resource: door-policy
        version: '1'
        fingerprint: 5ae2e610e0ba753663d6566583435e2a36170d0659ef0668f99fea4595de98f0
      robot:
        resource: robot-config
        version: '1'
        fingerprint: f92373f2ea91cde6491d0feac55a75a95d87554639f333ea450fd7e282e8bc44
```

`target` 为应用注册的精确实现 ID，作者后缀沿用 `__author` 规则；`config.version` 单独固定实现版本，
需与 ManagedTarget 的 version 一致，默认注册版本为 `"1"`。设备和资源声明必须与注册目标完全匹配，
省略手臂或模型声明会在创建实例之前报错。`devices` 和 `resources` 是受管绑定的执行约束，
与早期 mock `config.resources` 中仅用于展示的标识不同。

```python
from r2r.resources import ResourceManager, ResourceSpec
from workflow import (
    ActionController, ManagedActionAdapter, ManagedTarget,
    ResourceCatalog, RunStore, WorkflowRuntime,
)

# backend 为应用提供的设备后端；输入输出契约与能力目录使用同一 schema 子集。
manager = ResourceManager(package_root, max_entries=4)
catalog = ResourceCatalog(manager, [ResourceSpec.from_file(path) for path in resource_descriptors])
store = RunStore("state/workflows.sqlite")
controller = ActionController(store, {
    exact_implementation_id: ManagedTarget(
        backend, input_schema, output_schema,
        devices=("reception_robot/arm",), resources=("policy", "robot"),
    )
}, resources=catalog)
runtime = WorkflowRuntime(store, {"managed_action": ManagedActionAdapter(controller)})
```

本机控制器与执行器必须使用同一个 RunStore，并共享其中唯一的设备授权方。
应用应先关闭 runtime，再调用 `await controller.close()`，检查返回的 `unresolved`。
存在未确认动作或尚在加载的资源时，需要保留控制器、状态库和资源管理器，继续查询或处理后端故障。
确认清理完成后才能关闭状态库和资源管理器。示例使用受控 mock 完成这一生命周期。

## 标准动作回执

接口固定使用 `r2r.action.receipt.v1`，结构 schema 在
[action-receipt-v1.schema.json](../schemas/action-receipt-v1.schema.json)：

```python
from workflow import receipt

class DeviceBackend:
    async def execute(self, context, inputs):
        context.verify_authority()
        model = context.resource("policy")
        # 下方方法由具体设备客户端实现，应使用 invocation_id 关联请求。
        result = await device.perform(inputs, model, request_id=context.invocation_id)
        return receipt(context.invocation_id, "COMPLETED", output=result, stopped=True)

    async def query(self, invocation_id):
        state = await device.query(invocation_id)
        return state.to_r2r_receipt()

    async def cancel(self, invocation_id):
        state = await device.stop_and_confirm(invocation_id)
        return state.to_r2r_receipt()
```

以上 `device`、`perform`、`query` 等是应用驱动的接口示意。`stopped=True` 必须来自设备控制器对动作已结束、
不会继续产生控制输出的确认，不能因为停止观察结果、协程被取消或租约过期就填写 true。

| status | stopped | 含义 |
| --- | --- | --- |
| COMPLETED | true | 动作完成且已停止，output 符合输出契约 |
| FAILED | true | 动作明确失败且已停止 |
| CANCELLED | true | 动作被取消且已停止 |
| RUNNING | false | 仍在执行 |
| UNKNOWN | false | 无法确认结果或停止状态 |

回执必须包含正确的 invocation ID，错误关联或错误输出都不能释放设备。
query 和 cancel 按同一个调用 ID 操作，不生成新 ID，不重发原动作。后端应支持重复查询和幂等停止请求。
终态事实保持不变，后续矛盾回执作为 `ACTION_LATE_RECEIPT` 记录。

WorkflowRuntime 的等待协程与实际动作任务分开。工作流停止观察不会自动杀死控制任务。
取消必须先得到后端停止回执，再等待本机后端协程退出，之后才能释放设备和资源。
后端未确认、回执丢失或协程未退出时，实例保持 `NEEDS_ATTENTION`，占用不会因超时被清除。

## 设备占用与授权检查

设备 ID 明确标识同一物理控制范围，例如 `reception_robot/arm`、`reception_robot/base`。
同一授权方下，同一设备同时只能属于一个动作，多设备获取为原子操作，冲突时拒绝本次动作。
并行分支中可静态确定的共享设备会在编译时拒绝，包含子流程内的引用；该检查采用可能设备集合的并集，
条件互斥但使用同一设备的分支也可能被保守拒绝，可调整为顺序或独立子流程。

实际动作入口先获得与 invocation ID 绑定的 generation 和递增 fence，再做校验。
后端可以通过 `context.grants` 读取授权，通过 `context.verify_authority()` 验证当前控制权。
真实控制器应在每次命令进入设备时检查授权；远程后端应在设备端实现等价校验，不能只在发送端保存一份锁。

generation 随本机控制器重建而递增，旧授权失效，但旧占用仍保留。只有同一动作的终态停止事实才能解锁，
回执入库、释放占用和记录回执事件使用同一事务。没有自动租约到期释放，没有基于心跳丢失推断设备停止。

此实现约束同一个本机权威状态库。多个独立数据库、旁路驱动或不检查授权的设备入口不受其统一协调，
部署时须让同一设备的调用集中到同一控制入口。本批没有实现多协调器分布式授权服务。

## 资源固定、共享与切换

资源仍使用现有 ResourceSpec、ResourceManager、Resolver 和 Loader。绑定指定资源 ID、版本和
解析器生成的内容 fingerprint，文件/目录解析器使用 SHA-256；其他资源解析器可以使用自己的稳定指纹。
可选的 `spec_digest` 进一步固定完整解析后描述，包括 loader、options 和 URI。

应用可以用 `catalog.pin(resource_id, version)` 生成包含内容指纹和 spec_digest 的绑定值。
这个显式操作会 acquire 一次资源再释放，用于验证和预热，不会下发设备动作；资源本身的 Loader 行为仍由应用负责。
描述中包含本机绝对 URI 时，spec_digest 也与本机部署位置关联，迁移后应重新生成部署锁定值。

动作控制任务先在线程执行器中加载资源、核对版本与指纹，再获取设备授权和调用后端。
内容变化、描述不匹配或加载失败都会在动作派发前失败，部分加载的引用会被清理。
`RESOURCES_PINNED` 记录每个别名实际使用的版本、内容指纹、描述摘要和 cache key，然后才记录 `ACTION_DISPATCHED`。

后端通过 `context.resource(alias)` 取得加载对象，通过 `context.resource_facts` 查询此次绑定事实。
模型和配置对象不写入工作流上下文或 SQLite。动作尚未确认停止时保留资源 lease，完成核对后才释放。
缓存中的空闲对象按原 ResourceManager 预算和淘汰规则管理；资源文件在使用期间应保持不可变。

不同能力或不同调用可以使用同一 ResourceSpec。共享同一个 ResourceManager、同一缓存键时复用加载对象，
每次调用持有独立 lease；策略切换可以为 policy 别名选择不同固定资源，robot 配置继续复用。
这不等于跨进程共享模型对象，跨进程复用仍需部署公共推理服务。

## 按实例取消与重启核对

```python
cancelled = await runtime.cancel(run_id)
reconciled = await runtime.reconcile(run_id)
```

`cancel` 只停止指定实例和其已关联动作，不调用 daemon 的全局取消。纯等待可以直接取消；受管动作需要停止确认。
收到确认的实例以 `CANCELLED` 结束，取消过程中设备已经完成的事实仍保存在动作记录里，不能解释成物理回滚。
晚到的成功结果不会放行已取消作用域的下游。

重新打开状态库时，遗留业务实例进入 `NEEDS_ATTENTION`，未确认动作进入 UNKNOWN，设备占用保持。
`reconcile` 读取当时固定的调用配置和 ID，只向对应后端 query，不 submit、不加载新策略，也不继续旧流程。
遗留动作全部得到终态停止确认后，将旧实例关闭为 `FAILED/RECONCILED_STOPPED`。
需要同时请求停止时使用 `await runtime.reconcile(run_id, cancel=True)` 或对旧实例调用 cancel，
确认后状态为 `CANCELLED/RECONCILED_CANCELLED`。部分动作未知则继续待确认。

只有已写意图、尚未进入此权威控制器的动作，可以根据控制器中没有接纳记录判定为未提交。
缺少查询协议的旧 FunctionAdapter、完整 Operation task 的未知结果，仍不能凭重启推断成功或停止。
本批恢复接口用于核对事实和关闭实例，自动续跑、控制流检查点及业务补偿仍留待后续实现。

## 查询和验证

本地只读查询：

```bash
python3 -m workflow calls RUN_ID --store state/workflows.sqlite
python3 -m workflow devices --store state/workflows.sqlite
python3 -m workflow events RUN_ID --store state/workflows.sqlite
```

这些命令读取持久记录，不能替代设备端实时 query，也不会创建控制器或发起动作。
尚未新增远程 workflow 服务 API、C++ CLI REPL 控制入口或生产设备驱动。

测试覆盖同设备并行冲突、运行时争用、权重漂移、部分准备时取消、停止确认丢失、错误回执 ID、
取消与完成竞态、单实例定向取消，以及真实子进程崩溃后授权失效、保留占用、仅查询不重放。
