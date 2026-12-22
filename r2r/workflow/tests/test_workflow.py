"""Protocol boundaries, execution paths, durable identity and uncertain outcomes."""
import asyncio
import copy
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from workflow import (CapabilityFailed, CompiledWorkflow, FunctionAdapter, MockAdapter,
                      OperationTaskAdapter, RunStore, ValidationError, WorkflowRuntime, compile_workflow)
from workflow.__main__ import load, main

EXAMPLE = ROOT / 'examples/reception_workflow'
EMPTY = {'type': 'object', 'properties': {}, 'required': [], 'additionalProperties': False}
STRING = {'type': 'string'}


def schema(**fields):
    return {'type': 'object', 'properties': fields, 'required': list(fields), 'additionalProperties': False}


def fixture():
    workflow = dict(schema_version='r2r.workflow.v1', id='test', input_schema=schema(value=STRING),
                    output_schema=schema(value=STRING),
                    steps=[dict(id='first', type='call', capability='echo',
                                inputs={'value': {'$ref': 'input.value'}})],
                    outputs={'$ref': 'steps.first'})
    caps = dict(schema_version='r2r.capabilities.v1', capabilities={
        'echo': dict(input_schema=schema(value=STRING), output_schema=schema(value=STRING))})
    bindings = dict(schema_version='r2r.workflow.bindings.v1', capabilities={
        'echo': dict(adapter='mock', config={'output': {'$ref': 'input'}})})
    return workflow, caps, bindings


def reception():
    return compile_workflow(load(EXAMPLE / 'reception.yaml'), load(EXAMPLE / 'capabilities.yaml'),
                            load(EXAMPLE / 'mock-bindings.yaml'),
                            [load(EXAMPLE / 'coffee-service.yaml'), load(EXAMPLE / 'beverage-service.yaml')])


class ContractTests(unittest.TestCase):
    def test_revision_includes_deployment_and_is_immutable(self):
        w, c, b = fixture()
        compiled = compile_workflow(w, c, b)
        w['id'] = 'changed'
        detached = compiled.document
        detached['entry'] = 'mutated'
        self.assertEqual(compiled.document['entry'], 'test')
        w, c, b = fixture()
        b['capabilities']['echo']['config']['delay_s'] = 1
        self.assertNotEqual(compiled.revision, compile_workflow(w, c, b).revision)
        self.assertEqual(compiled.revision, compile_workflow(*fixture()).revision)

    def test_unknown_version_node_field_and_missing_binding(self):
        for mutate in [lambda w, c, b: w.update(schema_version='r2r.flow.v1'),
                       lambda w, c, b: w['steps'][0].update(type='eval'),
                       lambda w, c, b: w['steps'][0].update(retry=3),
                       lambda w, c, b: b['capabilities'].clear()]:
            w, c, b = fixture()
            mutate(w, c, b)
            with self.assertRaises(ValidationError):
                compile_workflow(w, c, b)

    def test_invalid_reference_type_forward_and_optional(self):
        for ref in ('steps.future.value', 'input.missing', 'steps.first.value'):
            w, c, b = fixture()
            w['steps'][0]['inputs']['value']['$ref'] = ref
            with self.assertRaises(ValidationError):
                compile_workflow(w, c, b)
        w, c, b = fixture()
        w['input_schema']['required'] = []
        with self.assertRaisesRegex(ValidationError, 'optional'):
            compile_workflow(w, c, b)
        w, c, b = fixture()
        w['input_schema']['properties']['value'] = {'type': 'integer'}
        with self.assertRaisesRegex(ValidationError, 'incompatible'):
            compile_workflow(w, c, b)

    def test_recursive_subflow_rejected(self):
        w, c, b = fixture()
        w['steps'] = [dict(id='self', type='subflow', workflow='test', inputs={'$ref': 'input'})]
        w['outputs'] = {'$ref': 'steps.self'}
        with self.assertRaisesRegex(ValidationError, 'recursive'):
            compile_workflow(w, c, b)

    def test_duplicate_nodes_cases_and_branch_leakage(self):
        w, c, b = fixture()
        branch = copy.deepcopy(w['steps'])
        w['steps'] = [dict(id='choose', type='switch', value={'$ref': 'input.value'},
                           cases=[{'equals': 'a', 'steps': branch}], default=[])]
        with self.assertRaisesRegex(ValidationError, 'unavailable'):
            compile_workflow(w, c, b)
        w['outputs'] = {'$ref': 'input'}
        compile_workflow(w, c, b)
        w['steps'][0]['default'] = copy.deepcopy(branch)
        with self.assertRaisesRegex(ValidationError, 'unique'):
            compile_workflow(w, c, b)
        w['steps'][0]['default'] = []
        w['steps'][0]['cases'].append({'equals': 'a', 'steps': []})
        with self.assertRaisesRegex(ValidationError, 'duplicate switch'):
            compile_workflow(w, c, b)

    def test_unsupported_schema_and_bool_integer(self):
        w, c, b = fixture()
        w['input_schema']['oneOf'] = []
        with self.assertRaisesRegex(ValidationError, 'unknown fields'):
            compile_workflow(w, c, b)
        w, c, b = fixture()
        w['steps'][0]['timeout_s'] = True
        with self.assertRaises(ValidationError):
            compile_workflow(w, c, b)

    def test_json_yaml_roundtrip_and_duplicate_keys(self):
        compiled = reception()
        doc = compiled.document
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'workflow.json'
            path.write_text(json.dumps(doc['workflows']['reception']))
            again = compile_workflow(load(path), doc['capabilities'], doc['bindings'],
                                     [w for k, w in doc['workflows'].items() if k != 'reception'])
            self.assertEqual(compiled.revision, again.revision)
            path.write_text('{"id":"a","id":"b"}')
            with self.assertRaisesRegex(ValueError, 'duplicate'):
                load(path)
            path = Path(tmp) / 'workflow.yaml'
            path.write_text('id: a\nid: b\n')
            with self.assertRaisesRegex(ValueError, 'unique'):
                load(path)


class RuntimeTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.path = Path(self.tmp.name) / 'runs.sqlite'
        self.store = RunStore(self.path)
        self.runtime = WorkflowRuntime(self.store, {'mock': MockAdapter()})

    async def asyncTearDown(self):
        await self.runtime.close()
        self.store.close()
        self.tmp.cleanup()

    async def execute(self, w=None, c=None, b=None, value='hello', key='request'):
        if w is None:
            w, c, b = fixture()
        compiled = compile_workflow(w, c, b)
        rid = self.runtime.start(compiled, {'value': value}, request_key=key)
        return await self.runtime.wait(rid)

    async def test_reference_output_and_persistent_identity(self):
        result = await self.execute()
        self.assertEqual(result['state'], 'COMPLETED')
        self.assertEqual(result['schema_version'], 'r2r.workflow.run.v1')
        self.assertEqual(result['output'], {'value': 'hello'})
        duplicate = await self.execute()
        self.assertEqual(result['id'], duplicate['id'])
        issued = [e for e in self.store.events(result['id']) if e['kind'] == 'CALL_ISSUED']
        self.assertEqual(len(issued), 1)
        self.assertEqual(issued[0]['schema_version'], 'r2r.workflow.event.v1')
        self.assertTrue(issued[0]['payload']['invocation_id'].startswith('wf_'))
        with self.assertRaisesRegex(ValueError, 'different'):
            await self.execute(value='other')
        # Detached queries cannot mutate journal contents.
        result['output']['value'] = 'changed'
        self.assertEqual(self.store.get(result['id'])['output']['value'], 'hello')

    async def test_all_reception_branches(self):
        for choice in ('coffee', 'beverage', 'none', 'unclear'):
            rid = self.runtime.start(reception(), {'visitor': 'v1', 'mock_drink': choice}, request_key=choice)
            result = await self.runtime.wait(rid)
            self.assertEqual(result['state'], 'COMPLETED', result)
            self.assertEqual(result['output']['drink'], choice)
            nodes = [e['node'] for e in self.store.events(rid) if e['kind'] == 'CALL_ISSUED']
            self.assertEqual(any(n.endswith('/brew') for n in nodes), choice == 'coffee')
            self.assertEqual(any(n.endswith('/fetch') for n in nodes), choice == 'beverage')
            self.assertEqual(any(n.endswith('/clarify_drink') for n in nodes), choice == 'unclear')
            self.assertTrue(nodes[-1].endswith('/return'))

    async def test_inspection_uses_same_engine(self):
        compiled = compile_workflow(load(EXAMPLE / 'inspection.yaml'), load(EXAMPLE / 'capabilities.yaml'),
                                    load(EXAMPLE / 'mock-bindings.yaml'))
        rid = self.runtime.start(compiled, {}, request_key='inspection')
        self.assertEqual((await self.runtime.wait(rid))['state'], 'COMPLETED')

    async def test_missing_adapter_and_forged_revision_fail_before_admission(self):
        w, c, b = fixture()
        b['capabilities']['echo']['adapter'] = 'unregistered'
        with self.assertRaises(ValidationError):
            self.runtime.start(compile_workflow(w, c, b), {'value': 'a'}, request_key='bad')
        good = compile_workflow(*fixture())
        with self.assertRaises(ValidationError):
            self.runtime.start(CompiledWorkflow(good.payload, 'forged'), {'value': 'a'}, request_key='bad')
        self.assertEqual(self.store.list(), [])

    async def test_bad_binding_or_inputs_fail_before_admission(self):
        w, c, b = fixture()
        b['capabilities']['echo']['config'] = {'output': {'value': 1}}
        with self.assertRaises(ValidationError):
            self.runtime.start(compile_workflow(w, c, b), {'value': 'a'}, request_key='bad')
        for inputs in ({}, {'value': 1}, {'value': 'a' * 65537}, {'value': float('nan')}):
            with self.assertRaises(ValidationError):
                self.runtime.start(compile_workflow(*fixture()), inputs, request_key='bad')
        self.assertEqual(self.store.list(), [])

    async def test_failures_never_advance_or_retry(self):
        for failure, expected in [('failed', 'FAILED'), ('unknown', 'NEEDS_ATTENTION')]:
            w, c, b = fixture()
            w['steps'].append(dict(id='second', type='call', capability='echo', inputs={'value': 'later'}))
            b['capabilities']['echo']['config']['failure'] = failure
            result = await self.execute(w, c, b, key=failure)
            self.assertEqual(result['state'], expected)
            events = self.store.events(result['id'])
            self.assertEqual(sum(e['kind'] == 'CALL_ISSUED' for e in events), 1)
            same = await self.execute(w, c, b, key=failure)
            self.assertEqual(same['id'], result['id'])

    async def test_timeout_marks_unknown(self):
        w, c, b = fixture()
        w['steps'][0]['timeout_s'] = .01
        b['capabilities']['echo']['config']['delay_s'] = .2
        self.assertEqual((await self.execute(w, c, b))['state'], 'NEEDS_ATTENTION')

    async def test_waiter_timeout_does_not_cancel_workflow(self):
        w, c, b = fixture()
        b['capabilities']['echo']['config']['delay_s'] = .1
        rid = self.runtime.start(compile_workflow(w, c, b), {'value': 'a'}, request_key='wait')
        with self.assertRaises(asyncio.TimeoutError):
            await asyncio.wait_for(self.runtime.wait(rid), .01)
        self.assertEqual((await self.runtime.wait(rid))['state'], 'COMPLETED')

    async def test_coordinator_close_does_not_claim_device_cancelled(self):
        w, c, b = fixture()
        b['capabilities']['echo']['config']['delay_s'] = 5
        rid = self.runtime.start(compile_workflow(w, c, b), {'value': 'a'}, request_key='stop')
        await asyncio.sleep(.01)
        await self.runtime.close()
        self.assertEqual(self.store.get(rid)['state'], 'NEEDS_ATTENTION')
        with self.assertRaisesRegex(RuntimeError, 'closed'):
            self.runtime.start(compile_workflow(w, c, b), {'value': 'a'}, request_key='again')

    async def test_invalid_external_output_stops_before_downstream(self):
        async def invalid(inputs, context, config):
            return {'value': 3}
        self.runtime.adapters['function'] = FunctionAdapter({'ACME.Dialogue.Speak_Author': invalid})
        w, c, b = fixture()
        b['capabilities']['echo'] = {'adapter': 'function', 'config': {'handler': 'ACME.Dialogue.Speak_Author'}}
        w['steps'].append(dict(id='second', type='call', capability='echo', inputs={'value': 'later'}))
        result = await self.execute(w, c, b)
        self.assertEqual(result['state'], 'FAILED')
        self.assertEqual(result['error']['code'], 'CONTRACT_VIOLATION')
        self.assertEqual(sum(e['kind'] == 'CALL_ISSUED' for e in self.store.events(result['id'])), 1)

    async def test_read_only_reader_does_not_recover_active_coordinator(self):
        w, c, b = fixture()
        b['capabilities']['echo']['config']['delay_s'] = .05
        rid = self.runtime.start(compile_workflow(w, c, b), {'value': 'a'}, request_key='reader')
        await asyncio.sleep(.01)
        with RunStore(self.path, read_only=True) as reader:
            self.assertEqual(reader.get(rid)['state'], 'RUNNING')
            self.assertEqual(len(reader.list()), 1)
            events = reader.events(rid, limit=2)
            self.assertEqual(len(events), 2)
            self.assertTrue(all(e['seq'] > events[-1]['seq'] for e in reader.events(rid, after=events[-1]['seq'])))
        self.assertEqual((await self.runtime.wait(rid))['state'], 'COMPLETED')

    async def test_immediate_shutdown_before_dispatch_records_unknown(self):
        rid = self.runtime.start(compile_workflow(*fixture()), {'value': 'a'}, request_key='immediate')
        await self.runtime.close()
        self.assertEqual(self.store.get(rid)['state'], 'NEEDS_ATTENTION')
        self.assertFalse(any(e['kind'] == 'CALL_ISSUED' for e in self.store.events(rid)))

    async def test_concurrent_duplicate_start_schedules_one_call(self):
        compiled = compile_workflow(*fixture())
        first = self.runtime.start(compiled, {'value': 'a'}, request_key='same')
        second = self.runtime.start(compiled, {'value': 'a'}, request_key='same')
        self.assertEqual(first, second)
        await self.runtime.wait(first)
        self.assertEqual(sum(e['kind'] == 'CALL_ISSUED' for e in self.store.events(first)), 1)

    async def test_subflow_output_is_scoped_and_typed(self):
        w, c, b = fixture()
        child = copy.deepcopy(w)
        child['id'] = 'child'
        w['steps'] = [dict(id='nested', type='subflow', workflow='child', inputs={'$ref': 'input'})]
        w['outputs'] = {'$ref': 'steps.nested'}
        rid = self.runtime.start(compile_workflow(w, c, b, [child]), {'value': 'nested'}, request_key='subflow')
        result = await self.runtime.wait(rid)
        self.assertEqual(result['output'], {'value': 'nested'})
        paths = [e['node'] for e in self.store.events(rid) if e['kind'] == 'CALL_ISSUED']
        self.assertEqual(paths, ['test/nested/first'])

    async def test_operation_adapter_uses_public_handle_and_stable_id(self):
        class Request:
            async def submit(self): pass
            async def wait(self, timeout_s): return {'status': 'COMPLETED'}
        class Task:
            session_id = 'session'
            async def wait_ready(self, timeout_s): pass
            def goal(self, payload, request_id):
                self.request_id, self.payload = request_id, payload
                return Request()
        task = Task()
        self.runtime.adapters['operation_task'] = OperationTaskAdapter({'navigate': task})
        w, c, b = fixture()
        c['capabilities']['echo']['output_schema'] = OperationTaskAdapter.OUTPUT_SCHEMA
        w['output_schema'] = OperationTaskAdapter.OUTPUT_SCHEMA
        b['capabilities']['echo'] = {'adapter': 'operation_task', 'config': {'session': 'navigate'}}
        result = await self.execute(w, c, b)
        self.assertEqual(result['output'], {'status': 'COMPLETED'})
        self.assertEqual(task.payload, {'value': 'hello'})
        self.assertTrue(task.request_id.startswith('wf_'))

    async def test_lost_operation_reply_is_unknown(self):
        class Request:
            async def submit(self): raise OSError('lost response')
        class Task:
            session_id = 'session'
            async def wait_ready(self, timeout_s): pass
            def goal(self, payload, request_id): return Request()
        self.runtime.adapters['operation_task'] = OperationTaskAdapter({'attached': Task()})
        w, c, b = fixture()
        c['capabilities']['echo']['output_schema'] = OperationTaskAdapter.OUTPUT_SCHEMA
        w['output_schema'] = OperationTaskAdapter.OUTPUT_SCHEMA
        b['capabilities']['echo'] = {'adapter': 'operation_task', 'config': {'session': 'attached'}}
        result = await self.execute(w, c, b)
        self.assertEqual(result['state'], 'NEEDS_ATTENTION')


