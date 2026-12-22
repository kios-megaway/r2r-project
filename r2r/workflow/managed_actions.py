"""Explicit single-action control boundary. Device backends attest physical quiescence."""
import asyncio
from dataclasses import dataclass
from functools import partial

from .adapters import CallContext, CapabilityFailed, OutcomeUnknown
from .contracts import (assignable, bounded, check_schema, clone, object_fields,
                        validate_value, ValidationError)
from .managed_store import DeviceAuthority, TERMINAL

RECEIPT_VERSION = 'r2r.action.receipt.v1'


def receipt(invocation_id, status, *, output=None, stopped=False):
    return {'schema_version': RECEIPT_VERSION, 'invocation_id': invocation_id,
            'status': status, 'output': output, 'stopped': stopped}


@dataclass(frozen=True)
class ManagedTarget:
    backend: object
    input_schema: dict
    output_schema: dict
    devices: tuple = ()
    resources: tuple = ()
    version: str = '1'


class ActionContext:
    def __init__(self, call, authority, grants, leases, facts):
        self.call, self.authority = call, authority
        self._grants, self._leases, self._facts = clone(grants), leases, clone(facts)

    @property
    def invocation_id(self):
        return self.call.invocation_id

    @property
    def grants(self):
        return clone(self._grants)

    @property
    def resource_facts(self):
        return clone(self._facts)

    def resource(self, alias):
        return self._leases[alias].value

    def verify_authority(self):
        self.authority.verify(self.invocation_id, self.grants, self.call.devices)


