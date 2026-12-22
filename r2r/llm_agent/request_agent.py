"""Opt-in LLM goal adapter for an already selected, running operations task.

Only business payloads are generated. No plan edits, task starts, retries,
physical recovery, session cancellation, or automatic training labels.
"""
from __future__ import annotations

import asyncio
import copy
import inspect
import json
from dataclasses import dataclass, field

from agent_loop import _assistant_message_to_dict, _tool_result_message
from daemon_client import GoalRejected, GoalSubmissionUnknown, TaskHandle
from episodes import from_session_report
from flow_assets import strict_json

GOAL_TOOL = {
    'type': 'function',
    'function': {
        'name': 'submit_goal',
        'description': 'Submit one business goal to the task already selected by the operator',
        'parameters': {
            'type': 'object', 'properties': {'payload': {'type': 'object'}},
            'required': ['payload'], 'additionalProperties': False,
        },
    },
}


@dataclass
class RequestAgentConfig:
    model: str
    model_timeout_s: float = 60
    ready_timeout_s: float = 30
    result_timeout_s: float = 60
    generation_parameters: dict = field(default_factory=dict)

    def __post_init__(self):
        # Reuse the existing generation-parameter allowlist, never allow the
        # caller to replace messages/tools or inject provider credentials here.
        from agent_loop import AgentLoopConfig
        AgentLoopConfig(generation_parameters=self.generation_parameters)
        import math
        if any(not math.isfinite(v) or v <= 0 for v in
               (self.model_timeout_s, self.ready_timeout_s, self.result_timeout_s)):
            raise ValueError('request timeouts must be positive and finite')


@dataclass
class RequestRun:
    session_id: str
    request_id: str
    status: str = 'NOT_SUBMITTED'
    flow_ref: dict | None = None
    result: dict | None = None
    episode: dict | None = None
    messages: list = field(default_factory=list)
    diagnostics: list = field(default_factory=list)

    def to_record(self):
        # Deliberately NOT transcript.v2: completion is not a training label.
        return copy.deepcopy(dict(
            schema_version='r2r.goal-run.v1', session_id=self.session_id,
            request_id=self.request_id, status=self.status, flow_ref=self.flow_ref,
            result=self.result, episode=self.episode, messages=self.messages,
            diagnostics=self.diagnostics, learning={'eligibility': 'diagnostic_only'},
            auto_reward=None))


