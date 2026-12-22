# 外部应用接入交接：R2R 多算法模拟推理服务

> 本文面向**独立工程目录中的应用开发者**。当前交付为模拟推理，不是实机巡检或训练模型。具体协议以本示例及目标 R2R 运行时版本为准；联调前由部署方确认目标环境已支持 `operations` / `start_task` / `submit_goal` / `goal_status` / `session_report`。

## 1. 职责与部署边界

```text
[外部应用工程]                             [R2R 节点/工程]
  应用业务逻辑                                  node.yaml / manifest.yaml / tasks.yaml
  自己的 R2R 客户端模块  ── WebSocket ──▶       r2r_daemon
                                               ├─ TaskService Worker（接收与关联请求）
                                               └─ R2R_Perception_Inference Worker（常驻模型）
                                                        └─ assets/*_mock_weights.json
```

- **R2R 部署方**负责安装整个 `R2R_Perception_Inference/` 包至其 `extensions.python_primitive_dir`，配置 Manifest 的 `R2R.Perception.Inference` 能力与任务 `multi_algorithm_inference`，配置算法清单、权重资产、至少两个可用 Worker，启动/重载 daemon，并向应用方提供 WebSocket 地址和授权方式。参考本例的 [`config/`](config/)；`weights_asset` 是**节点上的包内相对路径**，不是应用工程的路径。
- **应用开发方**只对接 daemon 的命令协议，不需要复制 `R2R_Perception_Inference/`、权重或 `tasks.yaml` 到自己的仓库，也不需要在应用进程中导入 `r2r` Python runtime。应用方自行维护连接配置、凭据、会话 ID、请求 ID、调用和结果处理。
- 本目录的 [`client.py`](client.py) 是**独立外部客户端的参考实现**，不属于原语包，不随 `r2r pack/install` 分发。可复制到应用工程自己的 `integrations/` 目录并纳入其版本控制；也可按第 4 节的 JSON 协议用其他语言重新实现。此示例客户端依赖 [`requirements-client.txt`](requirements-client.txt) 中的 `websockets`，原语本身没有这项依赖。

联调交接参数（由部署方填写，不要把凭据填在本文）：

| 参数 | 示例/约定 | 部署方确认值 |
|---|---|---|
| daemon WebSocket | 开发环境 `ws://127.0.0.1:31928`；跨机用 daemon 可达地址 | 待提供 |
| 任务名 | `multi_algorithm_inference` | 待提供 |
| 已配置算法 ID | `vibration` / `temperature` / `pressure` | 待提供 |
| 服务会话归属 | 应用创建并停止，或平台创建并提供 `session_id` | 待约定 |
| 命令鉴权 | local_auth 开启时需要有效 token；由安全渠道提供 | 待确认 |
| 服务运行版本、网络/TLS | 与当前 `r2r.operation.v1` 兼容；公网部署需可信网关/TLS | 待确认 |

> 注意：示例 daemon 的 WebSocket 配置不等于现成的公网安全 API。跨机器接入需由部署方限定网络访问、按实际环境配置鉴权和 TLS 网关；不在原语配置或仓库里写明文 token。

## 2. 应用侧最短接入路径（Python）

**在应用同事自己的工程目录**复制参考客户端，而不是把 `client.py` 塞进原语包：

```text
my-inspection-app/
├── integrations/
│   └── r2r_inference_client.py   # 从本目录 client.py 复制并在此维护
├── inspection_service.py        # 点位、路线、告警等应用业务
└── requirements.txt             # 外部客户端依赖：websockets>=10
```

```bash
cp <R2R源码目录>/r2r/examples/multi_algorithm_inference/client.py \
   <应用工程>/integrations/r2r_inference_client.py
# 在应用的 Python 环境中安装 websockets>=10；不要装到原语包内。
```

应用自身示例（把地址、授权、算法选择接到应用配置；下面示例只展示调用）：

