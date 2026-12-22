# 外部 API 与资源管理

从应用管理模型资源时，先把固定文件导入节点，再给实际服务实例绑定配置，最后由原语加载器在 Worker 中创建模型对象。应用可以沿用 Daemon 的 WebSocket 或 Unix Socket 连接，通过统一请求格式执行导入、查询和资源切换。连接与操作流程见[开发者接口](../../../r2r/docs/developer/api.md)、[生命周期管理](instances.md)和[任务管理](../tasks/registry.md)。

## 统一请求与响应

两个传输入口使用相同的 JSON 请求格式：Unix Socket 在 JSON 前增加四字节网络字节序长度，WebSocket 则通过每条消息传输一个 JSON 对象。推荐请求格式如下：

```json
{
  "schema_version": "r2r.api.request.v1",
  "request_id": "transport-uuid",
  "command": "resource_get",
  "params": {
    "package_id": "64位小写SHA256",
    "__token": "启用local_auth时填写"
  }
}
```

| 字段 | 规则 |
|---|---|
| `schema_version` | 新客户端填写 `r2r.api.request.v1`；兼容旧客户端省略；其他版本拒绝 |
| `command` | 沿用现有命令名；新增资源命令使用 `resource_*`，步骤命令使用 `step_*` |
| 顶层 `request_id` | 关联本次传输，UTF-8 编码后最多 128 字节；响应原样回传；SDK 自动生成 UUID |
| `params` | JSON 对象，省略时为 `{}`；业务参数和 `__token` 均放在这里 |
| `params.request_id` | 修改操作的幂等标识；与顶层传输 ID 分开；同一次操作重试沿用该值 |

顶层传输 `request_id` 的字节限制独立于各操作身份的字符规则。JSON Schema 的 `maxLength: 128` 检查字符数，Daemon 另外检查 UTF-8 字节数。例如 43 个汉字占 129 字节，会被拒绝；客户端宜使用 SDK 默认生成的 ASCII UUID。`resource_import`、调试控制和持久化启动各自的业务 ID 规则见对应接口。

所有正常命令应答、命令拒绝和协议错误使用统一响应结构。WebSocket 的任务事件推送仍使用事件协议。

```json
{
  "schema_version": "r2r.api.response.v1",
  "request_id": "transport-uuid",
  "success": false,
  "message": "Step management response",
  "data": {"accepted": false, "code": "REVISION_CONFLICT", "state": {}},
  "error": {
    "code": "REVISION_CONFLICT",
    "message": "Step management response",
    "details": {"accepted": false, "code": "REVISION_CONFLICT", "state": {}},
    "retryable": false
  }
}
```

统一响应保留旧客户端使用的 `success`、`message` 和 `data`，原本返回数组或标量的查询也保持其 `data` 形状；成功时，`error` 为 `null`。步骤管理的拒绝响应已由 `success: true` 内嵌 `accepted: false` 改为统一返回 `success: false`，调用方应据此调整错误分支。

`success: true` 表示查询或操作受理成功。对于异步重启，受理后还需持续检查 `data.operation.status`，直到进入 `SUCCEEDED`、`FAILED` 或 `CANCELLED` 终态。`operation_id` 与幂等 `request_id` 当前相同，原有客户端可继续通过 `request_id` 轮询。

文件传输使用进度帧，并沿用 `data.is_final` 标识传输是否结束。

错误统一提供 `error.code/message/details/retryable`，其中 `error.code` 供业务逻辑选择处理分支，`message` 供界面展示错误说明。旧命令以 `COMMAND_FAILED` 表达通用失败，资源与步骤管理入口则提供细分错误码。请求与响应的 JSON Schema 位于 `r2r/schemas/daemon-api-{request,response}-v1.schema.json`。

## 资源包与加载实例

资源包中的文件可供不同原语复用，加载后的模型实例则属于运行它的原语。相应地，导入 API 负责文件快照、校验和安装，原语的 `ResourceLoader` 负责创建和释放实际对象。任意资源类型都可以复用这套流程，`kind` 和 `loader` 的含义由开发者约定。

