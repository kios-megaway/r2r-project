"""Device fencing, typed action receipts, resource pins and non-replaying recovery."""
import asyncio
import copy
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / 'r2r_core/python_runtime'))
from workflow import (ActionController, CallContext, DeviceBusy, ManagedActionAdapter, ManagedTarget,
                      ResourceCatalog, RunStore, ValidationError, WorkflowRuntime, compile_workflow, receipt)
from workflow.tests.test_workflow import fixture, schema, STRING
from workflow.tests.test_controls import branch, scoped, ref
from r2r.resources import ResourceManager, ResourceSpec

TARGET = 'R2R.Mock.Move__acme'


class PhysicalMock:
    """The mock device attests its stopped state independently of observer cancellation."""
    def __init__(self, *, wait=False, cancel_stops=True):
        self.wait = wait
        self.cancel_stops = cancel_stops
        self.started = asyncio.Event()
        self.release = asyncio.Event()
        self.results = {}
        self.executes = []
        self.contexts = []
        self.cancel_ids = []
        self.query_ids = []

    async def execute(self, context, inputs):
        context.verify_authority()
        self.contexts.append(context)
        self.executes.append(context.invocation_id)
        self.started.set()
        if self.wait:
            await self.release.wait()
        value = receipt(context.invocation_id, 'COMPLETED', output=inputs, stopped=True)
        self.results[context.invocation_id] = value
        return value

    async def cancel(self, invocation_id):
        self.cancel_ids.append(invocation_id)
        if not self.cancel_stops:
            return receipt(invocation_id, 'UNKNOWN')
        value = receipt(invocation_id, 'CANCELLED', stopped=True)
        self.results[invocation_id] = value
        return value

    async def query(self, invocation_id):
        self.query_ids.append(invocation_id)
        return self.results.get(invocation_id, receipt(invocation_id, 'RUNNING'))


def managed_fixture():
    w, c, b = fixture()
    b['capabilities']['echo'] = {'adapter': 'managed_action', 'config': {'target': TARGET, 'version': '1'},
                                'devices': ['robot/arm']}
    return w, c, b


class ManagedTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.store = RunStore(self.root / 'runs.sqlite')
        self.backend = PhysicalMock()
        self.controller = ActionController(self.store, {
            TARGET: ManagedTarget(self.backend, schema(value=STRING), schema(value=STRING), ('robot/arm',))})
        self.runtime = WorkflowRuntime(self.store, {'managed_action': ManagedActionAdapter(self.controller)})
        self.managers = []

    async def asyncTearDown(self):
        self.backend.cancel_stops = True
        self.backend.release.set()
        await self.runtime.close()
        await self.controller.close()
        jobs = list(self.controller._jobs.values())
        if jobs:
            await asyncio.gather(*jobs, return_exceptions=True)
        self.store.close()
        for manager in self.managers:
            manager.close()
        self.tmp.cleanup()

    async def start(self, docs=None, *, key='test'):
        rid = self.runtime.start(compile_workflow(*(docs or managed_fixture())), {'value': 'goal'}, request_key=key)
        return rid

    def catalog(self):
        payload = b'{"policy":"door-v1"}'
        path = self.root / 'weights.json'
        path.write_bytes(payload)
        spec = ResourceSpec({'schema_version': 'r2r.resource.v1', 'id': 'door-policy', 'kind': 'policy',
                             'version': '1', 'uri': path.as_uri(), 'loader': 'json'})
        manager = ResourceManager(self.root, max_entries=2)
        self.managers.append(manager)
        self.controller.resources = ResourceCatalog(manager, [spec])
        self.controller.targets[TARGET] = ManagedTarget(self.backend, schema(value=STRING), schema(value=STRING),
                                                       ('robot/arm',), ('policy',))
        pin = {'resource': spec.id, 'version': spec.version, 'fingerprint': hashlib.sha256(payload).hexdigest()}
        return manager, path, pin

    async def test_complete_action_records_identity_and_releases_devices(self):
        rid = await self.start()
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'COMPLETED', result)
        self.assertEqual(result['output'], {'value': 'goal'})
        calls = self.store.calls(rid)
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0]['state'], 'COMPLETED')
        self.assertEqual(self.backend.executes, [calls[0]['invocation_id']])
        self.assertEqual(self.controller.authority.held(), [])
        events = self.store.events(rid)
        self.assertTrue(any(e['kind'] == 'ACTION_DISPATCHED' and e['payload']['grants'] for e in events))
        # Explicit same-ID subtask returns the saved fact, never executes again.
        request = calls[0]['request']
        await self.controller.submit(CallContext.from_dict(request['context']), TARGET, request['inputs'])
        self.assertEqual(len(self.backend.executes), 1)

    async def test_binding_must_match_registered_devices(self):
        w, c, b = managed_fixture()
        b['capabilities']['echo']['devices'] = []
        with self.assertRaisesRegex(ValidationError, 'device set'):
            self.runtime.start(compile_workflow(w, c, b), {'value': 'v'}, request_key='bad')
        self.assertEqual(self.store.list(), [])

    async def test_target_version_mismatch_fails_before_admission(self):
        w, c, b = managed_fixture()
        b['capabilities']['echo']['config']['version'] = '2'
        with self.assertRaisesRegex(ValidationError, 'version'):
            self.runtime.start(compile_workflow(w, c, b), {'value': 'goal'}, request_key='wrong_version')
        self.assertEqual(self.store.list(), [])
        self.assertFalse(self.backend.executes)

    async def test_parallel_device_conflict_rejected_through_subflow(self):
        w, c, b = managed_fixture()
        subflow = copy.deepcopy(w)
        subflow['id'] = 'child'
        w['steps'] = [dict(id='both', type='parallel', mode='all', branches=[
            branch('one', fixture()[0]['steps']),
            branch('two', [dict(id='nested', type='subflow', workflow='child', inputs=ref('input'))])])]
        w['outputs'] = ref('input')
        with self.assertRaisesRegex(ValidationError, 'share devices'):
            compile_workflow(w, c, b, [subflow])

    async def test_dynamic_contention_rejects_second_run_before_device_entry(self):
        self.backend.wait = True
        first = await self.start(key='first')
        await self.backend.started.wait()
        second = await self.start(key='second')
        second_result = await self.runtime.wait(second)
        self.assertEqual(second_result['state'], 'FAILED', second_result)
        self.assertEqual(len(self.backend.executes), 1)
        self.assertEqual(len(self.controller.authority.held()), 1)
        self.backend.release.set()
        self.assertEqual((await self.runtime.wait(first))['state'], 'COMPLETED')
        self.assertEqual(self.controller.authority.held(), [])

    async def test_targeted_cancel_waits_for_stopped_receipt(self):
        self.backend.wait = True
        rid = await self.start()
        await self.backend.started.wait()
        result = await self.runtime.cancel(rid)
        self.assertEqual(result['state'], 'CANCELLED', result)
        self.assertEqual(self.controller.authority.held(), [])
        self.assertEqual(self.backend.cancel_ids, self.backend.executes)
        self.assertEqual(self.store.calls(rid)[0]['state'], 'CANCELLED')
        self.assertFalse(any(e['kind'] == 'NODE_COMPLETED' for e in self.store.events(rid)))

    async def test_unconfirmed_cancel_retains_device_and_resource_pins(self):
        manager, path, pin = self.catalog()
        self.backend.wait, self.backend.cancel_stops = True, False
        w, c, b = managed_fixture()
        b['capabilities']['echo']['resources'] = {'policy': pin}
        rid = await self.start((w, c, b))
        await self.backend.started.wait()
        result = await self.runtime.cancel(rid)
        self.assertEqual(result['state'], 'NEEDS_ATTENTION', result)
        self.assertEqual(len(self.controller.authority.held()), 1)
        self.assertEqual(self.backend.contexts[0].resource('policy'), {'policy': 'door-v1'})
        self.assertTrue(any(e['refs'] == 1 for e in manager.snapshot()['entries']))
        # Query does not submit/advance a workflow. A later terminal fact allows explicit closure.
        self.backend.release.set()
        await self.controller.wait(self.backend.executes[0])
        reconciled = await self.runtime.reconcile(rid)
        self.assertEqual(reconciled['state'], 'FAILED')
        self.assertEqual(reconciled['error']['code'], 'RECONCILED_STOPPED')
        self.assertEqual(self.controller.authority.held(), [])
        self.assertEqual(len(self.backend.executes), 1)

    async def test_managed_timeout_can_enter_handler_only_after_confirmed_stop(self):
        self.backend.wait = True
        w, c, b = managed_fixture()
        w['steps'] = [scoped(w['steps'], on_timeout={'steps': [], 'outputs': {'value': 'timed_out'}})]
        w['steps'][0]['timeout_s'] = .02
        w['outputs'] = ref('steps.guard')
        rid = await self.start((w, c, b))
        result = await self.runtime.wait(rid)
        self.assertEqual(result['output'], {'value': 'timed_out'}, result)
        self.assertTrue(self.backend.cancel_ids)
        self.assertEqual(self.controller.authority.held(), [])

    async def test_resource_fingerprint_drift_prevents_device_action(self):
        manager, path, pin = self.catalog()
        path.write_text('{"policy":"different"}')
        w, c, b = managed_fixture()
        b['capabilities']['echo']['resources'] = {'policy': pin}
        rid = await self.start((w, c, b))
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'FAILED', result)
        self.assertEqual(self.backend.executes, [])
        self.assertEqual(self.controller.authority.held(), [])
        self.assertTrue(all(e['refs'] == 0 for e in manager.snapshot()['entries']))

    async def test_resource_facts_are_persisted_before_action(self):
        manager, path, pin = self.catalog()
        w, c, b = managed_fixture()
        b['capabilities']['echo']['resources'] = {'policy': pin}
        rid = await self.start((w, c, b))
        self.assertEqual((await self.runtime.wait(rid))['state'], 'COMPLETED')
        events = self.store.events(rid)
        pinned = next(e for e in events if e['kind'] == 'RESOURCES_PINNED')
        dispatch = next(e for e in events if e['kind'] == 'ACTION_DISPATCHED')
        self.assertLess(pinned['seq'], dispatch['seq'])
        self.assertEqual(pinned['payload']['resources']['policy']['fingerprint'], pin['fingerprint'])
        self.assertTrue(all(e['refs'] == 0 for e in manager.snapshot()['entries']))

    async def test_expired_or_foreign_device_grant_is_rejected(self):
        self.backend.wait = True
        rid = await self.start()
        await self.backend.started.wait()
        context = self.backend.contexts[0]
        context.verify_authority()
        wrong = context.grants
        wrong[0]['fence'] += 1
        with self.assertRaisesRegex(RuntimeError, 'stale'):
            self.controller.authority.verify(context.invocation_id, wrong, context.call.devices)
        self.backend.release.set()
        await self.runtime.wait(rid)
        with self.assertRaisesRegex(RuntimeError, 'stale'):
            context.verify_authority()

    async def test_unknown_legacy_action_is_not_replayed_by_reconcile(self):
        # A FunctionAdapter has no external query proof and must remain unresolved.
        from workflow import FunctionAdapter
        async def unknown(inputs, context, config):
            raise OSError('lost')
        self.runtime.adapters['function'] = FunctionAdapter({'legacy': unknown})
        w, c, b = fixture()
        b['capabilities']['echo'] = {'adapter': 'function', 'config': {'handler': 'legacy'}}
        rid = await self.start((w, c, b))
        await self.runtime.wait(rid)
        self.assertEqual((await self.runtime.reconcile(rid))['state'], 'NEEDS_ATTENTION')

    async def test_wrong_receipt_identity_cannot_unlock_device(self):
        self.backend.wait = True
        rid = await self.start()
        await self.backend.started.wait()
        action_id = self.backend.executes[0]
        async def wrong(invocation_id):
            return receipt('some_other_call', 'CANCELLED', stopped=True)
        self.backend.cancel = wrong
        result = await self.runtime.cancel(rid)
        self.assertEqual(result['state'], 'NEEDS_ATTENTION')
        self.assertEqual(len(self.controller.authority.held()), 1)
        self.backend.release.set()
        await self.controller.wait(action_id)

    async def test_cancel_one_run_leaves_other_device_running(self):
        self.backend.wait = True
        other = PhysicalMock(wait=True)
        other_id = 'R2R.Mock.Other__acme'
        self.controller.targets[other_id] = ManagedTarget(other, schema(value=STRING), schema(value=STRING), ('robot/base',))
        first = await self.start(key='arm')
        w, c, b = managed_fixture()
        b['capabilities']['echo']['config']['target'] = other_id
        b['capabilities']['echo']['devices'] = ['robot/base']
        second = await self.start((w, c, b), key='base')
        try:
            await self.backend.started.wait()
            await other.started.wait()
            self.assertEqual((await self.runtime.cancel(first))['state'], 'CANCELLED')
            self.assertEqual(self.store.get(second)['state'], 'RUNNING')
            self.assertFalse(other.cancel_ids)
        finally:
            other.release.set()
            await self.runtime.wait(second)

    async def test_confirmed_cancel_preserves_late_physical_completion_fact(self):
        self.backend.wait = True
        async def late_execute(context, inputs):
            self.backend.started.set()
            try:
                await asyncio.sleep(10)
            except asyncio.CancelledError:
                return receipt(context.invocation_id, 'COMPLETED', output=inputs, stopped=True)
        self.backend.execute = late_execute
        rid = await self.start()
        await self.backend.started.wait()
        result = await self.runtime.cancel(rid)
        self.assertEqual(result['state'], 'CANCELLED')
        action_id = self.store.calls(rid)[0]['invocation_id']
        self.assertEqual(self.controller.authority.action(action_id)['state'], 'COMPLETED')
        self.assertEqual(self.controller.authority.held(), [])
        self.assertFalse(any(e['kind'] == 'NODE_COMPLETED' for e in self.store.events(rid)))

    async def test_cancel_before_first_loop_turn_never_submits(self):
        rid = await self.start()
        self.assertEqual((await self.runtime.cancel(rid))['state'], 'CANCELLED')
        self.assertFalse(self.backend.executes)
        self.assertEqual(self.controller.authority.held(), [])

    async def test_cancel_during_resource_prepare_never_enters_device(self):
        import threading
        from r2r.resources import ResourceLoader
        loaded, release = threading.Event(), threading.Event()
        class SlowLoader(ResourceLoader):
            def load(self, resource, context):
                loaded.set()
                if not release.wait(2):
                    raise RuntimeError('fixture timeout')
                return {'policy': 'slow'}
            def unload(self, value): pass
        manager, path, pin = self.catalog()
        spec = ResourceSpec({'schema_version': 'r2r.resource.v1', 'id': 'door-policy', 'kind': 'policy',
                             'version': '1', 'uri': path.as_uri(), 'loader': 'slow'})
        manager.register_loader('slow', SlowLoader())
        self.controller.resources = ResourceCatalog(manager, [spec])
        w, c, b = managed_fixture()
        b['capabilities']['echo']['resources'] = {'policy': pin}
        rid = await self.start((w, c, b))
        try:
            for _ in range(100):
                if loaded.is_set(): break
                await asyncio.sleep(.001)
            self.assertTrue(loaded.is_set())
            result = await self.runtime.cancel(rid)
            self.assertEqual(result['state'], 'NEEDS_ATTENTION')
            self.assertFalse(self.backend.executes)
            self.assertEqual(self.controller.authority.held(), [])
        finally:
            release.set()
            for job in list(self.controller._jobs.values()):
                await job
        result = await self.runtime.reconcile(rid, cancel=True)
        self.assertEqual(result['state'], 'CANCELLED')
        self.assertTrue(all(e['refs'] == 0 for e in manager.snapshot()['entries']))
        self.assertFalse(self.backend.executes)

    async def test_pinned_descriptor_options_are_verified(self):
        manager, path, pin = self.catalog()
        pin['spec_digest'] = '0' * 64
        w, c, b = managed_fixture()
        b['capabilities']['echo']['resources'] = {'policy': pin}
        rid = await self.start((w, c, b))
        self.assertEqual((await self.runtime.wait(rid))['state'], 'FAILED')
        self.assertFalse(self.backend.executes)

    async def test_managed_demo_switches_policies_and_reuses_shared_config(self):
        from examples.reception_workflow.managed.demo import run
        # Example uses its own authority store, independent of this test's fixture.
        for mode, expected in [('normal','COMPLETED'), ('confirmed-cancel','CANCELLED'),
                               ('unconfirmed-cancel','NEEDS_ATTENTION'), ('reconcile','NEEDS_ATTENTION')]:
            result = await run(self.root / (mode + '.sqlite'), mode)
            self.assertEqual(result['state'], expected, result)
            if mode == 'normal':
                self.assertEqual(result['output']['door']['policy'], 'press_door')
                self.assertEqual(result['output']['coffee']['policy'], 'make_coffee')
                first, second = result['resource_facts']
                self.assertEqual(first['resources']['robot']['cache_key'], second['resources']['robot']['cache_key'])
                self.assertNotEqual(first['resources']['policy']['cache_key'], second['resources']['policy']['cache_key'])
            if mode in ('unconfirmed-cancel', 'reconcile'):
                self.assertEqual(len(result['held_devices']), 1)
            else:
                self.assertEqual(result['held_devices'], [])
            if mode == 'reconcile':
                self.assertEqual(result['reconciled_state'], 'FAILED')
                self.assertEqual(result['held_after_reconcile'], [])

    async def test_unsubmitted_durable_intent_can_be_closed_without_executing(self):
        compiled = compile_workflow(*managed_fixture())
        rid, _ = self.store.create(compiled, {'value': 'goal'}, 'not_submitted')
        context = CallContext(rid, compiled.revision, 'test/first', 'wf_not_submitted', 60, ('robot/arm',))
        self.store.begin_call(context, 'managed_action', {'target': TARGET, 'version': '1'}, {'value': 'goal'}, 'echo')
        self.store.running(rid)
        self.store.terminal(rid, 'NEEDS_ATTENTION')
        result = await self.runtime.reconcile(rid)
        self.assertEqual(result['state'], 'FAILED')
        self.assertEqual(result['error']['code'], 'RECONCILED_STOPPED')
        self.assertFalse(self.backend.executes)
        self.assertEqual(self.controller.authority.held(), [])

    async def test_stop_proof_does_not_release_while_backend_coroutine_still_runs(self):
        started, release = asyncio.Event(), asyncio.Event()
        async def stubborn(context, inputs):
            started.set()
            while not release.is_set():
                try:
                    await release.wait()
                except asyncio.CancelledError:
                    continue
            return receipt(context.invocation_id, 'COMPLETED', output=inputs, stopped=True)
        self.backend.execute = stubborn
        rid = await self.start()
        try:
            await started.wait()
            result = await self.runtime.cancel(rid)
            self.assertEqual(result['state'], 'NEEDS_ATTENTION')
            self.assertEqual(len(self.controller.authority.held()), 1)
        finally:
            release.set()
            await self.controller.wait(self.store.calls(rid)[0]['invocation_id'])
        self.assertEqual((await self.runtime.reconcile(rid))['state'], 'FAILED')
        self.assertEqual(self.controller.authority.held(), [])

    async def test_lost_stop_reply_needs_query_proof_before_unlock(self):
        self.backend.wait = True
        async def lost(invocation_id):
            self.backend.results[invocation_id] = receipt(invocation_id, 'CANCELLED', stopped=True)
            raise OSError('stop reply lost')
        self.backend.cancel = lost
        rid = await self.start()
        await self.backend.started.wait()
        self.assertEqual((await self.runtime.cancel(rid))['state'], 'NEEDS_ATTENTION')
        self.assertEqual(len(self.controller.authority.held()), 1)
        result = await self.runtime.reconcile(rid, cancel=True)
        self.assertEqual(result['state'], 'CANCELLED')
        self.assertEqual(self.controller.authority.held(), [])
        self.assertEqual(len(self.backend.executes), 1)

    async def test_read_only_cli_exposes_calls_and_device_claims(self):
        self.backend.wait = True
        rid = await self.start()
        await self.backend.started.wait()
        for command in [('calls', rid), ('devices',)]:
            process = await asyncio.create_subprocess_exec(sys.executable, '-m', 'workflow', *command,
                '--store', str(self.store.path), cwd=ROOT, stdout=asyncio.subprocess.PIPE)
            stdout, _ = await process.communicate()
            self.assertEqual(process.returncode, 0)
            self.assertEqual(len(json.loads(stdout)), 1)
        self.assertEqual(self.store.get(rid)['state'], 'RUNNING')
        self.assertFalse(self.backend.cancel_ids)
        self.backend.release.set()
        await self.runtime.wait(rid)

    async def test_cancelled_backend_stop_rpc_is_not_a_stopped_confirmation(self):
        self.backend.wait = True
        async def broken_stop(invocation_id):
            raise asyncio.CancelledError()
        self.backend.cancel = broken_stop
        rid = await self.start()
        await self.backend.started.wait()
        result = await self.runtime.cancel(rid)
        self.assertEqual(result['state'], 'NEEDS_ATTENTION')
        self.assertEqual(self.store.calls(rid)[0]['state'], 'UNKNOWN')
        self.assertEqual(len(self.controller.authority.held()), 1)
        self.backend.release.set()
        await self.controller.wait(self.backend.executes[0])


