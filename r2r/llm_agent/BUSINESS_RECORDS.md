# P0 本机业务执行记录

2026-09-17。**本机、显式启用、只读复盘**。这是 Flow 升级的第一批实现，不是完整的 Flow 自进化或物理执行恢复。

## 已实现

- 常驻 OperationPipeline 可在 `params` 中设置 `record_business: true`。
- 编译时检查引用、background、channel、声明的 operation 协议；运行时核对 READY 中实际协议。
- 结果以独立 `r2r.observation.v1` 顺序日志关联 session、coordinator、request、operation、来源实例。
- daemon `session_report` 可选读取已登记的本机观察源，分页冻结文件前缀；不改变原有 session/step 统计。
- `episodes.py` 将日志或报告导出为 `r2r.episode.v1`，关联已有 Milestone 图像证据并检查身份和摘要。
- 重复、迟到和冲突结果仍可订阅；投影不会发动作、重做操作或改变成功路径。
- 普通有限 DAG 的 session_report 也可导出诊断记录，保留 gate 放行与真实 verdict 的区别。

## 开启方式

已有协调器保持原配置，只添加一个参数：

```yaml
- step_id: coordinator
  action: R2R.Core.OperationPipeline
  background: true
  params:
    channel: demo
    record_business: true
    steps:
      - step_id: pick
        milestone: verify
      - pack
  inputs:
    requests: operation_requests
  outputs:
    results: operation_results
```

参与服务必须声明 `spec.operation_protocol: r2r.operation.v1`，并真实接入 OperationEndpoint 或其回调封装 OperationService。
本仓 `R2R.Test.ResidentAction` 与 `R2R.VLM.ResidentMilestone` 已声明；不是任何 background 原语都兼容。
两种接口都自动在 READY 中发送协议版本，业务动作无需增加记录字段。
保留 execute/while 的接入说明见 [MANUAL_LOOP.md](../config/resident-operations/MANUAL_LOOP.md)。
原未开启 `record_business` 的链继续使用旧行为，不因缺少协议声明被此次新增检查拒绝。

仍需在 daemon 环境设置绝对路径 `R2R_OPERATION_AUDIT_DIR`。示例：

```bash
export R2R_OPERATION_AUDIT_DIR="$HOME/.local/state/r2r/operation-audit"
```

完整模拟 task：`config/resident-operations/business-tasks.yaml`，使用同目录 `manifest.yaml`。
它包含测试客户端，不是前置仓实机任务。三路相机/VLA 的现有数据格式没有被此功能修改。

首版约束：参与者本机执行；一个 channel 仅一个协调器；不同阶段不能共享同一服务 ID；
不允许 reinject/loop/race/Milestone 包装受管 actor。包括运行时参数覆盖在内的有效配置会重新检查。
这些限制只针对显式受管链，不扩大旧 DAG/foreach 语法。

## 记录结构和查询

同一 session 的两份文件：

```text
$R2R_OPERATION_AUDIT_DIR/<session_id>/<coordinator_step_id>.jsonl
$R2R_OPERATION_AUDIT_DIR/<session_id>/<coordinator_step_id>.observations.jsonl
```

第一份是原操作审计；第二份是新版本化来源。新文件独占创建、0600、逐记录 fsync；已有文件不覆盖，
拒绝同身份重启后自动接续。目录组件与文件不跟随符号链接。业务/日志边界在同一受信 OS 用户范围，
不声称可以抵御拥有该用户文件写权限的攻击者。

日志最大 32 MiB、20000 条，每条最大 128 KiB；READY 心跳不重复写入新文件，资源转换仍记录。
达到上限或写失败时停止后续派发/接单，需要显式处理；没有自动轮转和持久化动作去重。
这是审计持久化，**不是物理 exactly-once 事务**。操作可能已产生效果而结果来不及记录。
原结果 Stream/pubsub 与旧日志兼容保留；其历史保留策略仍由部署方负责，不能把新文件限额当作所有日志的总配额。

WebSocket 命令沿用已有外层协议；以下为 params：

```json
{
  "session_id": "sess_example",
  "include_events": false,
  "include_business": true,
  "business_coordinator_step_id": "coordinator",
  "business_limit": 50
}
```

- 命令仍是 `session_report`，返回新增 `business`，原 `summary` 不变。
- 多个来源需选择 coordinator；未开启返回 `not_recorded`，不能用查询创建注册。
- limit 为 1..200，分页前缀在首页固定；用返回的 `next_cursor` 作为 `business_cursor`。
- 只能读编译事件中登记的源；接口没有文件路径参数。修改 cursor 不能逃逸到其他文件。
- `snapshot_complete` 只说明这份文件前缀已读完，不代表业务完成或语义目标通过。
- 序号/关联/终态完整性在 Python 投影中检查；daemon 不根据这些记录推进流程。
- 不提供 `business_request_id` 服务端过滤，避免漏掉接受、派发等因果记录；先投影后按请求筛选。