导入使用独立资源包的现有目录格式：

```text
my-policy/
├── resource.json
└── files/
    └── weights.json
```

```json
{
  "schema_version": "r2r.resource.v1",
  "id": "grasp-policy",
  "kind": "weights",
  "version": "1.0.0",
  "uri": "bundle://files/weights.json",
  "loader": "json"
}
```

示例使用内容为 `{"scale": 2.0, "bias": 1.0}` 的 JSON 权重；真实 VLA 可使用目录 URI、权重分片和模型配置，并声明应用加载器名称。应用加载器在原语内工作，安装资源时不会导入用户 Python 模块，也不要求 Daemon 安装 PyTorch。

资源管理流程如下：

```mermaid
sequenceDiagram
    participant Client as 外部客户端
    participant Daemon as 原语所在节点 Daemon
    participant Store as 节点资源仓库
    participant Owner as 原语 Worker
    Client->>Daemon: resource_import(source, request_id)
    Daemon->>Store: 临时目录快照、摘要校验、原子发布
    Daemon-->>Client: package_id / resource://package_id
    Client->>Daemon: step_bind_resource(field, package_id, expected_revision)
    Daemon->>Owner: 暂存指定配置字段
    Owner-->>Client: desired_revision / restart_required
    Client->>Daemon: step_restart(expected_revision, expected_generation)
    Daemon->>Owner: 在当前请求结束后重启资源
    Owner->>Owner: teardown → 释放资源 → configure → setup / acquire
    Client->>Daemon: step_get
    Daemon-->>Client: 状态、期望绑定、已应用绑定、操作结果
```

安装目录按完整包内容的摘要命名，引用格式为 `resource://<64位小写SHA256>`，因此相同内容不会重复安装，更换版本、文件或加载选项则会形成不同资源标识。安装过程会将实际载荷的 SHA-256 固定到描述文件中，加载器取得资源时再次验证载荷；后续修改源目录不会影响已安装包。

仓库默认位于 `$XDG_DATA_HOME/r2r/resources`，未设置时使用 `~/.local/share/r2r/resources`，也可通过 `R2R_RESOURCE_STORE` 显式指定。Daemon 和 Worker 必须使用相同路径及挂载。

已安装的包文件会保留在节点上，绑定变更和原语配置则沿用当前会话的生命周期。持久化配置应写入工程 YAML。

## 资源 API

| 命令 | `params` | 返回 `data` |
|---|---|---|
| `resource_import` | `source`、`request_id` | `package_id`、`reference`、`descriptor`、`fingerprint`、`size_bytes`、`already_exists` |
| `resource_list` | `offset=0`、`limit=100` | `items`、`total`、`offset`、`limit` |
| `resource_get` | `package_id` | 包身份、描述、指纹、大小和引用 |
| `step_bind_resource` | `session_id`、`step_id`、`field`、`package_id`、`request_id`、`instance_id`、`expected_revision` | 暂存结果、修订号和状态 |
| `step_restart` | 同一实例身份和幂等字段，另含 `expected_generation` | 异步重启操作 |
| `step_get` | `session_id`、`step_id` | 在线状态或历史状态 |
| `step_list` | `session_id` | 步骤及服务归属、运行节点 |

`source` 是当前 Daemon 节点上的包目录，目录内必须有 `resource.json`，URI 必须是相对包目录的 `bundle://`。绝对文件引用、`package://`、符号链接和非普通文件不作为可分发包导入。原有资源 SDK 仍可在应用内部使用这些 URI 中已支持的类型。

导入接口接收执行节点上的完整资源目录，因此应先通过文件部署或上传机制将目录放到该节点，再调用导入。浏览器上传、ZIP 解压和节点间复制由相应文件传输与部署流程完成，JSON 请求只传递目录路径和控制字段。导入会复制文件，需要预留相应磁盘空间，默认限制为 10000 个目录项、1 TiB 和 16 KiB 描述文件。

