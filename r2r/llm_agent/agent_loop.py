"""The tools for organizing natural language goals are called, planned, monitored and reprogrammed.

The model is responsible for generating the plan; daemon is responsible for verifying the plan, selecting nodes and bidding.
This module maintains the number of replannings and historical plans within the process.
"""
from __future__ import annotations

import asyncio
import copy
import inspect
import hashlib
import json
import logging
import uuid
from dataclasses import dataclass, field
from typing import Any, Optional

from daemon_client import DaemonClient, DaemonError
from tool_schema import build_capability_prompt, build_tools

logger = logging.getLogger("llm_agent")

# ErrorClass training award based on daemon; None means not included in the training set.
ERROR_CLASS_REWARDS: dict = {
    "TIMEOUT": 0.3,          # It's mostly a slow environment, not a model's fault.
    "PRECONDITION": -0.8,
    "PRIMITIVEERROR": -0.5,
    "NODELOST": 0.0,         # Environmental issues, impunity model
    "RESOURCEMISSING": 0.0,
    "CANCELLED": None,       # Dropped, not included in the training set.
}


def compute_auto_reward(outcome: dict) -> Optional[float]:
    """Rating by outcome.status/first_error_class. COMPLETED constant +1.0; FAILED by
    first_error_class Checklist; it is not possible to detect (e.g. NoToolCall) conservative to -0.5.
    CANCELLED / UNKNOWN does not automatically score, and communication or modelling services anomalies can also be visible for setting up auto_reward=None.
    """
    status = outcome.get("status")
    if status == "COMPLETED":
        return 1.0
    if status in {"CANCELLED", "UNKNOWN"}:
        return None
    # daemon JSON uses UPPER_SNAKE_CASE; compatible with earlier transcript/mock CamelCase.
    error_class = str(outcome.get("first_error_class") or "").replace("_", "").upper()
    if error_class in ERROR_CLASS_REWARDS:
        return ERROR_CLASS_REWARDS[error_class]
    return -0.5

# Final set: Aligns with SessionSummary.status 's extraction value (task_journal.hpp).
_TERMINAL_STATUSES = {"COMPLETED", "FAILED", "CANCELLED"}

_SYSTEM_PROMPT_TEMPLATE = """你是一个机器人任务规划器。你的工作是把用户的自然语言目标转成一个由已知\
原语组成的执行计划，通过 submit_plan 工具提交。

当前可用原语（id(参数) — 说明）：
{capabilities}

规则：
- 只能使用上面列出的原语 id，不要编造不存在的原语。
- 使用 graph_version: 2，为所有步骤填写稳定 step_id，独立根步骤可能并行。
- 传值使用结果引用，单纯等待完成使用 depends_on，具名信号使用 waits。
- 提交完整草稿；默认校验后等待人工审核，只有显式 auto 模式直接执行。
- 参数按原语签名填写；没有把握的参数用默认值（不写即可）。
- 如果计划提交后校验失败，你会收到具体的错误列表，据此修正后重新调用 submit_plan。
- 如果计划执行失败，你会收到失败原因，判断是否可以调整参数后重新提交；如果是环境问题\
（比如节点离线），如实告知而不要无意义地重试。
"""


@dataclass
class AgentLoopConfig:
    daemon_url: str = "ws://127.0.0.1:30928"
    daemon_token: Optional[str] = None
    openai_base_url: str = "http://127.0.0.1:8000/v1"
    openai_api_key: str = "not-needed"
    model: str = "local-vlm"
    execution_mode: str = "review"
    review_path: Optional[str] = None
    max_tool_iterations: int = 6  # Upper limit of single-wheel model round-trip tool (preventing dead circulation)
    max_replans: int = 2  # Number of times replanning allowed after failure of implementation
    poll_interval_s: float = 1.0
    session_wait_timeout_s: float = 120.0
    session_discover_timeout_s: float = 10.0  # inject_plan later session appears at the ceiling of list_sessions
    transcript_path: Optional[str] = None  # Append the drop-off drive as soon as it is configured.
    collect_trace: bool = False
    model_revision: Optional[str] = None  # Checkpoint/deployment version from caller, without extrapolation of service-end version
    generation_parameters: dict = field(default_factory=dict)

    def __post_init__(self) -> None:
        if self.execution_mode not in {"review", "auto"}:
            raise ValueError("execution_mode must be review or auto")
        allowed = {"temperature", "top_p", "max_tokens", "max_completion_tokens", "seed",
                   "frequency_penalty", "presence_penalty"}
        if not isinstance(self.generation_parameters, dict) or set(self.generation_parameters) - allowed:
            raise ValueError("generation_parameters 仅接受生成参数，不接受凭据或请求覆盖字段")
        if any(type(value) not in {int, float} for value in self.generation_parameters.values()):
            raise ValueError("generation_parameters 的值必须是数值，不接受嵌套对象或文本")
        json.dumps(self.generation_parameters, allow_nan=False)
        if self.max_replans < 0 or self.max_tool_iterations < 1:
            raise ValueError("max_replans 必须非负，max_tool_iterations 必须为正")
        if min(self.poll_interval_s, self.session_wait_timeout_s,
               self.session_discover_timeout_s) <= 0:
            raise ValueError("轮询间隔和会话超时必须为正")


