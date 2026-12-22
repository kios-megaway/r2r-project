# Flow 内容锁定与执行归因（P1 第一批）

2026-09-17。**已实现：本地 Flow 内容资产、执行前完整性检查及运行记录关联。**
不等于审批发布、全量依赖打包、模型/驱动版本证明或云端训练完成。

## 1. 作者只添加 flow.yaml

既有 tasks.yaml 不改语法。添加一个独立、可选的描述文件：

```yaml
schema_version: r2r.flow.v1
id: resident-manual-demo
task:
  file: manual-business-tasks.yaml
  id: manual_resident_business_demo
```

完整示例：`config/resident-operations/flow.yaml`。它引用当前手写 execute/while 的模拟任务，
与 OperationEndpoint/OperationService 的写法无关。`task.id` 必须在引用文件中唯一存在。

没有 flow.yaml 或生成的 Flow metadata 时，旧任务照常运行；不要求迁移、不虚构版本。

## 2. 生成、核对、提交

### 捕获 daemon 的能力目录

用既有客户端保存 `list_primitives(warm=True)` 返回的 **data 对象**，其中包含 `primitives` 数组。
这个目录只描述所连接 daemon 已解析的接口契约，不是远端机器人或模型权重证明。
端点/认证仍用既有配置，凭据不写进 Flow 文件。

```python
# client 是已连接的 DaemonClient
import json
catalog = await client.list_primitives(warm=True)
with open("catalog.json", "x", encoding="utf-8") as file:
    json.dump(catalog, file, ensure_ascii=False)
```

### 文件工具（从 R2R 子仓执行）

```bash
python3 llm_agent/flow_assets.py lock \
  --flow config/resident-operations/flow.yaml \
  --catalog catalog.json \
  --output flow.lock.json \
  --provenance flow.source.json

python3 llm_agent/flow_assets.py verify flow.lock.json

python3 llm_agent/flow_assets.py plan flow.lock.json \
  --context-id run_001 \
  --output locked-plan.json
```

以上命令只读写本地文件，不调用模型、不派发机器人任务。现有输出文件拒绝覆盖，
每个文件通过同目录临时文件 + fsync + 无覆盖硬链接原子发布，默认 0444。
这防止意外覆盖，不是防篡改安全边界；拥有目录写权限的用户仍可替换文件。
`--provenance` 是可选独立文件，两份文件不是跨文件事务；锁文件本身可独立验证。

`verify` 的成功仅表示内容自洽。实际执行仍必须经过 daemon：

```python
from flow_assets import prepare_plan, strict_json, read_file

lock = strict_json(read_file("flow.lock.json"))
plan = prepare_plan(lock, context_id="run_002")
validation = await client.validate_plan(plan)
if validation["valid"]:
    await client.inject_plan(plan)
```

保存 JSON 后也可以通过原有调用工具提交。**建议执行生成的 JSON 快照**：不把锁内数据再转成旧 YAML
解析器可能重新推断数值/字符串类型的格式。旧任务 YAML 的加载行为本轮没有改写。
工具不直接生成“运行成功”，也不把 inject 的接纳响应当成任务终态。

## 3. 锁定了什么

`flow.lock.json` 包含：

- `flow_id`、schema、规范化算法版本、编译契约版本；
- 选定入口任务的 JSON 结构；
- 精确使用到的原语接口契约，包括参数、公开默认值、端口、环境声明、节点要求及 operation 协议；
- 启用有限 step Milestone 时，额外包含内部 evaluator 的接口契约；
- 根据这些内容生成的 SHA-256 `revision`。

公开 spec 中存在的参数默认值会物化到 task.params。spec 未声明的内部默认值不推测；
全局 VLM 配置、驱动内部配置、环境变量值、模型文件和 Python 依赖不在本轮锁定范围。

