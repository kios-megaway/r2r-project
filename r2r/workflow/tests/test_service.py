"""Real managed Worker processes: service API, authority, resources and crash recovery."""
import asyncio
import copy
import json
import os
from pathlib import Path
import signal
import subprocess
import sqlite3
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from workflow import receipt
from workflow.local_rpc import request
from workflow.service import WorkflowService

TARGET = 'R2R.VLA.ManagedMock__acme'
EXAMPLE = ROOT / 'examples/reception_workflow'


class ServiceTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='r2rw-')
        self.root = Path(self.tmp.name)
        self.config = self.root / 'deployment.json'
        self.audit = self.root / 'audit.jsonl'
        self.external = self.root / 'device.json'
        self.doc = json.loads((EXAMPLE / 'service/deployment.json').read_text())
        self.doc['state_dir'] = str(self.root / 's')
        for entry in self.doc['workflows'].values():
            for key in ('workflow', 'capabilities', 'bindings'):
                entry[key] = str((EXAMPLE / 'service' / entry[key]).resolve())
        self.doc['resources'] = [str((EXAMPLE / 'service' / p).resolve()) for p in self.doc['resources']]
        source = (EXAMPLE / 'service/primitive.py').read_text()
        source = source.replace('import asyncio', 'import asyncio\nimport json\nimport os\nfrom pathlib import Path')
        source = source.replace("        self.results = {}", "        self.results = {}\n        self.audit = options['audit_file']\n        self.external = options['external_file']")
        source = source.replace("        # Replace this await", "        with open(self.audit, 'a') as audit:\n            audit.write(json.dumps({'id': context.invocation_id, 'pid': os.getpid(), 'robot_object': id(robot), 'facts': context.resource_facts, 'policy': policy['skill']}) + '\\n')\n        # Replace this await")
        source = source.replace("        return self.results.get(invocation_id, receipt(invocation_id, 'UNKNOWN'))", "        if Path(self.external).exists():\n            return json.loads(Path(self.external).read_text())\n        return self.results.get(invocation_id, receipt(invocation_id, 'UNKNOWN'))")
        (self.root / 'primitive.py').write_text(source)
        entry = self.doc['targets'][TARGET]
        entry['factory']['module'] = 'primitive.py'
        entry['options'].update(delay_s=.1, audit_file=str(self.audit), external_file=str(self.external))
        self.service = None
        self.processes = []

    async def open(self):
        self.config.write_text(json.dumps(self.doc))
        self.service = await WorkflowService(self.config).open()
        self.processes.extend(w.process for w in self.service.workers.values() if w.process)
        return self.service

    async def asyncTearDown(self):
        if self.service and not self.service.closing:
            await self.service.close()
        for process in self.processes:
            if process.returncode is None:
                process.kill()  # Test-only mock cleanup; never a production stop acknowledgement.
            await process.wait()
        self.tmp.cleanup()

    async def start(self, key='visit'):
        result = await self.service.dispatch('start', {'workflow': 'reception', 'input': {}, 'request_key': key})
        return result['id']

    async def started(self):
        for _ in range(300):
            if self.audit.exists() and self.audit.read_text().strip():
                return json.loads(self.audit.read_text().splitlines()[0])
            await asyncio.sleep(.01)
        self.fail('managed primitive did not start')

    async def test_process_crash_reattaches_worker_without_replaying_action(self):
        self.doc['targets'][TARGET]['options'].update(delay_s=10, cancel_stops=False)
        self.config.write_text(json.dumps(self.doc))
        with open(self.root / 'service.log', 'w') as log:
            process = subprocess.Popen([sys.executable, '-m', 'workflow.service', '--config', str(self.config)],
                                       cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log)
            try:
                ready = json.loads(await asyncio.wait_for(asyncio.to_thread(process.stdout.readline), 5))
                self.assertTrue(ready['success'], ready)
                message = {'schema_version': 'r2r.workflow.rpc.v1', 'method': 'start',
                           'params': {'workflow': 'reception', 'input': {}, 'request_key': 'crash'}}
                process.stdin.write((json.dumps(message) + '\n').encode())
                process.stdin.flush()
                admitted = json.loads(await asyncio.wait_for(asyncio.to_thread(process.stdout.readline), 5))
                self.assertTrue(admitted['success'], admitted)
                rid = admitted['data']['id']
                audit = await self.started()
                process.kill()
                await asyncio.to_thread(process.wait)
                await self.open()
                self.assertEqual(self.service.store.get(rid)['state'], 'NEEDS_ATTENTION')
                self.assertEqual(len(await self.service.dispatch('devices', {})), 1)
                self.external.write_text(json.dumps(receipt(audit['id'], 'CANCELLED', stopped=True)))
                result = await self.service.dispatch('reconcile', {'run_id': rid})
                self.assertEqual(result['state'], 'FAILED')
                self.assertEqual(len(self.audit.read_text().splitlines()), 1)
            finally:
                if process.poll() is None:
                    process.kill()
                await asyncio.to_thread(process.wait)
                process.stdin.close()
                process.stdout.close()

    async def test_duplicate_worker_submission_and_lost_observer_never_reexecute(self):
        self.doc['targets'][TARGET]['options']['delay_s'] = .3
        await self.open()
        rid = await self.start()
        audit = await self.started()
        path = self.service.deployment.worker_socket(TARGET)
        # Reuse the exact durable request and drop a duplicate observer mid-action.
        db = sqlite3.connect(str(path) + '.sqlite')
        value = json.loads(db.execute('SELECT request FROM calls WHERE id=?', (audit['id'],)).fetchone()[0])
        db.close()
        observer = asyncio.create_task(request(path, 'execute', value, timeout=None))
        await asyncio.sleep(.02)
        observer.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await observer
        conflict = copy.deepcopy(value)
        conflict['inputs']['command'] = 'different-command'
        with self.assertRaisesRegex(RuntimeError, 'conflict'):
            await request(path, 'execute', conflict)
        result = await self.service.runtime.wait(rid)
        self.assertEqual(result['state'], 'COMPLETED')
        self.assertEqual(len(self.audit.read_text().splitlines()), 2)  # Door and coffee, once each.
        old = await request(path, 'execute', value)
        self.assertEqual(old['status'], 'COMPLETED')
        self.assertEqual(len(self.audit.read_text().splitlines()), 2)

    async def test_registered_workflow_switches_resources_and_reuses_cache(self):
        await self.open()
        definitions = await self.service.dispatch('definitions', {})
        self.assertEqual(definitions[0]['id'], 'reception')
        rid = await self.start()
        result = await self.service.runtime.wait(rid)
        self.assertEqual(result['state'], 'COMPLETED', result['error'])
        self.assertEqual(result['output']['coffee']['policy'], 'make_coffee')
        self.assertEqual(result['output']['door']['policy'], 'press_door')
        audit = [json.loads(s) for s in self.audit.read_text().splitlines()]
        self.assertEqual(len(audit), 2)
        self.assertNotEqual(audit[0]['pid'], os.getpid())
        self.assertEqual(audit[0]['robot_object'], audit[1]['robot_object'])
        self.assertEqual(audit[0]['facts']['robot'], audit[1]['facts']['robot'])
        self.assertEqual(await self.service.dispatch('devices', {}), [])
        self.assertEqual(await self.start(), rid)
        self.assertEqual(len(await self.service.dispatch('calls', {'run_id': rid})), 2)

    async def test_visitor_departure_event_stops_current_action_and_skips_coffee(self):
        self.doc['targets'][TARGET]['options']['delay_s'] = 10
        await self.open()
        started = await self.service.dispatch('start', {'workflow': 'reception_events',
                         'input': {'visitor': 'visitor_001'}, 'request_key': 'event_visit'})
        await self.started()
        delivered = await self.service.dispatch('publish', {'event': 'visitor_left',
                        'correlation': 'visitor_001', 'event_id': 'left1', 'payload': {}})
        self.assertFalse(delivered['duplicate'])
        result = await self.service.runtime.wait(started['id'])
        self.assertEqual(result['state'], 'COMPLETED', result['error'])
        self.assertEqual(result['output'], {'visitor': 'visitor_001', 'status': 'visitor_left'})
        self.assertEqual(len(self.audit.read_text().splitlines()), 1)
        self.assertEqual(await self.service.dispatch('devices', {}), [])

    async def test_visitor_departure_with_unknown_stop_does_not_enter_recovery(self):
        self.doc['targets'][TARGET]['options'].update(delay_s=10, cancel_stops=False)
        await self.open()
        started = await self.service.dispatch('start', {'workflow': 'reception_events',
                         'input': {'visitor': 'visitor_001'}, 'request_key': 'unknown_event'})
        await self.started()
        await self.service.dispatch('publish', {'event': 'visitor_left', 'correlation': 'visitor_001',
                                               'event_id': 'left1', 'payload': {}})
        result = await self.service.runtime.wait(started['id'])
        self.assertEqual(result['state'], 'NEEDS_ATTENTION')
        self.assertIsNone(result['output'])
        self.assertEqual(len(await self.service.dispatch('devices', {})), 1)
        self.assertEqual(len(self.audit.read_text().splitlines()), 1)

    async def test_targeted_cancel_does_not_cancel_another_run(self):
        self.doc['targets'][TARGET]['options']['delay_s'] = 10
        await self.open()
        rid = await self.start('one')
        await self.started()
        other = await self.start('two')
        second = await self.service.runtime.wait(other)
        self.assertEqual(second['state'], 'FAILED')  # The same arm is occupied.
        result = await self.service.dispatch('cancel', {'run_id': rid})
        self.assertEqual(result['state'], 'CANCELLED', result)
        self.assertEqual(self.service.store.get(other)['state'], 'FAILED')
        self.assertEqual(await self.service.dispatch('devices', {}), [])
        self.assertEqual(len(self.audit.read_text().splitlines()), 1)

    async def test_cancel_unknown_keeps_claim_until_original_action_is_queried(self):
        self.doc['targets'][TARGET]['options'].update(delay_s=10, cancel_stops=False)
        await self.open()
        rid = await self.start()
        audit = await self.started()
        result = await self.service.dispatch('cancel', {'run_id': rid})
        self.assertEqual(result['state'], 'NEEDS_ATTENTION')
        self.assertEqual(len(await self.service.dispatch('devices', {})), 1)
        self.external.write_text(json.dumps(receipt(audit['id'], 'CANCELLED', stopped=True)))
        result = await self.service.dispatch('reconcile', {'run_id': rid, 'cancel': True})
        self.assertEqual(result['state'], 'CANCELLED')
        self.assertEqual(await self.service.dispatch('devices', {}), [])
        self.assertEqual(len(self.audit.read_text().splitlines()), 1)

    async def test_worker_crash_never_reexecutes_and_can_query_independent_driver(self):
        self.doc['targets'][TARGET]['options'].update(delay_s=10, cancel_stops=False)
        await self.open()
        rid = await self.start()
        audit = await self.started()
        proxy = self.service.workers[TARGET]
        proxy.process.kill()
        await proxy.process.wait()
        result = await self.service.runtime.wait(rid)
        self.assertEqual(result['state'], 'NEEDS_ATTENTION')
        self.assertEqual(len(await self.service.dispatch('devices', {})), 1)
        still_unknown = await self.service.dispatch('reconcile', {'run_id': rid})
        self.processes.append(proxy.process)
        self.assertEqual(still_unknown['state'], 'NEEDS_ATTENTION')
        self.external.write_text(json.dumps(receipt(audit['id'], 'CANCELLED', stopped=True)))
        result = await self.service.dispatch('reconcile', {'run_id': rid})
        self.assertEqual(result['state'], 'FAILED')
        self.assertEqual(len(self.audit.read_text().splitlines()), 1)
        self.assertEqual(await self.service.dispatch('devices', {}), [])

    async def test_coordinator_reopen_preserves_claims_and_rejects_old_grants(self):
        self.doc['targets'][TARGET]['options'].update(delay_s=10, cancel_stops=False)
        await self.open()
        rid = await self.start()
        audit = await self.started()
        old = self.service.controller.authority.held()
        old_pid = (await request(self.service.deployment.worker_socket(TARGET), 'ping'))['pid']
        await self.service.close()
        await self.open()
        self.assertEqual((await request(self.service.deployment.worker_socket(TARGET), 'ping'))['pid'], old_pid)
        self.assertEqual(len(await self.service.dispatch('devices', {})), 1)
        with self.assertRaisesRegex(RuntimeError, 'stale|not authorized'):
            await request(self.service.deployment.authority_socket, 'verify', {'invocation_id': audit['id'],
                          'grants': old, 'devices': ['reception_robot/arm']})
        self.assertEqual(await self.start(), rid)
        self.external.write_text(json.dumps(receipt(audit['id'], 'CANCELLED', stopped=True)))
        self.assertEqual((await self.service.dispatch('reconcile', {'run_id': rid}))['state'], 'FAILED')
        self.assertEqual(await self.service.dispatch('devices', {}), [])

    async def test_bad_receipt_cannot_release_device(self):
        self.doc['targets'][TARGET]['options'].update(delay_s=10, cancel_stops=False)
        await self.open()
        rid = await self.start()
        await self.started()
        await self.service.dispatch('cancel', {'run_id': rid})
        self.external.write_text(json.dumps(receipt('wrong-id', 'CANCELLED', stopped=True)))
        result = await self.service.dispatch('reconcile', {'run_id': rid})
        self.assertEqual(result['state'], 'NEEDS_ATTENTION')
        self.assertEqual(len(await self.service.dispatch('devices', {})), 1)

    async def test_rpc_rejects_oversized_response_without_stopping_service(self):
        from workflow.local_rpc import MAX_FRAME, reply_bytes
        value = json.loads(reply_bytes({'success': True, 'data': 'x' * MAX_FRAME}))
        self.assertFalse(value['success'])
        await self.open()
        socket_path = self.service.deployment.authority_socket
        with self.assertRaisesRegex(RuntimeError, 'unknown fields'):
            await request(socket_path, 'definitions', {'unexpected': True})
        self.assertTrue(await request(socket_path, 'definitions'))

    async def test_unregistered_workflow_and_worker_code_import_are_rejected(self):
        await self.open()
        with self.assertRaises(KeyError):
            await self.service.dispatch('start', {'workflow': '/tmp/anything.py', 'input': {}, 'request_key': 'bad'})
        with self.assertRaises(ValueError):
            await self.service.dispatch('import', {'module': 'anything'})
        with self.assertRaisesRegex(ValueError, 'unknown'):
            await self.service.dispatch('shutdown_worker', {})

    async def test_worker_identity_mismatch_prevents_reuse(self):
        self.doc['targets'][TARGET]['options'].update(delay_s=10, cancel_stops=False)
        await self.open()
        await self.start()
        await self.started()
        await self.service.close()
        self.doc['targets'][TARGET]['options']['delay_s'] = 11
        self.config.write_text(json.dumps(self.doc))
        candidate = WorkflowService(self.config)
        with self.assertRaisesRegex(RuntimeError, 'differs'):
            await candidate.open()

    async def test_relative_modules_load_as_isolated_primitive_package(self):
        source = (self.root / 'primitive.py').read_text()
        source = 'from .helper import POLICY\n' + source
        source = source.replace("'policy': policy['skill']", "'policy': POLICY")
        (self.root / 'primitive.py').write_text(source)
        (self.root / 'helper.py').write_text("POLICY = 'package_helper'\n")
        await self.open()
        result = await self.service.runtime.wait(await self.start())
        self.assertEqual(result['state'], 'COMPLETED', result['error'])
        self.assertEqual(result['output']['door']['policy'], 'package_helper')

    async def test_custom_loader_only_loads_in_worker(self):
        import hashlib
        marker = self.root / 'loads.jsonl'
        setup = self.root / 'loaders.py'
        setup.write_text(r"""import json, os
from r2r.resources import ResourceLoader
class Loader(ResourceLoader):
    version = 'tracked1'
    def load(self, resource, context):
        with open(%r, 'a') as out:
            out.write(json.dumps({'pid': os.getpid(), 'id': resource.spec.id}) + '\n')
        return json.loads(resource.path.read_text())
def register(manager):
    manager.register_loader('tracked', Loader())
""" % str(marker))
        descriptor = self.root / 'custom.json'
        data = {'skill': 'custom_policy'}
        payload = self.root / 'policy.json'
        payload.write_text(json.dumps(data))
        fingerprint = hashlib.sha256(payload.read_bytes()).hexdigest()
        descriptor.write_text(json.dumps({'schema_version': 'r2r.resource.v1', 'id': 'custom',
            'kind': 'policy', 'version': '1', 'uri': payload.as_uri(), 'loader': 'tracked', 'sha256': fingerprint}))
        self.doc['resources'].append(str(descriptor))
        self.doc['resource_setup'] = {'module': 'loaders.py', 'factory': 'register'}
        import yaml
        binding = yaml.safe_load((EXAMPLE / 'managed/bindings.yaml').read_text())
        for capability in binding['capabilities'].values():
            capability['resources']['policy'] = {'resource': 'custom', 'version': '1', 'fingerprint': fingerprint}
        bindings = self.root / 'bindings.json'
        bindings.write_text(json.dumps(binding))
        self.doc['workflows']['reception']['bindings'] = str(bindings)
        await self.open()
        self.assertFalse(marker.exists())
        result = await self.service.runtime.wait(await self.start())
        self.assertEqual(result['state'], 'COMPLETED', result['error'])
        records = [json.loads(line) for line in marker.read_text().splitlines()]
        self.assertEqual(len(records), 1)
        self.assertNotEqual(records[0]['pid'], os.getpid())
        self.assertEqual(result['output']['door']['policy'], 'custom_policy')
        self.assertEqual(result['output']['coffee']['policy'], 'custom_policy')

    async def test_resource_drift_fails_before_dispatch(self):
        # Change an explicitly pinned fingerprint, keeping the declared resource intact.
        import yaml
        binding = yaml.safe_load((EXAMPLE / 'managed/bindings.yaml').read_text())
        binding['capabilities']['open_door']['resources']['policy']['fingerprint'] = '0' * 64
        path = self.root / 'bindings.json'
        path.write_text(json.dumps(binding))
        self.doc['workflows']['reception']['bindings'] = str(path)
        await self.open()
        result = await self.service.runtime.wait(await self.start())
        self.assertEqual(result['state'], 'FAILED')
        self.assertFalse(self.audit.exists())
        self.assertEqual(await self.service.dispatch('devices', {}), [])

    async def test_exclusive_store_lock_does_not_unlink_running_authority(self):
        await self.open()
        path = self.service.deployment.authority_socket
        with self.assertRaises(BlockingIOError):
            WorkflowService(self.config)
        self.assertTrue(path.exists())
        self.assertEqual((await request(path, 'definitions'))[0]['id'], 'reception')


if __name__ == '__main__':
    unittest.main()