```python
import asyncio
import uuid
from integrations.r2r_inference_client import InferenceClient

async def inspect_once(websocket_url: str, token: str | None = None):
    async with InferenceClient(websocket_url, token=token) as r2r:
        # 演示由应用启动并持有服务；真实常驻部署可以改为使用部署方提供的 session_id。
        session_id = await r2r.start()
        try:
            await r2r.wait_ready(session_id)
            request_id = uuid.uuid4().hex
            await r2r.submit(session_id, request_id, {
                "action": "infer",
                "algorithm_ids": ["vibration", "temperature"],
                "observation": {
                    "schema_version": "r2r.features.v1",
                    "features": {"vibration_rms": 4.2, "temperature_c": 79.0},
                },
                "metadata": {"site_id": "P-042", "sample_id": "sample-001"},
            })
            result = await r2r.wait_result(session_id, request_id, timeout=30)
            if not result["ok"]:
                raise ValueError(result["error"])  # 输入被原语拒绝；服务仍可接下个请求
            return [item for item in result["results"] if item["anomaly"]]
        finally:
            # 仅停止自己创建的服务；共享的 session_id 不得由单个请求方擅自取消。
            await r2r.stop(session_id)
```

> 示例代码的 `str | None` 语法需要 Python 3.10+；如果应用用 Python 3.8/3.9，把它改为 `Optional[str]` 即可。参考 `client.py` 本身兼容 Python 3.8+。返回的异常列表只是数据：真正的业务告警、存储与去重由应用决定。

**常驻模式**：由部署方或应用启动一次任务，保存 `session_id`，多次 `submit` / `wait_result` 复用同一实例；谁创建/维护它，谁负责在退出或版本更新时协调停止。不要在每个点位都重新 `start_task`，也不要让多个外部请求方无约定地相互 `cancel`。当前同一会话只处理**一个在途请求**，批量算法在该请求中串行模拟；调用方需要自行做排队/限流。

## 3. 请求和结果契约

`submit_goal.params.payload` 传**小型 JSON 特征**，不是图片二进制：

```json
{
  "action": "infer",
  "algorithm_ids": ["vibration", "temperature"],
  "observation": {
    "schema_version": "r2r.features.v1",
    "features": {"vibration_rms": 4.2, "temperature_c": 79.0}
  },
  "metadata": {"site_id": "P-042", "route_id": "north-loop", "sample_id": "sample-001"}
}
```

| 字段 | 约定 |
|---|---|
| `action` | `infer`（缺省）或 `list_algorithms`；后者仅返回已加载算法、版本、权重 SHA256、计数，不推理 |
| `algorithm_ids` | 可选；不传则运行部署任务中全部算法；不接受空列表、重复或未知 ID |
| `observation` | `infer` 必填；`schema_version=r2r.features.v1`，`features` 对所选算法提供有限数值；当前模拟映射：`vibration_rms`（mm/s）、`temperature_c`（degC）、`pressure_bar`（bar） |
| `metadata` | 可选对象，UTF-8 JSON ≤ 1 KiB；作为 `evidence` 原样回显，不代表 R2R 已校验点位或证据真实性 |

`algorithm_ids=["vibration", "temperature"]`、上例数据的典型成功结果（略去部分元数据）：

```json
{
  "schema_version": "r2r.inference_response.v1",
  "ok": true,
  "simulated": true,
  "algorithm_count": 2,
  "anomaly_count": 2,
  "results": [
    {"schema_version": "r2r.anomaly.v1", "algorithm_id": "vibration",
     "algorithm_version": "1.0.0-sim", "anomaly": true, "score": 0.85,
     "threshold": 0.65, "severity": "high",
     "finding": {"feature": "vibration_rms", "value": 4.2, "baseline": 0.8, "unit": "mm/s"},
     "evidence": {"site_id": "P-042", "route_id": "north-loop", "sample_id": "sample-001"},
     "simulated": true},
    {"schema_version": "r2r.anomaly.v1", "algorithm_id": "temperature",
     "algorithm_version": "1.0.0-sim", "anomaly": true, "score": 1.0,
     "threshold": 0.7, "severity": "medium", "finding": {"feature": "temperature_c", "value": 79.0, "baseline": 35.0, "unit": "degC"},
     "evidence": {"site_id": "P-042", "route_id": "north-loop", "sample_id": "sample-001"},
     "simulated": true}
  ],
  "runtime": {"load_id": "<本次服务的模型加载标识>", "load_count": 1,
              "worker_pid": 12345, "loaded_at_unix_ms": 0}
}
```

