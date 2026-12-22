"""Validate and approve the same task through real CLI, WebSocket and workers."""
import asyncio
import copy
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get('R2R_TEST_BUILD', ROOT / 'build'))
sys.path.insert(0, str(ROOT / 'llm_agent'))
sys.path.insert(0, str(ROOT / 'python_sdk'))
from agent_loop import AgentLoop, AgentLoopConfig, _snapshot_id
from daemon_client import DaemonClient, DaemonError
from r2r.contracts import export_contracts
from tool_schema import build_tools

PRIMITIVE = '''import r2r
@r2r.primitive(name="R2R.Test.Count", version="1.0.0", author="tests", spec={
 "summary":"Count characters", "args":[{"name":"text","type":"string","required":True}],
 "inputs":[],"outputs":[],"waits":[],"emits":[],
 "result_channels":[{"name":"count","type":"int"}]})
class Count(r2r.R2RPrimitiveBase):
 def execute(self):
  return self.create_result().add_data("count", len(self.params["text"]))
'''
HANDLER = '''import r2r
@r2r.primitive(name="R2R.Test.Normalize", version="1.0.0", author="tests", spec={
 "summary":"Trim text", "args":[],"inputs":[],"outputs":[],"waits":[],"emits":[],
 "request_schema":{"type":"object","required":["text"],"additionalProperties":False,
 "properties":{"text":{"type":"string"}}},"result_channels":[{"name":"text","type":"string"}]})
class Normalize(r2r.R2RPrimitiveBase):
 def serve(self, request, context): return {"text":request["text"].strip()}
'''


RULE = '''import r2r
@r2r.primitive(name="R2R.Test.Rule", version="1.0.0", author="tests", spec={
 "summary":"Select the configured intent with its text slot",
 "args":[{"name":"intent","type":"string","required":True}],
 "arbitration_protocol":"r2r.arbitration.v2",
 "inputs":[],"outputs":[],"waits":[],"emits":[]})
class Rule(r2r.Arbitrator):
 def arbitrate(self, event, context):
  if event.get("source") == "__lifecycle" or event.get("type", "").startswith("activity."):
   return {"decision":{"kind":"wait","reason":"no_change"}}
  return {"decision":{"kind":"intent","intent":self.params["intent"],
                      "slots":{"text":event["data"]["text"]}}}
'''
PURE_RULE = RULE.replace('R2R.Test.Rule', 'R2R.Test.PureRule').replace('class Rule(r2r.Arbitrator)', 'class PureRule(r2r.R2RPrimitiveBase)')


def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


