# 能力契约与执行轨迹

原语开发者通过 `args`、`request_schema`、`result_channels` 与端口声明能力，任务编排者再配置服务、仲裁器和子流程。Harness 复用这些运行时契约与会话日志，供应用查询能力、导出执行证据并离线验证断言。

## 统一能力契约

`CapabilityClient.catalog()` 返回 `r2r.capability.catalog.v1` 目录，条目采用 `r2r.capability.v1`。契约保留初始化参数、请求与结果、端口、执行与恢复声明，以及常驻属性、运行协议、节点要求和扩展字段。原语身份由 `primitive_reference` 表达，例如 `R2R.Vision.Detect@2.0.0`；`contract_sha256` 标识声明内容，部署路径变化不会改变该摘要。摘要是内容身份，执行许可仍由运行时校验和授权确定。

```python
from r2r import CapabilityClient
from r2r.harness import export_catalog

client = CapabilityClient(socket_path='/tmp/r2r_daemon.sock')
catalog = export_catalog(client)                  # 拉取全部目录页
remote = export_catalog(client, node_uid='robot_b') # 查询已认证的就绪节点
scope = client.catalog(session_id=session_id, scope_path='/task')
```

普通目录反映节点已安装的声明，`availability.status` 为 `UNKNOWN`，`basis` 为 `installed_spec`。指定仲裁会话和作用域后，返回现有的作用域仲裁契约；模型据此获得允许选择的意图、请求接口和绑定能力，实时可用性由仲裁上下文维护。

仲裁器与生成任务图的 Sidecar 共用原语能力契约，但承担不同职责：前者在已配置的任务中选择活动，后者生成计划并提交 `validate_plan`。两者直接复用同一份能力清单。

目录单页使用字符串 `after` 游标，`limit` 为 1～128；`page_sha256` 标识本页内容。SDK 全量导出返回 `snapshot_sha256` 和 `consistency: paged_live_catalog`，表示多页读取所得的目录集合；读取期间需要保持安装状态稳定。

## 查询与导出轨迹

```python
import json
from r2r import SessionClient
from r2r.harness import export_trace, evaluate_trace

sessions = SessionClient(socket_path='/tmp/r2r_daemon.sock')
page = sessions.trace(session_id, limit=100)       # 非阻塞、默认只读元数据
trace = export_trace(sessions, session_id)        # 固定首屏日志水位并拉取全部页
with open('trace.json', 'x', encoding='utf-8') as stream:
    json.dump(trace, stream, ensure_ascii=False, indent=2)

assessment = evaluate_trace(trace, required_actions=['R2R.Test.ResultAsr'])
```

轨迹采用 `r2r.harness.trace.v1`，包含会话摘要和事件。`execution_binding` 提供 `trace_id`、`invocation_id`、`parent_id`；动态仲裁执行还携带已记录的输入事件、决定及契约身份，用于关联“输入—仲裁—活动—子步骤—结果”。节点和原语身份来自实际执行事件。

单页参数为 `after`、`limit`、`through` 和 `include_data`。`after` 是本地 journal 游标，`through` 是导出上限，后续页面沿用首屏返回的 `page.through`。跨节点时间用于观测，日志游标用于分页，两者用途不同。

- 默认元数据导出保留状态、耗时、执行节点和关联身份，移除业务结果、错误详情、任务描述及检查点等内容。
- 显式设置 `include_data=True` 可读取日志中已保存的业务载荷；凭据字段仍执行脱敏。应按业务数据要求控制导出权限和文件保存位置。
- `complete` 要求固定水位内日志连续、会话已结束，且停止确认不处于 `PENDING` 或 `UNKNOWN`。运行中的快照可以用于诊断，完整性仍标记为未完成。
- `payload_complete` 另行反映是否请求载荷、日志事件是否省略载荷。已丢弃的载荷和未采集的图像需要通过专用抓包、证据存储或业务录制获取。

Harness 复用现有 journal，按查询导出。完整模型输入、视频帧和中间输出由应用按需采集；默认运行不会因查询接口的存在而开启全量录制。

## 命令行与 Studio

Daemon CLI 适合按页查询：

```bash
r2r_cli harness capabilities '{"limit":64}'
r2r_cli harness trace '{"session_id":"sess_example","limit":100}'
```

Python CLI 提供完整分页导出和本地评测：

```bash
python -m r2r.harness --socket /tmp/r2r_daemon.sock capabilities
python -m r2r.harness --socket /tmp/r2r_daemon.sock trace sess_example --out trace.json
python -m r2r.harness evaluate trace.json --require-action R2R.Test.ResultAsr
```

`trace --include-data` 显式请求日志载荷，`--out` 采用新建文件方式，已有同名文件会报错。鉴权开启时，客户端使用相同的 Daemon 令牌；Python CLI 可通过 `--token` 指定。Studio Runtime Bridge 提供 `capabilities`、`trace` 只读命令，服务端管理 Daemon 凭据并限制查询字段和页大小。

## 离线评测范围

`evaluate_trace()` 检查导出摘要完整性、会话终态、必需成功动作及禁止尝试的动作，结果采用 `r2r.harness.evaluation.v1`。动作匹配使用事件中的完整 `action` 字符串，带版本的动作应包含版本。函数只读取给定 JSON，不连接模型，也不执行原语。

语义效果评测、模型重跑和物理动作回放应使用独立的 Mock 或仿真测试环境。轨迹声明 `replayable: false`，不会因导出、评测、网络超时或回执不明而自动重放机器人动作。

## 分布式执行证据

分布式动态叶子的 `execution_binding` 含 `activation_id` 和 `executor_incarnation`，用于区分同一逻辑步骤的执行尝试与 Daemon 实例。检查点原语另有 `execution_contract`，记录实际执行节点、完整原语引用、契约摘要和恢复声明；该对象仅在显式载荷查询中输出。

`ASSIGNMENT_CHANGED` 记录旧节点、新节点、新激活编号与 `previous_not_started: true`，表示旧许可已明确撤销。竞速组按败方 `SKIPPED`、胜者 `COMPLETED` 的顺序发布终态，后续依赖在停止确认后启动。未知结果不会生成可自动重放的轨迹；核查时结合会话停止状态、错误分类和各执行节点日志。