导入同步返回安装结果，WebSocket 在后台命令线程处理该操作。Python `ResourceClient` 默认等待 300 秒，导入大包时可显式增加超时。

每次导入都要求 `params.request_id`，其值由 1–128 个 ASCII 字母、数字、下划线或连字符组成。重复导入同一路径、同一内容时返回已有包；同一幂等标识用于不同路径或内容时，返回 `REQUEST_ID_CONFLICT`。

同一仓库一次只执行一个导入，其他请求返回 `STORE_BUSY`。导入记录最多保留 4096 项，达到上限后返回 `HISTORY_FULL`，不会静默淘汰幂等记录。若发生超时或连接中断，应先按已知包身份查询或检查列表，确认实际安装状态。

资源仓库属于节点，提供导入、列表与查询入口，并保留已安装包供绑定引用。`step_bind_resource` 会检查包的安装状态和步骤归属，跨节点绑定返回 `RESOURCE_NODE_MISMATCH`。跨节点部署时，应先将资源文件复制到执行节点，再连接该节点的管理接口导入和绑定资源。

## 原语开发流程

1. 在 `config_schema` 中声明资源引用字符串，例如 `weights`，并使用 `title`、`description` 解释它。
2. 在 `setup()` 中创建资源管理器。需要自定义加载器时先注册，再调用 `self.acquire_resource('weights', manager=manager)`。
3. 持有返回的 lease，在 `serve()` 或普通 handler 中使用 `.value`。模型只在初始化时加载。
4. 在 `teardown()` 中关闭 lease。框架随后关闭管理器，再进入下一次初始化。

```python
@r2r.primitive(
    name="R2R.Demo.Inference", version="1.0.0", author="R2R",
    spec=dict(
        summary="可切换资源的推理", args=[], inputs=[], outputs=[], waits=[], emits=[],
        config_schema=dict(type="object", additionalProperties=False,
            properties=dict(weights=dict(type="string", title="权重资源包"))),
        request_schema=dict(type="object", properties=dict(value=dict(type="number"))),
        result_channels=[dict(name="prediction", type="float")]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.weights = None
        manager = self.create_resource_manager(max_entries=1)
        # 自定义模型先 manager.register_loader("vla-policy", MyPolicyLoader())
        self.weights = self.acquire_resource("weights", manager=manager)

    def serve(self, request, context):
        return {"prediction": request["value"] * self.weights.value["scale"]}

    def teardown(self):
        if self.weights is not None:
            self.weights.close()
            self.weights = None
```

普通模式和 service 模式使用同一个原语，但资源变更的应用时机取决于执行方式：有限 step 通过下一次执行的 `params.config.weights` 指定资源，运行中的有限 step 不允许通过 API 重放或重启；需要在线切换资源的常驻原语使用 service 模式。

通用 API 通过 `field` 指定资源配置字段，其值为 `config_schema.properties` 中声明的顶层字符串字段名，例如 `weights`。绑定时保留其他配置项并校验整个配置对象，同时遵循实例身份、配置修订号、待处理操作和安全重启限制。

资源安装确认文件已进入节点仓库，加载器与模型是否兼容则在原语初始化时进一步检查。

Python 可使用 `ResourceSpec.from_reference()` 显式解析；C++ SDK 提供 `r2r::resources::ResourceSpec::from_reference()` 供原语内加载。Python 与 C++ Native 的托管常驻实例均可通过 `StepClient.bind_resource/configure/restart` 暂存并应用新资源绑定。加载与释放仍由原语的 `setup/teardown` 实现，管理接口在当前请求结束后的空闲边界执行重启。

## 外部调用示例

```python
from r2r import ResourceClient, StepClient

connection = dict(socket_path="/tmp/r2r_daemon.sock", token="本地令牌")
resources = ResourceClient(**connection, timeout=600)
package = resources.import_package("/opt/r2r/uploads/grasp-policy")

# step_id 填常驻服务拥有者的步骤 ID。
step = StepClient("会话ID", "vla", **connection)
current = step.get()
previous_package = current["applied_resource_bindings"].get("weights")
staged = step.bind_resource("weights", package["package_id"], expected=current)
operation = step.restart(expected=staged["state"])
state = step.wait(operation["operation"]["operation_id"], timeout=120)
print(state["state"], state["applied_resource_bindings"])
```