@dataclass
class RunResult:
    context_id: str
    parent_context_id: str
    session_id: Optional[str]
    messages: list = field(default_factory=list)
    outcome: dict = field(default_factory=dict)
    root_context_id: str = ""
    attempts: list = field(default_factory=list, repr=False)  # Independent snapshot, not a single JSONL
    tools: list = field(default_factory=list)
    capabilities: list = field(default_factory=list)
    capability_contracts: list = field(default_factory=list)
    model_info: dict = field(default_factory=dict)
    decision_message_ids: list = field(default_factory=list)

    def to_transcript(self) -> dict:
        outcome = copy.deepcopy(self.outcome)
        outcome.setdefault("auto_reward", compute_auto_reward(self.outcome))
        outcome.setdefault("human_reward", None)
        outcome.setdefault("human_notes", None)
        return {
            "schema_version": "r2r.transcript.v2",
            "tools": copy.deepcopy(self.tools),
            "tools_snapshot_id": _snapshot_id(self.tools),
            "capabilities": copy.deepcopy(self.capabilities),
            "capabilities_snapshot_id": _snapshot_id(self.capabilities),
            "capability_contracts": copy.deepcopy(self.capability_contracts),
            "model": copy.deepcopy(self.model_info),
            "decision_message_ids": list(self.decision_message_ids),
            "context_id": self.context_id,
            "parent_context_id": self.parent_context_id,
            "session_id": self.session_id,
            "root_context_id": self.root_context_id or self.context_id,
            "messages": copy.deepcopy(self.messages),
            "outcome": outcome,
        }


def save_transcript(result: "RunResult", path: str) -> None:
    """Adds an independent record of each attempt; the old call save_transcript(await run(...), path) is still available.

    If transcript_path is configured, run() will be saved instantaneously, without the need to call this function on the same path.
    Every call by the visible is an additional operation without weighting.
    """
    import os

    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "a", encoding="utf-8") as f:
        for attempt in result.attempts or [result]:
            f.write(json.dumps(attempt.to_transcript(), ensure_ascii=False) + "\n")