class RestartTests(unittest.IsolatedAsyncioTestCase):
    async def test_real_process_crash_keeps_claims_and_queries_without_reexecution(self):
        code = r"""
import asyncio, json, os, sys
from pathlib import Path
from workflow import *
from workflow.tests.test_managed import managed_fixture, TARGET
from workflow.tests.test_workflow import schema, STRING
class ExternalDevice:
    async def execute(self, context, inputs):
        context.verify_authority()
        Path(sys.argv[2]).write_text(json.dumps({'executes':1, 'id':context.invocation_id,
                                                'old_grants':context.grants}))
        os._exit(0)
    async def query(self, invocation_id): return receipt(invocation_id, 'RUNNING')
    async def cancel(self, invocation_id): return receipt(invocation_id, 'UNKNOWN')
async def main():
    store=RunStore(sys.argv[1])
    target=ManagedTarget(ExternalDevice(),schema(value=STRING),schema(value=STRING),('robot/arm',))
    controller=ActionController(store,{TARGET:target})
    runtime=WorkflowRuntime(store,{'managed_action':ManagedActionAdapter(controller)})
    rid=runtime.start(compile_workflow(*managed_fixture()),{'value':'goal'},request_key='crash')
    await runtime.wait(rid)
asyncio.run(main())
"""
        with tempfile.TemporaryDirectory() as tmp:
            path, external = Path(tmp) / 'runs.sqlite', Path(tmp) / 'device.json'
            process = await asyncio.create_subprocess_exec(sys.executable, '-c', code, str(path), str(external), cwd=ROOT)
            self.assertEqual(await process.wait(), 0)
            fact = json.loads(external.read_text())
            class QueryOnly:
                async def execute(self, context, inputs):
                    raise AssertionError('recovery must not resubmit')
                async def query(self, invocation_id):
                    return receipt(invocation_id, 'COMPLETED', output={'value': 'goal'}, stopped=True)
                async def cancel(self, invocation_id):
                    return receipt(invocation_id, 'UNKNOWN')
            with RunStore(path) as store:
                controller = ActionController(store, {TARGET: ManagedTarget(QueryOnly(), schema(value=STRING),
                                                                            schema(value=STRING), ('robot/arm',))})
                runtime = WorkflowRuntime(store, {'managed_action': ManagedActionAdapter(controller)})
                try:
                    rid = store.list()[0]['id']
                    self.assertEqual(store.get(rid)['state'], 'NEEDS_ATTENTION')
                    self.assertEqual(len(controller.authority.held()), 1)
                    with self.assertRaisesRegex(RuntimeError, 'stale'):
                        controller.authority.verify(fact['id'], fact['old_grants'], ('robot/arm',))
                    with self.assertRaises(DeviceBusy):
                        controller.authority.acquire('new_operation', ['robot/arm'])
                    old_target = controller.targets[TARGET]
                    controller.targets[TARGET] = ManagedTarget(QueryOnly(), schema(value=STRING), schema(value=STRING),
                                                               ('robot/arm',), version='2')
                    self.assertEqual((await runtime.reconcile(rid))['state'], 'NEEDS_ATTENTION')
                    self.assertEqual(len(controller.authority.held()), 1)
                    controller.targets[TARGET] = old_target
                    result = await runtime.reconcile(rid)
                    self.assertEqual(result['state'], 'FAILED')
                    self.assertEqual(result['error']['code'], 'RECONCILED_STOPPED')
                    self.assertEqual(controller.authority.held(), [])
                    self.assertEqual(store.calls(rid)[0]['state'], 'COMPLETED')
                    self.assertEqual(json.loads(external.read_text())['executes'], 1)
                    self.assertEqual(runtime.start(compile_workflow(*managed_fixture()), {'value':'goal'},
                                                   request_key='crash'), rid)
                finally:
                    await runtime.close()
                    await controller.close()


if __name__ == '__main__':
    unittest.main()
