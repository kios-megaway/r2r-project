# R2R LLM Sidecar

用一个本地部署的 4-8B 级 VLM 接管 R2R 的**任务规划**（不碰 STSA 竞价/派发热路径）。
与 Task 规划及仲裁的关系见完整工作区的 `docs/developer-guide/llm-agent/README.md`。本目录是一个**独立部署的工具**，不进
`packaging/build_dist.sh` 的打包——它跑在有 GPU/能起 vLLM 的机器上，未必是
承载 daemon 的机器人节点。

## 职责边界

| | R2R daemon | Sidecar（本目录） |
|---|---|---|
| 任务分解、参数生成 | 不做 | 做（喂给 LLM） |
| 计划语法/语义校验 | 做（`validate_plan`，权威） | 只转发校验结果给模型 |
| 节点选择/竞价 | 做（STSA） | 不做、不问 |
| 失败归因 | 提供结构化事件 | 读事件、决定是否重规划 |
| 训练数据落盘 | 提供原始素材（journal 可查） | 做导出、落盘 transcript |

## 文件

- `daemon_client.py` — 对接既有 daemon WS JSON 协议的轻量异步客户端，零新协议。
- `tool_schema.py` — 从 `capability_catalog` 的统一原语契约实时生成 OpenAI tool schema（不写死能力清单）。
- `agent_loop.py` — 核心循环：NL 目标 → 模型调 `submit_plan` → `validate_plan`
  →（失败则把 issues 喂回模型）→ 返回待审核包。人工通过 `approve_and_execute` 提交审核摘要后执行。
  显式 `execution_mode="auto"` 保留自动派发与执行失败后的重规划。
- `annotations.py` — 创建/校验独立的逐决策标注，不修改 raw。
- `training_data.py` — 数据版本、消息配对、标注引用及单决策 SFT 样本生成。
- `export_dataset.py` — 兼容 raw 汇总，或按审核结果导出 prompt/completion SFT。
- `../primitives/python/R2R_VLM_Milestone.py` — step 可选后置校验的内部执行原语；与 VLA 共享已有相机 Stream，调用外部 VLM，不使用 Blob 中转。

## 任务审核

默认 `AgentLoopConfig(execution_mode="review")` 返回 `REVIEW_REQUIRED`，完整草稿位于
`result.outcome["review_bundle"]`，其中保留 `input`、`services`、`roles` 和图版本。
审核通过后调用 `await loop.approve_and_execute(bundle, approved_digest=reviewed_digest)`；
`reviewed_digest` 由审核者从审核输出中确认。客户端和 daemon 均会复核任务与契约内容，
执行计划再锁定所审核的原语版本和完整契约。

`plan_review_cli.py` 提供 `draft`、`inspect` 和 `execute --approve` 三个入口，全部使用
WebSocket 管理接口。完整命令、字段表及外部工具接入见
[AI 编写与人工审核](../../docs/developer-guide/tasks/ai-authoring.md) /
[AI authoring and human review](../../docs/en/developer-guide/tasks/ai-authoring.md)。
任务工具声明来自 daemon 提供的 Task Schema，并按当前能力目录选择可用原语与可选控制功能。

## 快速开始

```bash
# 在 llm_agent/ 目录，使用 Python 3.10+ 独立环境
python3 -m pip install -r requirements.txt

python3 - <<'PY'
import asyncio
import openai
from daemon_client import DaemonClient
from agent_loop import AgentLoop, AgentLoopConfig

async def main():
    cfg = AgentLoopConfig(
        daemon_url="ws://127.0.0.1:30928",
        openai_base_url="http://127.0.0.1:8000/v1",  # 你的 vLLM/ollama 端点
        model="local-vlm",
        transcript_path="raw/run.jsonl",  # 每次尝试结束立即保存
    )
    client = openai.OpenAI(base_url=cfg.openai_base_url, api_key=cfg.openai_api_key)
    async with DaemonClient(cfg.daemon_url, token=cfg.daemon_token) as daemon:
        loop = AgentLoop(cfg, daemon, client)
        result = await loop.run("把 3 和 4 相加")
        print("尝试次数:", len(result.attempts))
        print(result.outcome)

asyncio.run(main())
PY
```