class AgentLoop:
    def __init__(self, config: AgentLoopConfig, daemon: DaemonClient, openai_client: Any):
        """openai_client: Arbitrary realization of the objects of `.chat.completions.create(**kwargs)` -
        Production environment `openai.OpenAI(base_url=..., api_key=...)`; MVP/ single-scale mock.
        Not in this document report openai, keep "openAI compatible with SDK/mock".
        """
        self.cfg = config
        self.daemon = daemon
        self.client = openai_client
        self._dispatched_reviews: set[str] = set()

    async def run(self, nl_goal: str, parent_context_id: str = "") -> RunResult:
        """Returns the last attempt and attempts snapshot; configuration transcript_path can be saved step by step."""
        primitives_resp = await self.daemon.list_primitives(warm=True)
        primitives = primitives_resp.get("primitives", [])
        capability_contracts = []
        if hasattr(self.daemon, 'capability_catalog'):
            after = ''
            while True:
                page = await self.daemon.capability_catalog(after=after, limit=64)
                capability_contracts.extend(page['items'])
                if not page.get('next_after'):
                    break
                if page['next_after'] <= after:
                    raise RuntimeError('capability cursor did not advance')
                after = page['next_after']
        authoring_schema = await self.daemon.task_schema() if hasattr(self.daemon, "task_schema") else None
        tools = build_tools(capability_contracts or primitives, authoring_schema=authoring_schema)
        messages: list = [
            {"role": "system", "content": _SYSTEM_PROMPT_TEMPLATE.format(
                capabilities=build_capability_prompt(capability_contracts or primitives))},
            {"role": "user", "content": nl_goal},
        ]
        attempts = []
        root_context_id = ""
        model_info = {"id": self.cfg.model, "revision": self.cfg.model_revision,
                      "generation_parameters": copy.deepcopy(self.cfg.generation_parameters)}
        for attempt_index in range(self.cfg.max_replans + 1):
            # Send a ID at a time; the previous round of session cannot be misidentified when the scaffold is not yet visible.
            context_id = f"ctx_{uuid.uuid4().hex}"
            root_context_id = root_context_id or context_id
            decision_start = len(messages)
            outcome = await self._plan_and_execute_once(messages, tools, context_id, nl_goal)
            _assign_message_ids(messages)
            decision_ids = [m["message_id"] for m in messages[decision_start:] if m["role"] == "assistant"]
            attempt = RunResult(
                context_id=context_id, parent_context_id=parent_context_id,
                session_id=outcome.get("session_id"),
                messages=copy.deepcopy(messages), outcome=copy.deepcopy(outcome),
                root_context_id=root_context_id, tools=copy.deepcopy(tools),
                capabilities=copy.deepcopy(primitives), capability_contracts=copy.deepcopy(capability_contracts), model_info=copy.deepcopy(model_info),
                decision_message_ids=decision_ids,
            )
            attempts.append(attempt)
            if self.cfg.transcript_path:
                save_transcript(attempt, self.cfg.transcript_path)

            # UNKNOWN indicates that the observation failed rather than the task failed: the old task may still be operational and not duplicated.
            if (outcome.get("status") != "FAILED"
                    or not outcome.get("retryable", True)
                    or attempt_index == self.cfg.max_replans):
                return RunResult(
                    context_id=context_id, parent_context_id=parent_context_id,
                    session_id=attempt.session_id, messages=copy.deepcopy(messages),
                    outcome=copy.deepcopy(outcome), root_context_id=root_context_id,
                    tools=copy.deepcopy(tools), capabilities=copy.deepcopy(primitives),
                    capability_contracts=copy.deepcopy(capability_contracts), model_info=copy.deepcopy(model_info), decision_message_ids=decision_ids,
                    attempts=attempts,
                )

            parent_context_id = context_id
            logger.info("会话失败（%s），发起第 %d 次重规划",
                        outcome.get("first_error_class"), attempt_index + 1)
            messages.append({
                "role": "user",
                "content": (
                    "上一次计划执行失败：error_class="
                    f"{outcome.get('first_error_class')}, detail="
                    f"{outcome.get('first_error_detail')}。请根据工具结果中的事件调整后重新提交计划，"
                    "或如果这是环境问题（比如节点不可用），说明情况。"
                ),
            })

    async def _plan_and_execute_once(self, messages: list, tools: list,
                                     context_id: str, nl_goal: str) -> dict:
        """A common attempt is made to verify the correction; each attempt is made to send up to one real plan."""
        for _ in range(self.cfg.max_tool_iterations):
            try:
                # Keeps the synchronised client compatible, but does not block the cycle of events where daemon is being asked.
                _assign_message_ids(messages)
                request = {"model": self.cfg.model, "messages": _api_messages(messages),
                           "tools": copy.deepcopy(tools), **copy.deepcopy(self.cfg.generation_parameters)}
                create = self.client.chat.completions.create
                if inspect.iscoroutinefunction(create):
                    resp = await create(**request)
                else:
                    resp = await asyncio.to_thread(
                        create, **request)
                    if inspect.isawaitable(resp):
                        resp = await resp
                msg = resp.choices[0].message
                messages.append(_assistant_message_to_dict(msg))
            except Exception as e:
                return {"status": "FAILED", "first_error_class": "ModelError",
                        "first_error_detail": str(e), "retryable": False, "auto_reward": None}

            tool_calls = getattr(msg, "tool_calls", None) or []
            if not tool_calls:
                return {"status": "FAILED", "first_error_class": "NoToolCall",
                        "first_error_detail": "模型未调用 submit_plan", "retryable": False}

            outcome = None
            for tc in tool_calls:
                if outcome is not None:
                    # Every tool_call in the same article must respond, even if it is not implemented.
                    messages.append(_tool_result_message(tc.id, {
                        "skipped": True, "reason": "本轮计划已派发或已停止，不再执行其余工具调用",
                    }))
                    continue
                name = tc.function.name
                try:
                    args = json.loads(tc.function.arguments)
                    if not isinstance(args, dict):
                        raise ValueError("工具参数必须是 JSON object")
                except (ValueError, TypeError) as e:
                    messages.append(_tool_result_message(tc.id, {"error": str(e)}))
                    continue

                if name == "list_nodes":
                    try:
                        nodes = await self.daemon.list_nodes()
                        messages.append(_tool_result_message(tc.id, nodes))
                    except Exception as e:
                        outcome = {"status": "FAILED", "first_error_class": "DaemonCommunicationError",
                                   "first_error_detail": str(e), "retryable": False, "auto_reward": None}
                        messages.append(_tool_result_message(tc.id, outcome))
                elif name == "describe_primitive":
                    try:
                        contract = await self.daemon.describe_primitive(args['primitive_id'])
                        messages.append(_tool_result_message(tc.id, contract))
                    except Exception as error:
                        messages.append(_tool_result_message(tc.id, {"error": str(error)}))
                elif name == "submit_plan":
                    outcome = await self._submit_and_await(args, context_id, nl_goal, messages, tc.id)
                else:
                    messages.append(_tool_result_message(tc.id, {"error": f"未知工具 {name}"}))
            if outcome is not None:
                return outcome

        return {"status": "FAILED", "first_error_class": "MaxToolIterations",
                "first_error_detail": "模型反复调用工具但未能提交出合法计划"}

    async def _submit_and_await(self, plan_args: dict, context_id: str, nl_goal: str,
                                messages: list, tool_call_id: str) -> Optional[dict]:
        plan = copy.deepcopy(plan_args)
        plan.setdefault("name", f"llm_plan_{context_id}")
        if not isinstance(plan.get("metadata", {}), dict):
            messages.append(_tool_result_message(tool_call_id, {"validated": False, "issues": [
                {"severity": "error", "code": "bad-field-type", "path": "/metadata", "message": "metadata must be an object"}]}))
            return None
        plan.setdefault("metadata", {}).update(description=nl_goal, context_id=context_id)
        session_id = None
        dispatch_started = False
        try:
            vr = await self.daemon.validate_plan(plan, strict=True, review=self.cfg.execution_mode == "review")
            if not vr.get("valid", False):
                messages.append(_tool_result_message(tool_call_id, {
                    "validated": False, "issues": vr.get("issues", []),
                }))
                return None

            if self.cfg.execution_mode == "review":
                if not isinstance(vr.get("review"), dict) or not vr.get("coverage", {}).get("contracts_complete", False):
                    raise ValueError("The daemon must provide a complete contract review before approval.")
                bundle = {"schema_version": "r2r.plan-review-bundle.v1", "plan": copy.deepcopy(plan),
                          "validation": copy.deepcopy(vr), "context_id": context_id}
                bundle["review_digest"] = _snapshot_id(bundle)
                if self.cfg.review_path:
                    from pathlib import Path
                    # Exclusive creation preserves a previous human review.
                    with Path(self.cfg.review_path).open("x", encoding="utf-8") as output:
                        json.dump(bundle, output, ensure_ascii=False, indent=2, allow_nan=False)
                        output.write("\n")
                outcome = {"status": "REVIEW_REQUIRED", "validated": True, "dispatched": False,
                           "retryable": False, "auto_reward": None, "review_bundle": bundle}
                messages.append(_tool_result_message(tool_call_id, outcome))
                return outcome

            dispatch_started = True
            try:
                await self.daemon.inject_plan(plan)
            except DaemonError as e:
                outcome = {"status": "FAILED", "first_error_class": "DispatchError",
                           "first_error_detail": str(e), "issues": e.data,
                           "validated": True, "dispatched": False}
            else:
                session_id = await self._discover_session(context_id)
                if session_id is None:
                    outcome = {"status": "UNKNOWN", "first_error_class": "SessionNotFound",
                               "first_error_detail": "派发已接受，但未找到对应会话；任务可能仍在运行",
                               "retryable": False}
                else:
                    outcome = await self._await_terminal(session_id)
                outcome.update(validated=True, dispatched=True)
                if any(isinstance(step, dict) and ("foreach" in step or
                       (isinstance(step.get("milestone"), dict) and step["milestone"].get("enabled", True))) for step in plan["steps"]):
                    # v1 step policies are fail/continue, never implicit action retries.
                    # COMPLETED may be an explicit continue after a visual FAIL. Until
                    # evidence is imported into the training pipeline, require review.
                    outcome.update(retryable=False, auto_reward=None, milestone_review_required=True)
        except Exception as e:
            # inject may have been successful over time, and transtask anomalies cannot be considered a failed retest.
            outcome = {"status": "UNKNOWN" if dispatch_started else "FAILED",
                       "first_error_class": "DaemonCommunicationError",
                       "first_error_detail": str(e), "retryable": False, "auto_reward": None}
        if session_id is not None:
            outcome["session_id"] = session_id
        messages.append(_tool_result_message(tool_call_id, outcome))
        return outcome

    async def approve_and_execute(self, bundle: dict, *, approved_digest: str) -> dict:
        """Execute the reviewed draft after checking its content and current contracts."""
        frozen = copy.deepcopy(bundle)
        supplied = frozen.pop("review_digest", None)
        if supplied != approved_digest or supplied != _snapshot_id(frozen):
            raise ValueError("Review content changed; generate and approve a new review.")
        if frozen.get("schema_version") != "r2r.plan-review-bundle.v1":
            raise ValueError("Unsupported review bundle schema")
        if approved_digest in self._dispatched_reviews:
            raise ValueError("This review was already dispatched by this agent; query its session.")
        plan, context_id = frozen["plan"], frozen["context_id"]
        current = await self.daemon.validate_plan(plan, strict=True, review=True)
        expected = {key: frozen["validation"]["review"][key] for key in ("plan_digest", "contracts_digest")}
        if (not current.get("valid") or not current.get("coverage", {}).get("contracts_complete", False)
                or any(current.get("review", {}).get(key) != value for key, value in expected.items())):
            raise ValueError("Plan or capability contracts changed; generate and approve a new review.")
        self._dispatched_reviews.add(approved_digest)
        try:
            await self.daemon.inject_plan(plan, expected_review=expected)
        except DaemonError:
            self._dispatched_reviews.remove(approved_digest)
            raise
        except Exception as error:
            return {"status": "UNKNOWN", "context_id": context_id, "retryable": False,
                    "first_error_class": "DaemonCommunicationError", "first_error_detail": str(error), "auto_reward": None}
        session_id = await self._discover_session(context_id)
        if session_id is None:
            return {"status": "UNKNOWN", "context_id": context_id, "retryable": False,
                    "first_error_class": "SessionNotFound", "auto_reward": None}
        outcome = await self._await_terminal(session_id)
        outcome.update(session_id=session_id, context_id=context_id, validated=True, dispatched=True, retryable=False)
        return outcome

    async def _discover_session(self, context_id: str) -> Optional[str]:
        """object_plan is a step-by-step (detach thread), session appears on list_sessions
        There's a short delay. Match with context_id -- that's what this new field's all about: don't guess.
        session_id, let's not assume that the newest " is my ".
        """
        deadline = asyncio.get_running_loop().time() + self.cfg.session_discover_timeout_s
        while asyncio.get_running_loop().time() < deadline:
            resp = await self.daemon.list_sessions(limit=50)
            for s in resp.get("sessions", []):
                if s.get("context_id") == context_id:
                    if s.get("session_id"):
                        return s["session_id"]
            remaining = deadline - asyncio.get_running_loop().time()
            if remaining > 0:
                await asyncio.sleep(min(0.3, remaining))
        return None

    async def _await_terminal(self, session_id: str) -> dict:
        deadline = asyncio.get_running_loop().time() + self.cfg.session_wait_timeout_s
        last_summary: dict = {}
        while asyncio.get_running_loop().time() < deadline:
            report = await self.daemon.session_report(session_id, include_events=False)
            summary = report.get("summary", {})
            last_summary = summary
            if summary.get("status") in _TERMINAL_STATUSES:
                outcome = {
                    "status": summary.get("status"),
                    "first_error_class": summary.get("first_error_class"),
                    "first_error_detail": summary.get("first_error_detail"),
                    "stop_confirmation": summary.get("stop_confirmation"),
                }
                # Only a summary of the interview is taken and the audit evidence is taken once in its final form.
                try:
                    report = await self.daemon.session_report(session_id, include_events=True)
                    outcome["events"] = report.get("events", [])
                except Exception as e:
                    outcome["events_error"] = str(e)
                error_class = str(outcome.get("first_error_class") or "").replace("_", "").upper()
                if (outcome.get("stop_confirmation") in {"PENDING", "UNKNOWN"}
                        or error_class in {"TRANSPORT", "TRANSPORTERROR", "NODELOST", "TIMEOUT"}
                        or any(event.get("status") == "RESULT_UNCONFIRMED" for event in outcome.get("events", []))
                        or (outcome["status"] == "FAILED" and "events_error" in outcome)):
                    outcome.update(retryable=False, execution_uncertain=True, auto_reward=None)
                if self.cfg.collect_trace:
                    try:
                        events, after, through, gap, trace_summary = [], 0, None, False, None
                        while True:
                            trace = await self.daemon.session_trace(session_id, after=after, through=through)
                            page = trace['page']
                            if through is None:
                                through = page['through']
                                trace_summary = copy.deepcopy(trace['summary'])
                            gap |= page.get('gap', False)
                            for event in page['events']:
                                cursor = event['journal_cursor']
                                gap |= cursor != after + 1
                                if cursor <= after or cursor > through:
                                    raise RuntimeError('invalid trace cursor')
                                after = cursor
                                events.append(event)
                            if not page['has_more']:
                                break
                            if not page['events']:
                                raise RuntimeError('trace cursor did not advance')
                        trace.pop('page')
                        trace.update(events=events, summary=trace_summary, through=through, gap=gap,
                                     complete=not gap and after==through and trace_summary.get('status') in _TERMINAL_STATUSES
                                              and trace_summary.get('stop_confirmation') not in {'PENDING','UNKNOWN'})
                        outcome['trace'] = trace
                    except Exception as error:
                        outcome['trace_error'] = str(error)
                return outcome
            remaining = deadline - asyncio.get_running_loop().time()
            if remaining > 0:
                await asyncio.sleep(min(self.cfg.poll_interval_s, remaining))
        return {"status": "UNKNOWN", "first_error_class": "PollTimeout",
                "first_error_detail": f"等待终态超时，最后已知状态: {last_summary.get('status')}",
                "last_known_status": last_summary.get("status"), "retryable": False}