`ok=true` 是**推理成功**，`results[*].anomaly=true` 是**识别到异常**，两者并不矛盾。输入不合法时，当前原语为避免将常驻服务置为 FAULT，会以**操作成功、业务结果 `ok=false`** 返回 `{"error":{"code":"INVALID_INPUT","message":"..."}}`；所以应用必须同时检查请求终态与 `result.ok`。结果中的分数及 `simulated` 为演示数据，不应作为真实巡检结论。

## 4. 不使用 Python 参考客户端时：WebSocket 命令

连接由部署方提供的 daemon WebSocket；每条**外层**消息及其响应都带临时的 `request_id` 以匹配该条 WebSocket 命令（如 `"ws-1"`）。成功响应形如 `{"success":true,"message":"...","data":{...},"request_id":"ws-1"}`；`success=false` 是命令级失败，不代表该请求一定未执行。不要混淆外层命令 ID 与 `params.request_id`（稳定的**一次推理请求 ID**）。如果 daemon 开启 local_auth，`params.__token` 使用部署方提供的有效 token；**不能把 token 放在外层或写进 payload**。

| 顺序 | `command` | `params` 示例 | 观察值 |
|---|---|---|---|
| 1 | `start_task` | `{"task_name":"multi_algorithm_inference"}` | 返回 `data.session_id`；此时模型可能尚未就绪 |
| 2 | `goal_status` | `{"session_id":"sess_dyn_xxx"}` | `data.ready=true, data.busy=false` 才可提交；刚启动时内部入口暂不可用需有限等待 |
| 3 | `submit_goal` | `{"session_id":"sess_dyn_xxx","request_id":"inspect-001","payload":{...}}` | `data.accepted=true` 表示受理，**不是**识别结果；`accepted=false` 检查 `data.code` |
| 4 | `goal_status` | `{"session_id":"sess_dyn_xxx","request_id":"inspect-001"}` | `data.status=RUNNING` 继续轮询；`data.terminal=true` 才是终态 |
| 5 | `session_report` | `{"session_id":"sess_dyn_xxx","include_events":false,"include_business":true,"business_coordinator_step_id":"r2r_task_service","business_limit":200}` | `data.business.observations` 的 `payload` 中查关联操作结果；若 `next_cursor` 非空，按 `business_cursor` 翻页 |
| 6 | `cancel` | `{"session_id":"sess_dyn_xxx"}` | **仅会话所有者**在需要停止服务时调用；不要用无参 `cancel` |

操作结果必须这样关联：请求终态 `status=COMPLETED` 后，在 `observations[*].payload` 中找 `scope="operation"`、`status="OPERATION_COMPLETED"`、`disposition="applied"`，且 `request_id`、`operation_id`、`service_id`、`instance_id` 与终态的相应字段完全一致。该记录的 `data` 才是第 3 节识别结果。检查 `data.business.issues`、`next_cursor`；不要假设第一页就是完整历史，也不要把 `goal_status` 的 `COMPLETED` 当作识别 JSON。分页、冲突及关联的现成实现位于 [`client.py` 的 `_operation_result()`](client.py)。

内部链路（仅供故障定位，外部应用**不直接连接**内部接口）：

```text
应用 WebSocket → daemon → 本机私有 Unix socket → TaskService Worker
  → Zenoh Pub/Sub 操作命令 → 推理原语 Worker → ops.complete(data=...)
  → Zenoh Pub/Sub 结果事件 → TaskService 关联/记录 → daemon session_report → 应用
```