## 标注与微调数据

当前采集 `r2r.transcript.v2`：消息有稳定 ID，保存当时的工具/能力快照和模型信息。
执行轨迹不可用来直接全量 SFT；人工标注另存，按单次 assistant 决策生成训练目标。
完整字段、修正规则和训练损失约定见 [DATA_FORMAT.md](DATA_FORMAT.md)。

```bash
# 生成 pending 标注；编辑 reviewer/review_status/plan_quality，必要时填 corrected_response
python3 annotations.py init 'raw/*.jsonl' --output annotations/review-v1.jsonl
python3 annotations.py validate 'raw/*.jsonl' 'annotations/*.jsonl'

# 默认只导出人工 approved 的决策，输出文件必须不存在
python3 export_dataset.py 'raw/*.jsonl' --format sft --annotations 'annotations/*.jsonl' \
  --out-train datasets/sft-train.jsonl --out-val datasets/sft-val.jsonl
```

- `prompt` 包含目标决策之前的历史，`completion` 只有该次 assistant 输出。
- 重规划时保留失败计划作为上下文，但不自动把它作为正确答案训练。
- 人工修正标为 UNVERIFIED，不继承原计划执行结果。
- 按 root_context_id 切分 train/val，避免同一重规划链跨集合。
- `--include-auto-completed` 可显式启用执行成功的弱标签，默认关闭。
- 旧记录可通过 `--format raw` 汇总；缺失工具快照的旧数据不能无损变成 v2。
- 训练端必须只对 completion 算损失；此处不启动模型微调，也不生成 DPO 配对。

## 换模型（自迭代闭环的"新模型上线"）

只需改 `AgentLoopConfig.openai_base_url`/`model` 指向新模型的服务端点，
R2R 侧不需要任何改动。

## 重规划与执行状态

- 每次尝试有独立 `context_id`，`parent_context_id` 指向前次尝试，
  `root_context_id` 关联同一次运行的全部尝试。
- `run()` 返回最后一次尝试的状态，`result.attempts` 保存各次独立快照。
- 配置 `transcript_path` 后即时追加每次尝试。未配置时可使用
  `save_transcript(result, path)` 一次保存全部尝试。不要对已经即时保存的结果
  再保存到同一路径，否则会重复追加。
- `FAILED` 且允许重试才重规划；`CANCELLED`、模型拒绝或无工具调用时停止。
- `UNKNOWN` 是 Sidecar 本地的观察失败状态（非 daemon 新状态）：例如派发
  响应丢失、找不到 session、等待终态超时。任务可能仍在运行，不自动再次派发，
  不全局取消，默认 reward 为空，需人工核实。
- 平时仅轮询 summary，终态后取一次 events，写入工具结果和 transcript。

## 离线回归测试

从本目录执行；测试不连接模型或 daemon。新增配置测试需要 PyYAML（见
`config/fulfillment/requirements.txt`），原 Sidecar 数据测试仍只依赖标准库：

```bash
python3 -m unittest discover -s tests -v
```

真实模型、真实多节点重规划仍待集成验证；单节点真实 daemon/Worker 加标注/SFT 流程已通过 10 项检查，
复现及证据说明见 `tests/e2e/README.md`。即时落盘不等于中途崩溃恢复：
进程在当前尝试结束前退出时，该尝试可能未被保存。

视觉阶段门的 task 配置、输入与信号时序见 [MILESTONE.md](MILESTONE.md)。

Milestone API/model/key 默认集中配置在运行节点用户的 `~/.config/r2r/milestone.json`
（支持 XDG_CONFIG_HOME）。Task 不必指定 evaluator.profile；明文 Key 文件要求 0600。
模板为 `config/milestone/global.example.json`，覆盖优先级和多模型配置见 Milestone 指南。

