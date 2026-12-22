"""Explicit, injected capability adapters; workflow files never import Python code."""
import asyncio
from dataclasses import dataclass
import inspect

from .contracts import ValidationError, assignable, check_template, object_fields, resolve


class CapabilityFailed(RuntimeError):
    """Adapter confirmed a terminal failure. No automatic retry follows."""


class OutcomeUnknown(RuntimeError):
    """Submission or physical outcome cannot be confirmed."""


@dataclass(frozen=True)
class CallContext:
    run_id: str
    revision: str
    node_path: str
    invocation_id: str
    timeout_s: float
    devices: tuple = ()
    resources_json: str = '{}'

    @property
    def resource_pins(self):
        import json
        return json.loads(self.resources_json)

    def to_dict(self):
        return {'run_id': self.run_id, 'revision': self.revision, 'node_path': self.node_path,
                'invocation_id': self.invocation_id, 'timeout_s': self.timeout_s,
                'devices': list(self.devices), 'resources': self.resource_pins}

    @classmethod
    def from_dict(cls, value):
        from .contracts import canonical
        return cls(value['run_id'], value['revision'], value['node_path'], value['invocation_id'],
                   value['timeout_s'], tuple(value.get('devices', [])), canonical(value.get('resources', {})))


class FunctionAdapter:
    """Application registers async functions explicitly. Config pins an exact handler ID."""
    def __init__(self, handlers):
        self.handlers = dict(handlers)

    def validate_binding(self, config, contract):
        object_fields(config, {'handler'}, {'resources', 'options'}, 'function.config')
        if not isinstance(config['handler'], str) or config['handler'] not in self.handlers:
            raise ValidationError('function.config.handler', 'handler is not registered')
        if not inspect.iscoroutinefunction(self.handlers[config['handler']]):
            raise ValidationError('function.config.handler', 'async function required')
        if 'resources' in config and not isinstance(config['resources'], dict):
            raise ValidationError('function.config.resources', 'resource mapping required')
        if 'options' in config and not isinstance(config['options'], dict):
            raise ValidationError('function.config.options', 'options mapping required')

    async def invoke(self, context, config, inputs):
        return await self.handlers[config['handler']](inputs, context, config)


class OperationTaskAdapter:
    """Call an attached resident task via the public TaskHandle protocol.

    Each binding represents the COMPLETE existing task pipeline, not an arbitrary
    action inside it. First version exports confirmed completion only; it never
    invents typed dialogue output from operation status or private topics.
    """
    OUTPUT_SCHEMA = {'type': 'object', 'properties': {'status': {'type': 'string', 'enum': ['COMPLETED']}},
                     'required': ['status'], 'additionalProperties': False}

    def __init__(self, tasks):
        self.tasks = dict(tasks)
        self._busy = set()

    def validate_binding(self, config, contract):
        object_fields(config, {'session'}, set(), 'operation_task.config')
        if not isinstance(config['session'], str) or config['session'] not in self.tasks:
            raise ValidationError('operation_task.config.session', 'attach an existing TaskHandle first')
        assignable(self.OUTPUT_SCHEMA, contract['output_schema'], 'operation_task.output_schema')

    async def invoke(self, context, config, inputs):
        task = self.tasks[config['session']]
        # The existing task protocol has one active goal per session.
        session = task.session_id
        if session in self._busy:
            raise CapabilityFailed('SESSION_BUSY')
        self._busy.add(session)
        try:
            try:
                await task.wait_ready(timeout_s=context.timeout_s)
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                raise CapabilityFailed('SESSION_NOT_READY') from exc
            request = task.goal(inputs, request_id=context.invocation_id)
            # Any lost submit response is ambiguous, even if query later succeeds.
            await request.submit()
            result = await request.wait(timeout_s=context.timeout_s)
            status = result.get('status')
            if status == 'COMPLETED':
                return {'status': 'COMPLETED'}
            if status == 'FAILED':
                raise CapabilityFailed('OPERATION_FAILED')
            raise OutcomeUnknown('OPERATION_' + str(status))
        finally:
            self._busy.remove(session)


class MockAdapter:
    """Explicit deterministic simulation; no hardware/resource loader is invoked."""
    cancellation_safe = True

    def validate_binding(self, config, contract):
        object_fields(config, {'output'}, {'delay_s', 'failure', 'resources'}, 'mock.config')
        check_template(config['output'], contract['output_schema'],
                       {'input': contract['input_schema'], 'steps': {}}, 'mock.config.output')
        delay = config.get('delay_s', 0)
        if type(delay) not in (int, float) or not 0 <= delay <= 60:
            raise ValidationError('mock.config.delay_s', 'expected 0..60')
        if config.get('failure') not in (None, 'failed', 'unknown'):
            raise ValidationError('mock.config.failure', 'expected failed or unknown')
        if 'resources' in config and not isinstance(config['resources'], dict):
            raise ValidationError('mock.config.resources', 'resource mapping required')

    async def invoke(self, context, config, inputs):
        await asyncio.sleep(config.get('delay_s', 0))
        if config.get('failure') == 'failed':
            raise CapabilityFailed('MOCK_FAILURE')
        if config.get('failure') == 'unknown':
            raise OutcomeUnknown('MOCK_UNKNOWN')
        return resolve(config['output'], inputs, {})