Sidecar 客户端提供 `await client.business_report(session_id, coordinator_step_id)`，自动收齐有界分页。
它只查询，不触发 AgentLoop 新一次计划或修改原有 transcript。未与主 AgentLoop 的训练流程自动联动。

## 导出与证据核对

从 R2R 子仓执行，输入使用真实产生的 ID/路径，输出必须为新文件：

```bash
python3 llm_agent/episodes.py \
  --source "$R2R_OPERATION_AUDIT_DIR/<session_id>/coordinator.observations.jsonl" \
  --evidence-root "$HOME/.local/state/r2r/milestones" \
  --output episodes.jsonl
```

也可使用 `--session-report report.json`，与 `--source` 二选一。
证据根目录应与实际 Milestone 全局配置的 `artifact_dir` 一致，不会从任意报告 URL 或绝对路径自动取文件。
省略 `--evidence-root` 时证据为 unknown，不重新调用 VLM，不重新截取相机图像。

输出记录保留：执行终态、逐步验证、操作关联、重复/迟到计数、事件链完整性、证据摘要及安全模型标识。
不复制原始请求 payload、动作 data、provider trace 或图片字节。受控模型/设备标识仍可能敏感，分享前需审核。

关键语义：

- COMPLETED 是业务请求完成，不是常驻 actor 退出。
- 只有明确 PASS 且有可核对证据，才列入 `verification.verified_steps`；它不是全任务成功。
- FAIL、UNCERTAIN、ERROR、NOT_EVALUATED 分开；`continue` 不会把 FAIL 变为 PASS。
- UNKNOWN 不证明设备停止；取消后的迟到 PASS 不改变原请求终态。
- 检测到缺行、矛盾交付、身份冲突或缺少关联时，记录为 incomplete。
- 旧有限 TaskEvent 没有完整来源序号，事件链保守标 unknown，不能凭 COMPILED/COMPLETED 猜测完整。
- 所有本阶段导出均 `learning.eligibility: diagnostic_only`；不自动产生成功训练标签或 Flow 晋升支持。
- `flow_ref` 暂为 null，P1 才实现版本资产。已有 raw/annotation/SFT 不变。

## 同批修复：有限步骤成功结果丢失

真实 Milestone 集成验证发现，scheduler 成功分支在复制 `res.data` 到终态事件前就退出重试循环。
已修复为成功分支同时保存 `final_result`；COMPLETED 事件能携带原语数据及 Milestone 报告。
`continue` 场景现在可以在同一报告中看到“执行 COMPLETED、验证 FAIL”，无需猜测图像目录。
这是补齐原有返回值契约，不是新增执行状态或改变放行策略；真实运行时回归已增加对应断言。

## 相对规划的实现取舍

首版**没有网络 observation topic 写入**：当前 pubsub 来源绑定不足以作为权威审计输入。
采用登记后的本机文件查询，同时核对 source identity、权限、大小和分页位置；避免另建传输/调度系统。
以后跨节点接入必须先补来源认证与生命周期管理，不能只校验 JSON 字段。

尚未实施：全局磁盘自动清理、运行时自动汇总 UI、跨节点观察、崩溃后动作续跑、Flow 版本、候选生成、审批发布。
本机观察重放只是恢复查看，不会恢复硬件执行。

测试入口：

```bash
python3 -m unittest discover -s llm_agent/tests -v
/usr/bin/ctest --test-dir build-e2e -R '^(operation_observation|milestone_plan|foreach_plan|task_scheduler|task_journal)$' --output-on-failure
# 需要已有测试依赖 websockets/PyYAML；报告目录必须不存在
python3 llm_agent/tests/e2e/run_resident_operations.py --record-business --report-dir /absolute/new/report-dir
```

集成测试运行真实 daemon、Worker、Stream 和本地 HTTP 模型替身；没有真实相机、VLA 权重或机器人动作验收。

## P1 关联更新（2026-09-17）

生成并经 daemon 核对的 Flow 计划，其 session_report 现在带 `flow_ref` 与本机调度观察。
从完整 daemon 报告导出 Episode 时会关联这些字段；从独立 observation 文件导出仍不猜测版本。
学习用途仍为 diagnostic_only，没有自动训练/晋升。详见 [FLOW_ASSETS.md](FLOW_ASSETS.md)。