动态目标的单次前置仓模拟样例见 `config/fulfillment/README.md`：R2R.FC.Goal.WebSocket
接收一次用户需求并发布goal Stream，动作与milestone.context_inputs.goal使用同一冻结
目标。真实WS/Worker/Stream，显式模拟机器人和VLA；本次不增加DAG循环。

单节点有界foreach已在单目标样例之外提供：config/fulfillment/FOREACH.md。批次目标到达后
由C++运行时展开顺序子流程，动作与Milestone使用独立item上下文；目前一个组/最多16件，
两设备交接尚未实施。含foreach的Sidecar计划默认不整体重试、不自动给训练正奖励。

## P0 业务记录（可选）

已新增本机常驻操作顺序记录、`DaemonClient.business_report()` 分页查询和 `episodes.py` 离线导出。
不改变原有 session 状态或 transcript；图像仍用已有 Stream，证据按 Milestone ID 关联。
导出默认且仅为诊断用途，不自动成为训练标签。开启方式、来源权限与限制见
[BUSINESS_RECORDS.md](BUSINESS_RECORDS.md)。Flow 内容锁定见下文；候选晋升尚未实施。

## P1 Flow 内容锁定（第一批）

`flow_assets.py` 可从独立 flow.yaml 与捕获的能力目录生成 `flow.lock.json`，
再生成带内容引用的 JSON 计划。daemon 校验计划/锁/当前目录契约一致性，
会话与 Episode 记录 Flow revision。旧任务不需要迁移。

这是内容身份与初步运行归因，不是模型/驱动制品证明或审批发布。
使用与限制见 [FLOW_ASSETS.md](FLOW_ASSETS.md)；模拟描述文件见
[resident-operations/flow.yaml](../config/resident-operations/flow.yaml)。


## 简洁任务入口

应用调用 `DaemonClient.start_task()`，等待资源就绪后 `TaskHandle.submit_goal(payload)`，
通过返回的 request handle 等待或查询结果，不用自己写 operation_requests Stream。
任务以 operations.steps 声明顺序，编译器生成内部控制配置；原语保持 execute/while。
用法、幂等/超时边界及本机限制见 [SIMPLE_TASKS.md](../config/resident-operations/SIMPLE_TASKS.md)。


## 常驻请求级 LLM（2026-09-21）

`RequestAgentLoop` 面向应用选定的常驻任务：自然语言 → 一个业务 payload → 单次请求结果，
不等待 session 结束，不自动重试动作。`operations` 任务也已接入 Flow 内容锁。
接入、重连和诊断记录见 [REQUEST_AGENT.md](REQUEST_AGENT.md)；旧有限任务 AgentLoop 不变。


## 能力契约与 Harness

Task 仲裁器与本 Sidecar 共用 `r2r.capability.v1` 原语契约。Sidecar 使用 `capability_catalog` 分页查询原语版本、请求接口及输入输出声明，工具枚举和能力提示保持同一版本化引用；`list_primitives` 继续提供既有原始声明。

`AgentLoopConfig(collect_trace=True)` 在任务终态后拉取固定日志水位的元数据轨迹，存入 `outcome.trace`；默认关闭。查询失败写入 `outcome.trace_error`，不修改任务执行结果。该轨迹复用已有 journal，图像、完整模型上下文和中间数据需按测试目标显式采集。

安装公共 Python SDK 后，可使用 `python -m r2r.harness trace SESSION --out trace.json` 导出，使用 `python -m r2r.harness evaluate trace.json` 做纯离线证据断言。离线断言检查完整性、终态和动作出现情况，不调用模型或执行动作。它与本模块的人工标注、训练数据导出分别使用，模型语义效果仍由相应评测集验证。

任务出现传输错误、节点失联、执行超时、未确认终态或待确认停止时，Sidecar 保留已知会话状态，并标记 `execution_uncertain: true`、`retryable: false`，停止自动重规划；失败会话无法取得终态事件时采用相同处理。这类尝试不自动生成奖励，应先核查执行结果及设备状态，再决定下一次请求。