class CliTests(unittest.TestCase):
    def test_real_cli_run_validate_and_query(self):
        with tempfile.TemporaryDirectory() as tmp:
            store = str(Path(tmp) / 'runs.sqlite')
            common = [str(EXAMPLE / 'reception.yaml'), '--capabilities', str(EXAMPLE / 'capabilities.yaml'),
                      '--bindings', str(EXAMPLE / 'mock-bindings.yaml'), '--subflow',
                      str(EXAMPLE / 'coffee-service.yaml'), '--subflow', str(EXAMPLE / 'beverage-service.yaml')]
            def cli(*args):
                return subprocess.run([sys.executable, '-m', 'workflow', *args], cwd=ROOT,
                                      capture_output=True, text=True)
            validation = cli('validate', *common)
            self.assertEqual(validation.returncode, 0, validation.stderr)
            self.assertTrue(json.loads(validation.stdout)['valid'])
            run_args = ['run', *common, '--mock', '--input', str(EXAMPLE / 'input-coffee.json'),
                        '--request-key', 'cli_coffee', '--store', store]
            execution = cli(*run_args)
            self.assertEqual(execution.returncode, 0, execution.stderr)
            run = json.loads(execution.stdout)
            self.assertEqual(run['execution_mode'], 'mock')
            self.assertEqual(run['state'], 'COMPLETED')
            self.assertEqual(run['id'], json.loads(cli(*run_args).stdout)['id'])
            self.assertEqual(json.loads(cli('get', run['id'], '--store', store).stdout)['id'], run['id'])
            self.assertEqual(len(json.loads(cli('list', '--store', store).stdout)), 1)
            events = json.loads(cli('events', run['id'], '--store', store, '--limit', '2').stdout)
            self.assertEqual(len(events['events']), 2)
            self.assertEqual(events['next_cursor'], events['events'][-1]['seq'])
            # Mock CLI cannot resolve registered application/hardware handlers.
            bindings = load(EXAMPLE / 'mock-bindings.yaml')
            bindings['capabilities']['navigate'] = {'adapter': 'function', 'config': {'handler': 'real'}}
            path = Path(tmp) / 'bindings.json'
            path.write_text(json.dumps(bindings))
            hardware_args = list(run_args)
            hardware_args[hardware_args.index('--bindings') + 1] = str(path)
            hardware_args[hardware_args.index('--request-key') + 1] = 'hardware'
            rejected = cli(*hardware_args)
            self.assertEqual(rejected.returncode, 2)
            self.assertIn('adapter is not registered', rejected.stderr)