def _assistant_message_to_dict(msg: Any) -> dict:
    """OpenAI SDK's ChatCompletionMessage -> landing / backfills pure dict for dialogue."""
    out: dict = {"role": "assistant", "content": msg.content}
    tool_calls = getattr(msg, "tool_calls", None)
    if tool_calls:
        out["tool_calls"] = [
            {
                "id": tc.id,
                "type": "function",
                "function": {"name": tc.function.name, "arguments": tc.function.arguments},
            }
            for tc in tool_calls
        ]
    return out


def _tool_result_message(tool_call_id: str, payload: dict) -> dict:
    return {"role": "tool", "tool_call_id": tool_call_id, "content": json.dumps(payload, ensure_ascii=False)}


def _snapshot_id(value: Any) -> str:
    payload = json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(",", ":"), allow_nan=False)
    return "sha256:" + hashlib.sha256(payload.encode("utf-8")).hexdigest()


def _assign_message_ids(messages: list) -> None:
    """Local stable ID with historical reservations, cross-references to the same message; no model given ID is used."""
    for message in messages:
        message.setdefault("message_id", "msg_" + uuid.uuid4().hex)


def _api_messages(messages: list) -> list:
    """Marks that the index is local metadata that cannot be sent to the model protocol."""
    return [{k: copy.deepcopy(v) for k, v in message.items() if k != "message_id"}
            for message in messages]