class ActionController:
    """Lives outside WorkflowRuntime. A remote driver must enforce equivalent fencing.

    A terminal receipt with stopped=True is a backend assertion that the physical
    action is quiescent, NOT a coroutine cancellation or lease-expiration inference.
    """
    def __init__(self, store, targets, *, resources=None, stop_timeout_s=.1):
        if type(stop_timeout_s) not in (int, float) or not 0 < stop_timeout_s <= 5:
            raise ValueError('stop_timeout_s must be 0 < value <= 5')
        self.store = store
        self.targets = {name: ManagedTarget(t.backend, clone(t.input_schema), clone(t.output_schema),
                                            tuple(t.devices), tuple(t.resources), t.version) for name, t in targets.items()}
        self.resources = resources
        self.stop_timeout_s = stop_timeout_s
        self._jobs, self._contexts, self._leases, self._stop_acks = {}, {}, {}, {}
        self._closed = False
        for target in self.targets.values():
            if not isinstance(target.version, str) or not 1 <= len(target.version) <= 128:
                raise ValueError('managed target version must be a nonempty string')
            check_schema(target.input_schema, 'managed_target.input_schema')
            check_schema(target.output_schema, 'managed_target.output_schema')
            for method in ('execute', 'query', 'cancel'):
                if not asyncio.iscoroutinefunction(getattr(target.backend, method, None)):
                    raise ValueError('managed backend must implement async execute/query/cancel')
        self.authority = DeviceAuthority(store)

    def validate(self, binding, contract):
        object_fields(binding['config'], {'target', 'version'}, set(), 'managed_action.config')
        target_id = binding['config']['target']
        if not isinstance(target_id, str) or target_id not in self.targets:
            raise ValidationError('managed_action.target', 'target is not registered')
        target = self.targets[target_id]
        if binding['config']['version'] != target.version:
            raise ValidationError('managed_action.version', 'registered target version does not match')
        if set(binding.get('devices', [])) != set(target.devices):
            raise ValidationError('managed_action.devices', 'binding must declare the target device set exactly')
        if set(binding.get('resources', {})) != set(target.resources):
            raise ValidationError('managed_action.resources', 'binding must declare the target resource aliases exactly')
        assignable(contract['input_schema'], target.input_schema, 'managed_action.input')
        assignable(target.output_schema, contract['output_schema'], 'managed_action.output')
        if target.resources:
            if self.resources is None:
                raise ValidationError('managed_action.resources', 'resource catalog is required')
            self.resources.validate(binding['resources'])

    def _checked_receipt(self, value, action):
        value = bounded(value, 'action.receipt')
        object_fields(value, {'schema_version', 'invocation_id', 'status', 'stopped', 'output'}, set(), 'action.receipt')
        if (value['schema_version'] != RECEIPT_VERSION or value['invocation_id'] != action['invocation_id']
                or value['status'] not in TERMINAL | {'RUNNING', 'UNKNOWN'} or type(value['stopped']) is not bool):
            raise ValueError('invalid or uncorrelated action receipt')
        if value['stopped'] != (value['status'] in TERMINAL):
            raise ValueError('terminal receipt requires physical stopped confirmation')
        if value['status'] == 'COMPLETED':
            validate_value(value['output'], action['request']['output_schema'], 'action.output')
        return value

    async def submit(self, context, target_id, inputs, *, version=None):
        if self._closed:
            raise CapabilityFailed('action controller is closed')
        target = self.targets[target_id]
        if version is not None and version != target.version:
            raise CapabilityFailed('managed target version is not registered')
        if set(context.devices) != set(target.devices) or set(context.resource_pins) != set(target.resources):
            raise CapabilityFailed('action claims do not match the registered target')
        validate_value(inputs, target.input_schema, 'action.input')
        request = {'context': context.to_dict(), 'target': target_id, 'target_version': target.version, 'inputs': bounded(inputs, 'action.input'),
                   'output_schema': clone(target.output_schema)}
        created = self.authority.begin(context.invocation_id, request)
        if created:
            task = asyncio.create_task(self._work(context, target, inputs))
            self._jobs[context.invocation_id] = task
            def completed(done):
                self._jobs.pop(context.invocation_id, None)
                self._stop_acks.pop(context.invocation_id, None)
                if not done.cancelled():
                    done.exception()
            task.add_done_callback(completed)
        return self.authority.action(context.invocation_id)

    def _fact(self, action_id, kind, payload):
        action = self.authority.action(action_id)
        ctx = action['request']['context']
        self.store.event(ctx['run_id'], kind, ctx['node_path'],
                         {'invocation_id': action_id, **payload})

    def _finish(self, action_id, result):
        action = self.authority.action(action_id)
        result = self._checked_receipt(result, action)
        if action['stopped']:
            if action['receipt'] != result:
                self._fact(action_id, 'ACTION_LATE_RECEIPT', {'receipt': result})
            return action
        updated = self.authority.settle(action_id, result)
        if updated['stopped']:
            for lease in self._leases.pop(action_id, {}).values():
                try:
                    lease.close()
                except Exception:
                    self._fact(action_id, 'RESOURCE_RELEASE_FAILED', {})
            self._contexts.pop(action_id, None)
        return updated

    async def _work(self, call, target, inputs):
        action_id = call.invocation_id
        dispatched = False
        try:
            leases, facts = {}, {}
            if call.resource_pins:
                # Controller owns preparation even if a workflow stops observing it.
                leases, facts = await asyncio.get_running_loop().run_in_executor(
                    None, partial(self.resources.acquire, call.resource_pins))
            self._leases[action_id] = leases
            self._fact(action_id, 'RESOURCES_PINNED', {'resources': facts})
            if self.authority.action(action_id)['cancel_requested']:
                self._finish(action_id, receipt(action_id, 'CANCELLED', stopped=True))
                return
            grants = self.authority.acquire(action_id, call.devices)
            context = ActionContext(call, self.authority, grants, leases, facts)
            self._contexts[action_id] = context
            self.authority.update(action_id, 'RUNNING')
            self._fact(action_id, 'ACTION_DISPATCHED', {'grants': grants})
            context.verify_authority()  # The device backend must recheck at each command entrance.
            dispatched = True
            result = await target.backend.execute(context, clone(inputs))
            self._finish(action_id, result)
        except asyncio.CancelledError:
            if action_id not in self._stop_acks:
                self.authority.update(action_id, 'UNKNOWN')
            raise
        except Exception:
            if not dispatched:
                self._finish(action_id, receipt(action_id, 'FAILED', stopped=True))
            else:
                self.authority.update(action_id, 'UNKNOWN')
                self._fact(action_id, 'ACTION_OUTCOME_UNKNOWN', {})

    async def wait(self, action_id):
        task = self._jobs.get(action_id)
        if task is not None:
            await asyncio.shield(task)
        return self.authority.action(action_id)

    async def _bounded(self, coroutine):
        task = asyncio.create_task(coroutine)
        try:
            done, _ = await asyncio.wait({task}, timeout=self.stop_timeout_s)
            if not done or task.cancelled():
                raise OutcomeUnknown('backend query/cancel response is unknown')
            return task.result()
        finally:
            if not task.done():
                task.cancel()
                def consume(done):
                    if not done.cancelled():
                        done.exception()
                task.add_done_callback(consume)

    async def _accept_stop(self, action_id, result):
        action = self.authority.action(action_id)
        checked = self._checked_receipt(result, action)
        if not checked['stopped']:
            return action
        if action['state'] == 'PREPARING' and action_id in self._jobs:
            return action
        self._stop_acks[action_id] = checked
        job = self._jobs.get(action_id)
        if job is not None and not job.done():
            job.cancel()
            done, _ = await asyncio.wait({job}, timeout=self.stop_timeout_s)
            if not done:
                self.authority.update(action_id, 'UNKNOWN')
                raise OutcomeUnknown('device stopped but backend coroutine has not exited')
        self._stop_acks.pop(action_id, None)
        return self._finish(action_id, checked)

    async def query(self, action_id):
        action = self.authority.action(action_id)
        if action is None or action['stopped']:
            return action
        target = self.targets.get(action['request']['target'])
        if target is None or target.version != action['request'].get('target_version'):
            return action
        try:
            result = await self._bounded(target.backend.query(action_id))
            return await self._accept_stop(action_id, result)
        except Exception:
            return self.authority.action(action_id)

    async def cancel(self, action_id):
        action = self.authority.action(action_id)
        if action is None or action['stopped']:
            return action
        self.authority.request_cancel(action_id)
        job = self._jobs.get(action_id)
        if action['state'] == 'PREPARING' and job is not None:
            done, _ = await asyncio.wait({job}, timeout=self.stop_timeout_s)
            return self.authority.action(action_id)
        target = self.targets.get(action['request']['target'])
        if target is None or target.version != action['request'].get('target_version'):
            return action
        try:
            result = await self._bounded(target.backend.cancel(action_id))
            return await self._accept_stop(action_id, result)
        except Exception:
            return self.authority.action(action_id)

    async def close(self):
        self._closed = True
        # Explicit controller shutdown asks each backend to stop. It never unlocks by elapsed time.
        outstanding = [r[0] for r in self.store.db.execute(
            'SELECT invocation_id FROM workflow_actions WHERE stopped=0')]
        for action_id in outstanding:
            await self.cancel(action_id)
        return {'unresolved': [r[0] for r in self.store.db.execute(
            'SELECT invocation_id FROM workflow_actions WHERE stopped=0')]}