class StoreTests(unittest.TestCase):
    def test_single_owner_and_process_crash_recovery(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'runs.sqlite'
            with RunStore(path):
                with self.assertRaises(BlockingIOError):
                    RunStore(path)
            code = '''import os, sys
from workflow import RunStore, compile_workflow
from workflow.tests.test_workflow import fixture
s = RunStore(sys.argv[1])
rid, _ = s.create(compile_workflow(*fixture()), {'value':'a'}, 'crashed')
s.running(rid)
s.event(rid, 'CALL_ISSUED', 'test/first', {'invocation_id':'original'})
os._exit(0)
'''
            subprocess.run([sys.executable, '-c', code, str(path)], cwd=ROOT, check=True)
            with RunStore(path) as store:
                run = store.list()[0]
                self.assertEqual(run['state'], 'NEEDS_ATTENTION')
                self.assertEqual(store.get(run['id'])['error']['code'], 'COORDINATOR_RESTARTED')
                rid, created = store.create(compile_workflow(*fixture()), {'value': 'a'}, 'crashed')
                self.assertFalse(created)
                self.assertEqual(rid, run['id'])
                self.assertEqual(sum(e['kind'] == 'CALL_ISSUED' for e in store.events(rid)), 1)

    def test_read_only_nonexistent_store_is_not_created(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'missing.sqlite'
            with self.assertRaises(sqlite3.OperationalError):
                RunStore(path, read_only=True)
            self.assertFalse(path.exists())


if __name__ == '__main__':
    unittest.main()