`start_task` 期间 daemon 将 `tasks.yaml` 中的 `params.algorithms` 给 Worker，模型从**R2R 节点的包目录**加载；后续 `submit_goal.payload` 只带此次选择和小型观测数据，不重复加载权重。此示例**没有**按 `frame_id` 自动读取图像；真实图像/音频/张量要另行设计 R2R Stream/Blob 接入。

## 5. 生命周期、错误与重试规则

- **握手与就绪**：`start_task` 返回 session ID ≠ 已就绪；应用等 `ready=true`。如果刚启动时得到 `goal service unavailable; no request was sent`，有限次数重试 `goal_status`。若 `state=RECOVERY_REQUIRED` 或会话结束，联系服务所有者，不能继续向旧服务盲发请求。
- **请求身份**：生成符合 `[A-Za-z0-9_-]{1,128}` 的业务 `request_id`，持久保留 `(session_id, request_id, payload)` 对应关系。同会话同 ID、同 payload 可重试/查询；同 ID、不同 payload 是冲突。超时或断线后**先查同一个 ID**，不要换 ID 重新推理。
- **三层结果**：WebSocket `success=true` 只表示命令成功；`submit_goal.data.accepted=true` 只表示进入协调器；`goal_status.status=COMPLETED` 只表示操作完成；最后再检查关联的 `data.ok` 与 `data.results[*].anomaly`。`FAILED/CANCELLED/UNKNOWN` 不等同于“确认未执行”；`NOT_FOUND` 也不能证明调用未送达。
- **资源故障**：初始化失败不会 READY；传输/Worker 故障可能令状态 `RECOVERY_REQUIRED` 或结果 `UNKNOWN`。正常输入校验失败返回 `ok=false, error.code=INVALID_INPUT`，服务继续可用；其它异常不能被应用自动当成输入错误重试。
- **容量和并发**：单实例同时只能处理一个请求；历史结果/请求记录有界（OperationEndpoint 256、协调器请求历史 256），需规划会话轮换、限流、审计记录归档。上层自己决定告警、去重和持久化，不能把 Pub/Sub 当作可靠消息队列或跨重启 exactly-once 机制。
- **权重版本**：权重在服务启动时加载，运行期改 `tasks.yaml` 或文件不会改变现有会话；由部署方协调停旧会话、工程重载/重新启动任务、验证 `list_algorithms` 返回的版本和 SHA256，再切应用流量。

## 6. 联调与验收

部署方先运行示例或将包/Manifest/task 合入其工程（仅 `R2R_Perception_Inference/` 包不能对外提供完整服务）。本示例从 `r2r/` 目录启动：

```bash
# 本机已有构建的 Worker 使用 /usr/local Python 3.10；其它机器按 ABI 选前缀。
R2R_INFERENCE_PYTHON_HOME=/usr/local ./examples/multi_algorithm_inference/run.sh
```

应用方在自己的工程里把 `InferenceClient` 指向**部署方给出的** WS 地址；默认的 `127.0.0.1` 仅指应用机本机。联调建议依次确认：`start_task → READY → 单/多算法推理 → list_algorithms → 相同请求 ID 重放 → 非法输入 ok=false → 新请求仍可执行 → 按归属停止会话`。两次请求检查同一 `runtime.load_id`，确认没有重复加载。仓库内真实链路回归可由部署方在 `r2r/` 下运行：

```bash
python3 -m unittest discover -s examples/multi_algorithm_inference/tests -v
python3 examples/multi_algorithm_inference/tests/run_e2e.py --python-home /usr/local
```

**交接限制**：以上只覆盖数值特征的模拟识别；外部同事若要求真实图像源、连续高吞吐、多请求并发、直返同步 API、跨 daemon 重启恢复或可靠告警，需分别明确新需求与架构，不是复制客户端后自动具备的功能。