SDK 自动生成传输和操作 UUID，不会自动重试修改操作。处理异常时可通过 `StepManagementError.response['error']` 查看统一错误，也保留 `.response['code']` 供已有代码使用。异步加载失败通过 `step_get.state.error` 和 `operation.status` 查询。

资源重启等待当前调用结束后，先释放旧模型，再加载新模型，适合按单份模型预算分配显存的部署，但切换期间存在服务中断。若加载失败，实例进入 `FAILED` 状态并保留管理入口，可重新绑定已知包并重启恢复。

`applied_resource_bindings` 记录最近一次成功应用的绑定；判断模型当前是否就绪，还应读取实例状态和本次操作结果。

## 客户端接入重点

| 接口约定 | 表达方式 | 调用方处理 |
|---|---|---|
| 统一响应 | Unix Socket 与 WebSocket 共用 `DaemonResponse.document()` | 统一解析 response schema 与 error |
| 请求关联 | 两种入口均回传顶层 `request_id` | 复用请求匹配逻辑 |
| 操作拒绝 | `accepted: false` 对应失败响应 | 先判断 `success`，再读 `error.code` |
| 结构化错误 | 提供错误码与说明，兼容保留 `data` | 按 `error.code` 判断，使用 `message` 展示说明 |
| 资源管理 | 提供导入、列表、查询和绑定入口 | 资源包选择器调用资源 API |
| 安装与加载 | 分别查询资源包和 step 状态 | 展示“已安装 / 待应用 / 加载中 / 就绪 / 失败” |

接入 Studio 资源管理页面时，可通过 `resource_list` 获取可选资源，选择器显示 `descriptor.id + version + kind`，内部保存 `package_id`。用户选择资源后，先调用 `step_bind_resource` 并展示“待重启应用”，再在用户执行重启后轮询 `step_get`，直到操作结束。原语的 `config_schema`、步骤名称和服务归属继续通过现有目录及状态 API 查询。

所有新增资源命令、资源绑定及步骤状态命令在 `local_auth` 启用时均需 `params.__token`，读取资源元数据也需要鉴权。

## 验证用例

可运行示例位于 `r2r/examples/configurable_resource_service/`。真实 Daemon/Worker 集成测试覆盖导入、重复请求、资源切换、待应用与已应用状态、初始化失败后修复，以及载荷被修改时拒绝加载。协议测试覆盖统一响应格式和拒绝语义；资源仓库测试覆盖目录快照、摘要、非法路径、符号链接与分页。资源模型示例使用 JSON Mock 权重，在 CPU 上演示完整资源管理链路。


## 任务公开数据源

`session_io` 是现有任务数据源的外部读写接口，使用 Daemon 认证并仅访问任务中声明 `external` 的来源。

| action | 参数 | 返回 |
| --- | --- | --- |
| `describe`（默认） | `session_id` | `inputs`、`outputs`：公开数据源、标准类型及交付配置 |
| `write` | `session_id`、`port`、`message` | `accepted`、重复与拒绝原因；流数据另含 `delivery: published` |
| `read` | `session_id`、`port`、`after`、`limit`（1–64，默认32） | `messages`、`next_cursor`、`truncated`、`closed` |

`message` 包含 `message_id`、`type`、标准消息 JSON `data`，可附 `timestamp_ms` 和 `correlation`。流消息上限 1 MiB，事件消息沿用 60000 字节上限。读取不会移除缓存记录。Python 对应 `SessionClient.io(session_id, action=..., **params)`。

远程应用使用独立 HTTP 网关的 `InteractionClient.ports()/write()/read()`，由 token 的 `inputs/outputs` 权限访问指定数据源；网关维护内部会话，应用按端口和游标访问数据。配置与游标语义见 [交互入口](../tasks/interaction-endpoint.md)。