class ManagedActionAdapter:
    """A single controller action; no private Operation topics or implicit task rewrites."""
    def __init__(self, controller):
        self.controller = controller

    def check_store(self, store):
        if self.controller.store is not store:
            raise ValueError('local action controller and workflow must share the same authority store')

    def validate_binding(self, config, contract):
        object_fields(config, {'target', 'version'}, set(), 'managed_action.config')

    def validate_execution(self, binding, contract):
        self.controller.validate(binding, contract)

    async def invoke(self, context, config, inputs):
        await self.controller.submit(context, config['target'], inputs, version=config['version'])
        result = await self.controller.wait(context.invocation_id)
        if result['stopped'] and result['state'] == 'COMPLETED':
            return result['receipt']['output']
        if result['stopped'] and result['state'] in ('FAILED', 'CANCELLED'):
            raise CapabilityFailed('managed action ended: ' + result['state'])
        raise OutcomeUnknown('managed action outcome requires reconciliation')

    async def cancel_confirmed(self, context, config):
        action = await self.controller.cancel(context.invocation_id)
        # Cancellation before submit ran is also confirmed to have no effects.
        return action is None or action['stopped']

    async def reconcile(self, context, config):
        action = await self.controller.query(context.invocation_id)
        if action is None:
            # This controller durably records adtask before any device/resource work.
            return {'state': 'CANCELLED', 'stopped': True,
                    'receipt': receipt(context.invocation_id, 'CANCELLED', stopped=True)}
        return action
