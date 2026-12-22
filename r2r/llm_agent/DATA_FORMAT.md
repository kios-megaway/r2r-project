# 标注与微调数据契约

从 2026-09-14 起，数据分为 **raw 执行轨迹 → annotations 独立标注 → SFT 决策样本**。
JSONL 只是存储容器，不意味着文件中的所有 assistant 消息都是正确的训练目标。

## 1. Raw：`r2r.transcript.v2`

`save_transcript()` 继续每次尝试追加一条记录；重规划后保留完整历史。

| 字段 | 含义 |
|---|---|
| `schema_version` | 固定 `r2r.transcript.v2` |
| `context_id` / `parent_context_id` / `root_context_id` | 当前尝试、前次尝试、整轮运行根 ID |
| `session_id` | 对应真实执行会话；未派发时为空 |
| `messages` | 实际对话，每条增加本地稳定 `message_id` |
| `decision_message_ids` | **本次尝试新增**的 assistant 消息 ID，不含历史尝试的决策 |
| `tools` / `tools_snapshot_id` | 当时发送给模型的工具 schema 及 SHA-256 |
| `capabilities` / `capabilities_snapshot_id` | 本轮运行读取的能力目录快照及 SHA-256 |
| `model` | 请求使用的 `id`、调用方提供的 `revision`、显式传入的 `generation_parameters` |
| `outcome` | 原始执行状态、事件、自动分数，不是任务达成的人工结论 |

消息 ID 只保存在本地；发送给模型、导出训练消息时剥离，不污染模型协议。
相同历史消息在后续尝试中保留相同 ID，避免重复标注/导出历史决策。

`model.revision` 未提供时为 null，不冒充已探测到模型服务内部 checkpoint。
`generation_parameters` 仅记录显式传入的生成参数，不包含服务端默认参数；它们也会
实际传入模型调用。不会序列化配置中的 API key / daemon token；但用户文本、原语结果
可能包含业务敏感信息，发布训练集前仍需自行审查和脱敏。

**不要修改 raw 来标注。** 为兼容旧 API，`outcome.human_reward/human_notes` 槽位暂时
保留，但新流程的人工判断写入单独 annotation。标注绑定整个源记录的摘要，源记录
被改动后，旧标注会失效，避免计划和执行证据被悄悄替换。

## 2. 标注：`r2r.annotation.v1`

在 `llm_agent/` 目录执行：

```bash
python3 annotations.py init 'raw/*.jsonl' --output annotations/review-v1.jsonl
```

每个本次新增的 assistant 决策生成一条 `pending` 标注。校验失败后同一次尝试重新
调用模型，会生成多条标注；后续尝试中的历史决策不会再次生成标注。

### 只读索引和预览

- `annotation_id`：由源 context + message ID 确定，同一决策稳定不变。
- `source_context_id` / `target_message_id`：精确定位被评价的模型输出。
- `source_record_digest`：源记录摘要；raw 改动将触发校验失败。
- `source_response`：原答案只读预览。工具 arguments 尽可能解码为对象，方便阅读。
- `source_execution`：**原答案**的实际执行证据概况，不是修正答案的执行结果。

### 人工填写字段

| 字段 | 规则 |
|---|---|
| `annotation_version` | 正整数。首次审核可编辑生成的 v1；发布后修订请复制记录并递增版本 |
| `review_status` | `pending` / `approved` / `rejected` / `excluded` |
| `reviewer` | 审核者标识，approved 时必填 |
| `plan_quality` | `correct` / `incorrect` / `uncertain`；approved 时必须为 correct |
| `goal_satisfied` | 原始执行是否达成用户目标：true / false / null，与计划质量分开 |
| `error_category` | null 或 invalid_tool_call / invalid_plan / wrong_primitive / wrong_parameters / missing_dependency / goal_mismatch / environment / unknown / other |
| `corrected_response` | 人工修正的完整 assistant 消息，无需修正时 null |
| `human_reward` | 可选有限数值 [-1,1]；approved 不能同时给非正分 |
| `notes` | 人工说明，不自动作为模型训练目标 |

**approved 表示“该输出适合作为学习目标”，不是“原任务已经成功”。** 环境失败时，
可以给合理计划 approved + correct，同时填写 goal_satisfied=false。使用修正答案时，
plan_quality 评价修正后的目标，goal_satisfied 仍描述原始执行。

### 修改答案

不要改 `source_response`，将其复制到 `corrected_response` 再编辑。修正的工具调用
`function.arguments` 支持直接填写 JSON 对象，导出时会序列化为字符串。

例如，修正后的消息可以是：