不影响 revision 的是：YAML 排版/注释、独立 layout 文件、metadata.context_id，以及原语顶层
author/summary 等非执行展示字段。**数组顺序、参数、依赖、Milestone 标准、保留的未知任务字段**都参与内容摘要。
仅在协议明确的位置排除 flow_lock/flow_ref 自引用与 context_id，不全局删除同名业务参数。

`flow.source.json` 另存作者文件字节摘要、包内相对路径和选定能力契约摘要。
注释变化可以改变 source 摘要，但不改变语义 revision。不会对整个原始目录/凭据配置做外传摘要。

## 4. daemon 如何核对

提交计划的 metadata 带生成的 `flow_ref` 与 `flow_lock`。daemon 在现有 `validate_plan` 内检查：

1. 格式/算法版本受支持，锁内容计算出的摘要与 revision 相同；
2. 提交的计划与锁内冻结计划一致，不能只贴一个已有 revision 冒充；
3. 仅保留真实使用到的能力闭包，且与 daemon 当前目录契约一致；
4. 公开默认值已冻结，命令行 runtime params 不能覆盖受管版本；
5. 普通端口/依赖/Milestone/常驻链校验继续执行。

失败返回 `invalid-flow-lock`，不会由 inject_plan 派发。编译入口再检查一次；
受管 warmup 在清理 Worker 缓存前检查锁，不让错误版本先影响已加载实例。

首版受管执行要求所有初始分配节点均为本机，远端能力尚无对应的契约验证链。
已有未版本化的跨节点调度不因此取消。运行时节点故障/重竞价仍属于现有调度器；
未观察到的远端实际执行不能被本机记录推断为已验证。

## 5. 查询与 Episode

版本化会话的 `session_report.summary` 增加：

- `flow_ref`：daemon 已核对的内容引用；
- `execution_bindings`：每个步骤最后一次本机调度启动观察，记录 node、primitive、attempt、stage。

编译事件记录 planned_assignment 及接口契约摘要；步骤事件记录 scheduler_dispatch。
**调度已启动不等于资源 READY，不等于模型已加载，更不等于动作成功。**

目前 `source_digest`、`model_revision` 保持 null：不拿接口 spec 的摘要充当实际代码或模型权重的摘要。
Milestone 报告继续记录每次调用/常驻初始化时真实使用的模型标识与调用方配置的 revision；
这些声明不伪装成模型服务端独立证明。

通过 `episodes.py --session-report ...` 或 `from_session_report()` 导出时，Episode 关联该 Flow 引用和调度观察。
通过 `--source ...observations.jsonl` 单独导出没有 daemon 版本上下文，仍为 `flow_ref: null`。
这不是丢失后自动猜版本；需要同时保存相应的 daemon 报告。

普通未版本化 session 的已有返回字段不改变。所有 Episode 继续 `diagnostic_only`，
不自动更新 SFT/annotation、不因带 revision 变成训练正样本。离线报告可被文件所有者修改，
所记录的“来自 daemon”是来源声明，不是数字签名认证；只导入受信报告。

## 6. 安全、大小与兼容边界

- 内容、文件上限 1 MiB；1..128 显式步骤；结构深度 48、最多 20000 个值/键。
- 仅 JSON 兼容数据。整数限定在 ±(2^53−1)，浮点必须有限；整数/浮点及负零保留类型区分。
- YAML 拒绝重复键、alias/anchor、merge、显式标签、多文档、时间对象、非字符串键及非有限数值。
- file 引用只能为包内相对路径；输入读取拒绝父路径穿越、文件及中间目录符号链接。
- 拒绝常见凭据字段、凭据型参数默认值、含认证信息/敏感查询参数的 URL 和运行时内部字段。
  这不是任意自然语言中的秘密识别器；作者仍需审查业务文本和共享范围。
- 首版不锁定 foreach、role、loop、race、reinject 或外部任务引用。这些旧功能仍可在未版本化路径使用。
- `flow.lock.json` 是一个可校验内容文件，不是安装包、依赖封闭包、签名制品或 approved release。
- 能力目录可能缓存已解析 spec，本轮不证明磁盘源码/导入模块/驱动/权重与其一致。