class RequestAgentLoop:
    def __init__(self, config: RequestAgentConfig, task: TaskHandle, model_client,
                 *, goal_instructions: str, expected_flow_ref: dict | None = None):
        if not goal_instructions.strip():
            raise ValueError('describe the business payload expected by the selected task')
        self.config = copy.deepcopy(config)
        self.task = task
        self.model_client = model_client
        self.goal_instructions = goal_instructions
        self.expected_flow_ref = copy.deepcopy(expected_flow_ref)

    def _record(self, request_id):
        # Validate before any model/network work; the caller can persist this ID
        # before calling run and query it even if its own process is interrupted.
        self.task.goal(None, request_id=request_id)
        return RequestRun(self.task.session_id, request_id)

    async def _bind(self, run):
        report = await self.task.client.session_report(self.task.session_id, False)
        summary = report['summary']
        if summary.get('session_id') != run.session_id:
            raise ValueError('session identity mismatch')
        run.flow_ref = copy.deepcopy(summary.get('flow_ref'))
        if self.expected_flow_ref is not None and run.flow_ref != self.expected_flow_ref:
            raise ValueError('selected Flow revision differs from the running task')

    async def _generate(self, messages):
        create = self.model_client.chat.completions.create
        kwargs = dict(model=self.config.model, messages=copy.deepcopy(messages),
                      tools=[copy.deepcopy(GOAL_TOOL)], **self.config.generation_parameters)
        if inspect.iscoroutinefunction(create):
            return await create(**kwargs)
        response = await asyncio.to_thread(create, **kwargs)
        return await response if inspect.isawaitable(response) else response

    async def run(self, nl_goal: str, *, request_id: str) -> RequestRun:
        """One model decision and at most one submit. Caller owns the stable ID.

        Do not rerun this method to recover an ambiguous result; use observe().
        Business format and authorization remain the application's responsibility.
        """
        run = self._record(request_id)
        try:
            await self._bind(run)
            await self.task.wait_ready(timeout_s=self.config.ready_timeout_s)
        except Exception as exc:
            run.diagnostics.append({'stage': 'readiness', 'detail': str(exc)})
            return run
        run.messages = [
            {'role': 'system', 'content': (
                'Translate the user request into one submit_goal payload for the task already selected. '
                'Do not generate a plan, channels, IDs, retries or recovery instructions. '
                'Call submit_goal exactly once; if required information is missing, do not call it.\n'
                + self.goal_instructions)},
            {'role': 'user', 'content': nl_goal},
        ]
        try:
            response = await asyncio.wait_for(self._generate(run.messages), self.config.model_timeout_s)
            message = response.choices[0].message
            run.messages.append(_assistant_message_to_dict(message))
            calls = getattr(message, 'tool_calls', None) or []
            if len(calls) != 1 or calls[0].function.name != 'submit_goal':
                raise ValueError('exactly one submit_goal call required; no goal submitted')
            args = strict_json(calls[0].function.arguments.encode('utf-8'))
            if not isinstance(args, dict) or set(args) != {'payload'} or not isinstance(args['payload'], dict):
                raise ValueError('submit_goal requires one payload object')
            request = self.task.goal(args['payload'], request_id=request_id)
        except Exception as exc:
            run.diagnostics.append({'stage': 'model', 'detail': str(exc)})
            return run
        try:
            await request.submit()
        except GoalRejected as exc:
            run.status = 'REJECTED'
            run.result = exc.response
        except GoalSubmissionUnknown as exc:
            run.status = 'UNKNOWN'
            run.diagnostics.append({'stage': 'admission', 'detail': str(exc)})
        else:
            await self._observe(run)
        run.messages.append(_tool_result_message(calls[0].id, {
            'session_id': run.session_id, 'request_id': request_id,
            'status': run.status, 'result': run.result,
        }))
        return run

    async def observe(self, *, request_id: str) -> RequestRun:
        """Query a known request after reconnect/timeout. Never invokes the model or submit."""
        run = self._record(request_id)
        run.status = 'UNKNOWN'
        try:
            await self._bind(run)
        except Exception as exc:
            run.diagnostics.append({'stage': 'identity', 'detail': str(exc)})
            return run
        await self._observe(run)
        return run

    async def _observe(self, run):
        run.status = 'UNKNOWN'
        try:
            # GoalRequest.wait observes only this ID; session stays RUNNING.
            result = await self.task.goal(None, request_id=run.request_id).wait(
                timeout_s=self.config.result_timeout_s)
            if (result.get('request_id') != run.request_id or result.get('session_id') != run.session_id
                    or result.get('scope') != 'request'):
                raise ValueError('request result identity mismatch')
            run.status = result['status']
            run.result = result
        except Exception as exc:
            run.diagnostics.append({'stage': 'observation', 'detail': str(exc)})
        try:
            report = await self.task.client.business_report(run.session_id, 'r2r_task_service')
            if report['summary'].get('session_id') != run.session_id or report['summary'].get('flow_ref') != run.flow_ref:
                raise ValueError('business report identity/Flow mismatch')
            episodes = [ep for ep in from_session_report(report)
                        if ep['identity']['session_id'] == run.session_id
                        and ep['identity']['request_id'] == run.request_id
                        and ep['identity']['coordinator_step_id'] == 'r2r_task_service']
            if len(episodes) == 1:
                run.episode = episodes[0]
            else:
                run.diagnostics.append({'stage': 'audit', 'detail': 'request episode unavailable or ambiguous'})
        except Exception as exc:
            # A missing audit snapshot is not a failed physical action, and a
            # partial audit must not turn an unknown execution into success.
            run.diagnostics.append({'stage': 'audit', 'detail': str(exc)})