```json
{
  "role": "assistant",
  "content": null,
  "tool_calls": [{
    "id": "call_corrected",
    "type": "function",
    "function": {
      "name": "submit_plan",
      "arguments": {"steps": [{
        "step_id": "marker",
        "action": "R2R.Test.Marker",
        "params": {"marker_file": "/tmp/marker.json"}
      }]}
    }
  }]
}
```

这里只验证工具名、消息结构和 JSON 参数，不复制 daemon 的任务语义校验器。
人工修正的计划应另行提交 daemon 做校验/执行；导出始终将修正目标标为 `UNVERIFIED`，
不继承原答案的成功状态、session 或事件。本版本尚未提供修正计划再执行后的证据关联接口。

### 校验与版本选择

```bash
python3 annotations.py validate 'raw/*.jsonl' 'annotations/*.jsonl'
```

同一决策采用最高 annotation_version；更高版本的 pending/rejected/excluded 可以
撤回先前批准。相同版本内容冲突直接报错，不按文件顺序猜测。完全相同的重复输入去重。

## 3. SFT：`r2r.sft.v1`

```bash
python3 export_dataset.py 'raw/*.jsonl' \
  --format sft --annotations 'annotations/*.jsonl' \
  --out-train datasets/sft-train.jsonl --out-val datasets/sft-val.jsonl
```

默认**仅导出人工 approved 的决策**。没有合格样本会报错，不把自动分数当作人工标签。
输出路径必须全新且相互不同，拒绝覆盖已有 raw、标注或训练文件。

每条训练样本包含：

```text
schema_version: r2r.sft.v1
sample_id / context_id / parent_context_id / root_context_id
prompt:     目标 assistant 之前的全部消息，剥离本地 message_id
completion: 仅包含目标 assistant 消息（原答案或人工修正）
tools:      原始工具定义快照
metadata:   源决策、标注版本、模型信息、来源、目标执行证据及 loss_scope
```

假设轨迹为 `目标 → 错误计划 A → 失败反馈 → 重规划要求 → 正确计划 B → 成功反馈`：

- B 的 prompt 包含 A、失败反馈和重规划要求；A 只是已知历史，**不是本样本学习目标**。
- B 的 completion 只含 B，不含之后的成功反馈、outcome 或人为评分。
- 不把 B 移到首次规划上下文，否则会丢失它原本依赖的失败信息。
- 标注的自然语言 notes、reviewer 以及未来执行反馈不拼进模型输入。

导出是框架中立的 conversational prompt/completion 数据。训练适配器必须按目标
模型的 chat template 处理 tools，并将损失限制到 **completion 部分**。metadata 中
`loss_scope=completion_only` 只是契约说明，**不会自动配置训练器**。
不要简单拼接为 messages 后对全部 assistant 消息算损失。尚未运行真实模型微调。

`metadata.target_execution` 对原答案指向它自己的工具反馈；多工具批次标为 MULTI_TOOL，
不冒充整批都已执行。人工修正一律为 UNVERIFIED，session=null、证据列表为空。
`metadata.source_goal_satisfied` 是对原始执行的人工判断，不代表修正计划已达成目标。

### 可选的自动弱标签

```bash
python3 export_dataset.py 'raw/*.jsonl' --format sft --include-auto-completed \
  --out-train datasets/weak-train.jsonl --out-val datasets/weak-val.jsonl
```

此选项**显式开启后**，只选择单一 submit_plan、其对应工具结果和整个尝试均为
COMPLETED、session 匹配且有效分数为正的决策。整条成功轨迹里先前校验失败的答案
不会被选中。批量工具调用、失败、UNKNOWN 和负分不会自动进入 SFT。

来源标为 `auto_completed_unreviewed`，不是人工审核。对该决策已存在任何标注时，
标注优先：pending/rejected/excluded 不会被自动规则重新选中。

## 4. 切分、兼容性与边界

- 按 root_context_id 分组切分，校验和重规划产生的共同历史不能跨 train/val。
  发现同一 message ID 出现在不同 root 下时拒绝导出。
- 这不等于语义去重：不同运行的同义目标、相同场景仍需额外按业务场景划分评估集。
- 原始轨迹中的工具调用必须有且仅有对应反馈；保留失败时的非法 JSON 参数作为
  历史，但被批准的训练目标必须有合法工具调用结构。
- 旧轨迹可继续 `--format raw` 汇总；默认 raw 模式只是兼容的轨迹收集，不是 SFT。
  缺少工具快照和稳定消息 ID 的旧数据，SFT 导出明确拒绝，不根据当前目录伪造历史。
- 未实现 DPO 配对：不同输入上下文下的失败/成功方案不直接配成 chosen/rejected。
- 未实现图像数据采集/视觉微调格式；当前 v2 校验器明确只接受文本/工具消息。
- 未实现自动脱敏、训练器适配及真实微调效果评估。