## 7. 同批修复：WebSocket 接收分片

锁定计划比原来的裸 plan 更大，真实测试暴露旧服务把每个约 4KB RX 片段当作完整 JSON 的问题。
现在按连接缓存，等消息最后一片且片内剩余数据为 0 才解析；下一条消息使用新缓冲。
单条输入限制 4 MiB，超过即关闭连接，不派发部分命令；不无限制提高接收缓冲。
真实测试覆盖显式 WS 分片、紧随其后的小请求、超限关闭与错误锁不产生执行 session。

## 8. 下一步

本批实现了 P1 内容锁定和初步运行归因。尚待实施：

- 实际加载的 Python/C++ 制品、依赖与模型 revision 的可信绑定；
- 同一 Flow 跨设备的能力/环境适配与一致性验收；
- 候选生成、验证包、人工审批、发布指针和回退（P2/P3）；
- Lincoverse 资产/训练与 LincoSDK 部署的真实制品接口联调。

这些能力未完成前，不能把本地内容 hash 宣称为“可复现所有机器人执行”或“已批准部署”。

## 测试入口

```bash
python3 -m unittest discover -s llm_agent/tests -v
/usr/bin/ctest --test-dir build-e2e -R '^(flow_asset|operation_observation|milestone_plan|foreach_plan|task_scheduler|task_journal)$' --output-on-failure
python3 llm_agent/tests/e2e/run_flow_assets.py --report-dir /absolute/new/flow-report
python3 llm_agent/tests/e2e/run_milestone_e2e.py --lock-flows --report-dir /absolute/new/finite-report
```

测试使用真实 daemon/Worker/通信与模拟动作/相机/模型。具体结果见父仓本轮 test_reports。

## 2026-09-21：简洁 operations 任务也可锁定

任务 YAML 不需要添加 channel、控制 Stream 或 coordinator。新入口示例为
`config/resident-operations/simple-flow.yaml`，同样使用本文件的 `lock / verify / plan` 命令。

```bash
python3 llm_agent/flow_assets.py lock \
  --flow config/resident-operations/simple-flow.yaml \
  --catalog catalog.json --output simple-flow.lock.json
```

```python
lock = strict_json(read_file("simple-flow.lock.json"))
task = await client.start_task(plan=prepare_plan(lock))
await task.wait_ready()
request = await task.submit_goal({"target": "bottle"}, request_id="order-001")
result = await request.wait()
```

规则：

- 旧有限 DAG/显式管线仍使用 `r2r.flow-plan.v1`，锁结构与摘要不变。
- operations 使用独立 `compiler_contract: r2r.task-operations.v1`，额外有 `expanded_digest`。
  它绑定**冻结作者计划的确定性展开结果**，不是 runtime session 或物理执行结果。
- `operations.steps` 的字符串项规范为 step_id 对象；两个超时默认值显式冻结。
  成员的 channel 为编译器所有，不从原语公开默认值写回作者配置。
- 能力闭包自动包含目录发布的内置 `R2R.Core.TaskService`；能力目录过旧或缺少它时拒绝锁定。
  用户无需手写或注册该原语。
- daemon 使用 C++ 权威展开重新验证摘要；Python/C++ 共用 golden fixture 回归。
  顺序、Milestone 标准、超时或内置接口变化都不能静默沿用旧 revision。
- 显示名称在运行时推导，不改写已锁定的作者计划。context_id、session_id、业务 request_id
  不参与同一个 Flow 的 revision；业务 payload 由每次 request 独立承载。
- 一份锁可在一个常驻会话处理多单；每次 Episode 关联相同 revision 和不同 request_id。
  修改行为配置应生成新锁，不使用 runtime 参数覆盖。

请求级 LLM 用法见 [REQUEST_AGENT.md](REQUEST_AGENT.md)。这些变化没有引入自动审批、
自动发布或动作失败后的物理重试。