class TaskAuthoringE2E(unittest.TestCase):
    def test_reviewed_service_pipeline_and_cli_use_the_same_contracts(self):
        with tempfile.TemporaryDirectory(prefix='r2r-authoring-') as directory:
            work = Path(directory)
            primitives = work / 'primitives'
            primitives.mkdir()
            (primitives / 'R2R_Test_Count.py').write_text(PRIMITIVE)
            (primitives / 'R2R_Test_Rule.py').write_text(RULE)
            (primitives / 'R2R_Test_PureRule.py').write_text(PURE_RULE)
            (primitives / 'R2R_Test_Normalize.py').write_text(HANDLER)
            manifest = {'uuid': 'authoring-test', 'morphology': {'type': 'Humanoid'}, 'capabilities': [
                {'id': ident, 'implementations': [{'name': 'Default', 'driver': 'python', 'profiles': [
                    {'name': 'Default', 'quality': 1.0, 'params': {}, 'costs': {'compute': .1}}]}]}
                for ident in ('R2R.Test.Count', 'R2R.Test.Normalize')]}
            (work / 'manifest.yaml').write_text(json.dumps(manifest))
            (work / 'tasks.yaml').write_text('tasks: []\n')
            wsport = free_port()
            endpoint = work / 'daemon.sock'
            config = {'node': {'manifest_path': str(work / 'manifest.yaml')},
                'network': {'interface_ip': '127.0.0.1', 'zenoh': {'mode': 'peer', 'connect': [], 'listen_port': free_port()},
                            'visualization': {'host': '127.0.0.1', 'port': wsport}},
                'tasks': {'config_path': str(work / 'tasks.yaml')}, 'time_sync': {'enabled': False},
                'security': {'local_auth': False, 'require_auth': False},
                'daemon': {'socket_path': str(endpoint)},
                'extensions': {'python_primitive_dir': str(primitives), 'worker_pool_size': 4}}
            config_path = work / 'node.yaml'
            config_path.write_text(json.dumps(config))
            env = dict(os.environ, R2R_ZENOH_ISOLATED='1', PYTHONPATH=str(ROOT / 'python_sdk'),
                       R2R_PYTHON_RUNTIME_DIR=str(ROOT / 'r2r_core/python_runtime'),
                       PYTHONHOME=os.environ.get('R2R_TEST_PYTHON_HOME', sys.base_prefix),
                       XDG_STATE_HOME=str(work / 'state'), XDG_CONFIG_HOME=str(work / 'credentials'))
            for key in ('R2R_LOCAL_TOKEN', 'R2R_LOCAL_TOKEN_FILE', 'R2R_WEBSOCKET_HOST', 'R2R_PROCESS_POOL_SIZE'):
                env.pop(key, None)
            url = f'ws://127.0.0.1:{wsport}'
            with (work / 'daemon.log').open('w') as output:
                child = subprocess.Popen([str(BUILD / 'bin/r2r_daemon'), str(config_path)], cwd=work, env=env,
                                         stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
                try:
                    deadline = time.monotonic() + 20
                    while not endpoint.exists():
                        if child.poll() is not None or time.monotonic() > deadline:
                            self.fail((work / 'daemon.log').read_text()[-8000:])
                        time.sleep(.05)
                    asyncio.run(self.exercise(work, url, env, config_path))
                finally:
                    if child.poll() is None:
                        os.killpg(child.pid, signal.SIGTERM)
                        try:
                            child.wait(timeout=10)
                        except subprocess.TimeoutExpired:
                            os.killpg(child.pid, signal.SIGKILL)
                            child.wait()

    async def exercise(self, work, url, env, config_path):
        async with DaemonClient(url) as daemon:
            catalog = await daemon.call('list_primitives', {'warm': True, 'include_types': True})
            contracts = export_contracts(catalog['primitives'], message_types=catalog.get('message_types'))
            (work / 'contracts.json').write_text(json.dumps(contracts))
            schema = await daemon.task_schema()
            self.assertEqual(schema['properties']['entry']['type'], 'string')
            self.assertEqual(schema['$defs']['step']['properties']['entry']['type'], 'string')
            tools = build_tools(catalog['primitives'], authoring_schema=schema)
            self.assertNotIn('signals', tools[1]['function']['parameters']['$defs']['step']['properties'])
            plan = {'id': 'review_text', 'graph_version': 2, 'metadata': {'context_id': 'authoring-e2e'},
                'input': {'text': '  coffee  '}, 'services': {'normalizer': {'primitive': 'R2R.Test.Normalize'}},
                'steps': [{'step_id': 'normalize', 'service': 'normalizer', 'request': {'text': '${input.text}'}},
                          {'step_id': 'count', 'action': 'R2R.Test.Count@1.0.0', 'params': {'text': '${steps.normalize.result.text}'}}]}
            (work / 'plan.json').write_text(json.dumps(plan))
            valid = await daemon.validate_plan(plan, strict=True, review=True)
            self.assertTrue(valid['valid'], valid)
            self.assertTrue(valid['coverage']['contracts_complete'])
            self.assertEqual(valid['review']['steps'][1]['data_dependencies'][0]['source'], 'steps.normalize.result.text')
            lint = subprocess.run([str(BUILD / 'bin/r2r_cli'), '--locale', 'en', 'lint', '--config', str(config_path),
                '--tasks', str(work / 'plan.json'), '--contracts', str(work / 'contracts.json'), '--strict', '--review', '--json'],
                env=env, capture_output=True, text=True, timeout=15)
            self.assertEqual(lint.returncode, 0, lint.stdout + lint.stderr)
            offline = json.loads(lint.stdout)['tasks']['review_text']['review']
            self.assertEqual(offline['plan_digest'], valid['review']['plan_digest'])
            self.assertEqual(offline['contracts_digest'], valid['review']['contracts_digest'])
            for locale, label in [('en', 'Reviewed plan:'), ('zh', '审核任务:')]:
                cli = await asyncio.to_thread(subprocess.run, [str(BUILD / 'bin/r2r_cli'), '--locale', locale, '--url', url,
                    'validate', '--strict', '--review', '@' + str(work / 'plan.json')], env=env, capture_output=True, text=True, timeout=15)
                self.assertEqual(cli.returncode, 0, cli.stdout + cli.stderr)
                self.assertIn(label, cli.stdout)
            bad = copy.deepcopy(plan)
            bad['steps'][1]['params']['text'] = '${steps.normalize.result.typo}'
            invalid = await daemon.validate_plan(bad, strict=True)
            self.assertFalse(invalid['valid'])
            self.assertEqual(invalid['issues'][0]['path'], '/steps/1/params/text')
            for flag in (True, False, ''):
                bad = copy.deepcopy(plan)
                bad['steps'][0]['arbiter'] = flag
                invalid = await daemon.validate_plan(bad, strict=True)
                self.assertFalse(invalid['valid'])
                code = 'invalid-field-value' if flag == '' else 'bad-field-type'
                issue = next(i for i in invalid['issues'] if i['code'] == code)
                self.assertEqual(issue['path'], '/steps/0/arbiter')
                if isinstance(flag, bool):
                    self.assertEqual(issue['expected_type'], 'string')
                (work / 'invalid.json').write_text(json.dumps(bad))
                lint = await asyncio.to_thread(subprocess.run, [str(BUILD / 'bin/r2r_cli'), 'lint', '--config', str(config_path),
                    '--tasks', str(work / 'invalid.json'), '--contracts', str(work / 'contracts.json'), '--strict', '--json'],
                    env=env, capture_output=True, text=True, timeout=15)
                self.assertNotEqual(lint.returncode, 0, lint.stdout + lint.stderr)
                issues = json.loads(lint.stdout)['issues']
                self.assertTrue(any(i.get('path') == '/steps/0/arbiter' and i['code'] == code for i in issues), issues)
            expected = {key: valid['review'][key] for key in ('plan_digest', 'contracts_digest')}
            stale = copy.deepcopy(plan)
            stale['input']['text'] = 'changed after review'
            with self.assertRaises(DaemonError):
                await daemon.inject_plan(stale, expected_review=expected)
            self.assertFalse((await daemon.list_sessions())['sessions'])
            bundle = {'schema_version': 'r2r.plan-review-bundle.v1', 'plan': plan,
                      'validation': valid, 'context_id': 'authoring-e2e'}
            bundle['review_digest'] = _snapshot_id(bundle)
            agent = AgentLoop(AgentLoopConfig(poll_interval_s=.05), daemon, None)
            result = await agent.approve_and_execute(bundle, approved_digest=bundle['review_digest'])
            self.assertEqual(result['status'], 'COMPLETED', result)
            report = await daemon.session_report(result['session_id'])
            counts = [event['result']['count'] for event in report['events']
                      if event.get('status') == 'COMPLETED' and 'count' in event.get('result', {})]
            self.assertEqual(counts, [6])
            with self.assertRaisesRegex(ValueError, 'already dispatched'):
                await agent.approve_and_execute(bundle, approved_digest=bundle['review_digest'])
            await self.exercise_arbitration(work, daemon, env, config_path)

    async def exercise_arbitration(self, work, daemon, env, config_path):
        for primitive, peers, service_binding in [('PureRule', False, False), ('Rule', True, False), ('Rule', False, True)]:
            with self.subTest(primitive=primitive, peers=peers, service_binding=service_binding):
                entries = [('front', 'dialogue', 'greet', '  hello  ')]
                if peers:
                    entries.append(('operator', 'operator_input', 'inspect', '  check  '))
                plan = {'id': f'review_{primitive}_{peers}_{service_binding}', 'graph_version': 2,
                        'services': {'normalizer': {'primitive': 'R2R.Test.Normalize'}},
                        'data_sources': {}, 'arbitrators': {}, 'steps': []}
                for name, port, intent, text in entries:
                    binding = {'primitive': f'R2R.Test.{primitive}', 'params': {'intent': intent}}
                    if service_binding:
                        plan['services']['rule_owner'] = binding
                        binding = {'service': 'rule_owner'}
                    plan['arbitrators'][name] = binding
                    plan['data_sources'][port] = {'type': 'r2r_msgs/msg/Prompt', 'external': 'input',
                                                  'target': 'arbitrators.' + name}
                    plan['steps'].append({'step_id': intent, 'arbiter': name, 'allow_new_instance': True,
                                          'slots': {'text': {'type': 'string', 'required': True}},
                                          'service': 'normalizer',
                                          'request': {'text': '${context.intent.slots.text}'}})
                valid = await daemon.validate_plan(plan, strict=True, review=True)
                self.assertTrue(valid['valid'], valid)
                (work / 'arbitration.json').write_text(json.dumps(plan))
                lint = await asyncio.to_thread(subprocess.run, [str(BUILD / 'bin/r2r_cli'),
                    'lint', '--config', str(config_path), '--tasks', str(work / 'arbitration.json'),
                    '--contracts', str(work / 'contracts.json'), '--strict', '--review', '--json'],
                    env=env, capture_output=True, text=True, timeout=15)
                self.assertEqual(lint.returncode, 0, lint.stdout + lint.stderr)
                offline = json.loads(lint.stdout)['tasks'][plan['id']]['review']
                expected = {key: valid['review'][key] for key in ('plan_digest', 'contracts_digest')}
                self.assertEqual({key: offline[key] for key in expected}, expected)
                previous = {s['session_id'] for s in (await daemon.list_sessions())['sessions']}
                await daemon.inject_plan(plan, expected_review=expected)
                sid = None
                try:
                    deadline = time.monotonic() + 10
                    while sid is None and time.monotonic() < deadline:
                        fresh = [s for s in (await daemon.list_sessions())['sessions'] if s['session_id'] not in previous]
                        if fresh:
                            sid = fresh[0]['session_id']
                        else:
                            await asyncio.sleep(.05)
                    self.assertIsNotNone(sid)
                    await asyncio.sleep(.2)
                    report = await daemon.session_report(sid)
                    self.assertEqual(report['summary']['status'], 'RUNNING', report)
                    self.assertFalse(any(e['status'] == 'ACTIVITY_COMPLETED' for e in report['events']))
                    for name, port, intent, text in entries:
                        receipt = await daemon.call('session_io', {'session_id': sid, 'action': 'write', 'port': port,
                            'message': {'message_id': intent, 'type': 'r2r_msgs/msg/Prompt',
                                        'timestamp_ms': int(time.time() * 1000), 'data': {'text': text}}})
                        self.assertTrue(receipt['accepted'], receipt)
                        deadline = time.monotonic() + 10
                        completed = []
                        while time.monotonic() < deadline:
                            report = await daemon.session_report(sid)
                            self.assertEqual(report['summary']['status'], 'RUNNING', report)
                            completed = [e['result'] for e in report['events'] if e['status'] == 'ACTIVITY_COMPLETED'
                                         and e['result']['activity']['intent'] == intent]
                            if completed:
                                break
                            await asyncio.sleep(.05)
                        self.assertEqual(len(completed), 1, report)
                        self.assertEqual(completed[0]['result']['run']['text'], text.strip())
                    report = await daemon.session_report(sid)
                    self.assertEqual(sum(e['status'] == 'ACTIVITY_COMPLETED' for e in report['events']), len(entries))
                finally:
                    if sid:
                        await daemon.call('cancel', {'session_id': sid})
                        deadline = time.monotonic() + 5
                        while time.monotonic() < deadline:
                            report = await daemon.session_report(sid)
                            if report['summary']['status'] == 'CANCELLED':
                                break
                            await asyncio.sleep(.05)
                        self.assertEqual(report['summary']['status'], 'CANCELLED', report)


if __name__ == '__main__':
    unittest.main()
