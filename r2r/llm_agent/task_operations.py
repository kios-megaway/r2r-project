"""Versioned, deterministic author-task lowering; no runtime or IPC side effects.

Mirrors collab/task_goal.cpp. Shared golden fixtures keep SDK and daemon aligned.
"""
import copy
import re

CONTRACT = 'r2r.task-operations.v1'
SERVICE = 'R2R.Core.TaskService'


def expand_operations(original):
    def require(ok, message):
        if not ok:
            raise ValueError(message)

    def valid_id(value):
        return isinstance(value, str) and re.fullmatch(r'[A-Za-z0-9_-]{1,128}', value)

    if not isinstance(original, dict) or 'operations' not in original:
        return copy.deepcopy(original)
    plan = copy.deepcopy(original)
    steps = plan.get('steps')
    require(isinstance(steps, list) and len(steps) <= 128, 'operations requires at most 128 steps')
    require('roles' not in plan and plan.get('reinject', False) is False, 'operations does not support roles/reinject')
    config = plan['operations']
    require(isinstance(config, dict) and isinstance(config.get('steps'), list)
            and 1 <= len(config['steps']) <= 32, 'operations.steps requires 1..32 operations')
    require(set(config) <= {'steps', 'ready_timeout_ms', 'operation_timeout_ms'}, 'unknown operations option')
    for key in ('ready_timeout_ms', 'operation_timeout_ms'):
        if key in config:
            require(type(config[key]) is int and 1 <= config[key] <= 300000, 'operation timeout must be 1..300000 ms')
    index = {}
    for step in steps:
        require(isinstance(step, dict) and valid_id(step.get('step_id')), 'explicit safe step_id required')
        sid = step['step_id']
        require(sid != 'r2r_task_service' and sid not in index, 'duplicate/reserved step_id')
        require(not any(k in step for k in ('foreach', 'loop', 'race', 'role', 'retry', 're_auction')),
                'unsupported operations control structure')
        require(step.get('action') not in ('R2R.Core.OperationPipeline', SERVICE), 'cannot mix automatic and explicit coordinators')
        index[sid] = step
    members, sequence = set(), []
    for item in config['steps']:
        item = {'step_id': item} if isinstance(item, str) else item
        require(isinstance(item, dict) and 'step_id' in item and set(item) <= {'step_id', 'milestone'}, 'invalid operations step')
        for key in ('step_id', 'milestone'):
            if key not in item:
                continue
            sid = item[key]
            require(valid_id(sid), 'invalid operation service reference')
            require(sid in index and sid not in members, 'missing or shared operation service')
            members.add(sid)
            step = index[sid]
            require(not any(k in step for k in ('milestone', 'waits', 'signals', 'depends_on')), 'sequence belongs in operations.steps')
            require(step.get('background', True) is True, 'operation service cannot be finite')
            params = step.setdefault('params', {})
            require(isinstance(params, dict) and 'channel' not in params, 'automatic operations owns channel')
            params['channel'] = 'task_goal'
            step['background'] = True
        sequence.append(item)
    require(all(s.get('background') is True for s in steps), 'non-operation steps must be background producers')
    steps.append(dict(step_id='r2r_task_service', action=SERVICE, background=True, params=dict(
        channel='task_goal', steps=sequence, record_business=True,
        ready_timeout_ms=config.get('ready_timeout_ms', 30000),
        operation_timeout_ms=config.get('operation_timeout_ms', 30000))))
    del plan['operations']
    return plan
