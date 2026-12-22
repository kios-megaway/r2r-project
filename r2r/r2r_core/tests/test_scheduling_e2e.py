"""Real Worker timing and scheduling contract roundtrip over management WebSocket."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import uuid

from test_step_management_e2e import ROOT, BUILD, port, wait
from test_task_management_e2e import WebSocket
from r2r import DaemonClient


class SchedulingE2E(unittest.TestCase):
    def test_contract_profile_authentication_and_cli(self):
        with tempfile.TemporaryDirectory(prefix='r2r-scheduling-') as directory:
            root = Path(directory)
            primitives = root / 'primitives'
            primitives.mkdir()
            scheduling = dict(routing_mode='pool', priority_class='high', deadline_ms=100,
                              target_miss_rate=.02, min_replicas=1, max_replicas=2)
            for name, metadata in [('Timed', scheduling), ('Legacy', None),('InvalidResult',scheduling)]:
                spec = dict(summary='finite invocation timing fixture', args=[], inputs=[],
                            outputs=[], waits=[], emits=[])
                if metadata is not None:
                    spec['scheduling'] = metadata
                if name=='InvalidResult':
                    spec['result_channels']=[dict(name='required_value',type='string',required=True)]
                (primitives / ('R2R_Test_' + name + '.py')).write_text(f'''import time
import r2r
@r2r.primitive(name='R2R.Test.{name}', version='1.0.0', author='R2R', spec={spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        time.sleep(.015)
        return self.create_result()
''')
            resident_spec = dict(summary='resident request fixture',args=[],inputs=[],outputs=[],
                                 waits=[],emits=[],scheduling=scheduling,
                                 request_schema=dict(type='object',properties={},additionalProperties=False))
            (primitives/'R2R_Test_Resident.py').write_text(f"""import time
import r2r
@r2r.primitive(name='R2R.Test.Resident', version='1.0.0', author='R2R', spec={resident_spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        time.sleep(.015)
        return context.result({{}})
""")
            manifest = dict(uuid='scheduling_' + uuid.uuid4().hex,
                morphology=dict(type='Generic'), capabilities=[dict(id='R2R.Test.'+name,
                implementations=[dict(name='python', driver='python', profiles=[dict(
                    name='default', quality=1., costs=dict(latency=.01, energy=0, compute=.01))])])
                for name in ('Timed', 'Legacy','Resident','InvalidResult')])
            (root/'manifest.json').write_text(json.dumps(manifest))
            (root/'tasks.json').write_text('{"tasks":[]}')
            config = dict(security=dict(local_auth=True),
                node=dict(manifest_path='manifest.json', log_level='info'),
                network=dict(interface_ip='127.0.0.1', zenoh=dict(mode='peer', connect=[], listen_port=port()),
                             visualization=dict(port=port())),
                tasks=dict(config_path='tasks.json', journal_dir=str(root/'sessions')),
                extensions=dict(python_primitive_dir=str(primitives), worker_pool_size=2,
                                worker_pool_min=2, worker_pool_max=2),
                collaboration=dict(bidding_window_ms=30, silent_threshold=0, safety=dict(min_battery_soc=0)),
                time_sync=dict(enabled=False), daemon=dict(socket_path=str(root/'daemon.sock')))
            (root/'node.json').write_text(json.dumps(config))
            env = dict(os.environ, R2R_STATE_FILE=str(root/'state.json'),
                       XDG_STATE_HOME=str(root/'state'), XDG_CONFIG_HOME=str(root/'config'),
                       R2R_WEBSOCKET_HOST='127.0.0.1', R2R_ZENOH_ISOLATED='1',
                       PYTHONHOME=os.environ.get('R2R_TEST_PYTHON_HOME','/usr'))
            for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):
                env.pop(key, None)
            with (root/'daemon.log').open('w') as log:
                daemon = subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(root/'node.json')],
                                          cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
                ws = None
                try:
                    token_path = wait(lambda: next((root/'config/r2r').glob('token_*'), None))
                    token = token_path.read_text()
                    ws = wait(lambda: WebSocket(config['network']['visualization']['port']))
                    denied = ws.call('scheduler_status', {})
                    self.assertFalse(denied['success'])
                    self.assertEqual(denied['error']['code'], 'UNAUTHORIZED')
                    def call(command, params=None):
                        response = ws.call(command, dict(params or {}, __token=token))
                        self.assertTrue(response['success'], response)
                        return response['data']
                    declaration = call('describe_primitive', dict(primitive_id='R2R.Test.Timed'))
                    self.assertEqual(declaration['scheduling'], scheduling)
                    self.assertNotIn('scheduling',call('describe_primitive',dict(primitive_id='R2R.Test.Legacy')))
                    for params in (dict(offset=-1),dict(limit=0),dict(limit=257),dict(limit=True),dict(offset='bad')):
                        rejected=ws.call('scheduler_status',dict(params,__token=token))
                        self.assertFalse(rejected['success'])
                        self.assertEqual(rejected['error']['code'],'INVALID_ARGUMENT')
                    initial = call('scheduler_status')
                    self.assertEqual(initial['profiles'], [])
                    plan = dict(id='profile-test', steps=[dict(step_id='timed_'+str(i), action='R2R.Test.Timed')
                        for i in range(4)] + [dict(step_id='legacy', action='R2R.Test.Legacy')])
                    revision = call('task_list')['revision']
                    call('task_register',dict(plan=plan,expected_revision=revision))
                    session = call('task_run', dict(task_id=plan['id'], expected_revision=call('task_list')['revision']))['session_id']
                    def terminal():
                        report = call('session_report',dict(session_id=session,include_events=True))
                        return report if report['summary']['status']!='RUNNING' else None
                    report = wait(terminal)
                    self.assertEqual(report['summary']['status'],'COMPLETED',report)
                    resident_plan=dict(id='resident-profile',services=dict(owner=dict(primitive='R2R.Test.Resident')),
                        steps=[dict(step_id='call',service='owner',request={})])
                    call('task_register',dict(plan=resident_plan,expected_revision=call('task_list')['revision']))
                    resident_session=call('task_run',dict(task_id=resident_plan['id'],
                        expected_revision=call('task_list')['revision']))['session_id']
                    def resident_terminal():
                        value=call('session_report',dict(session_id=resident_session))
                        return value if value['summary']['status']!='RUNNING' else None
                    self.assertEqual(wait(resident_terminal)['summary']['status'],'COMPLETED')
                    status = call('scheduler_status')
                    self.assertEqual(status['active'],0)
                    self.assertEqual(len(status['profiles']),1,status)
                    sample = status['profiles'][0]
                    self.assertEqual(sample['samples'],4)
                    self.assertEqual(sample['failed_samples'],0)
                    self.assertGreaterEqual(sample['last_execution_ms'],10)
                    self.assertGreaterEqual(sample['upper_ms'],sample['mean_ms'])
                    self.assertEqual(status['placement_policy'],'stsa')
                    self.assertTrue(status['automatic_handoff'])
                    self.assertTrue(status['automatic_replication'])
                    self.assertEqual(status['replica_state_sync'],'partitioned_snapshots_and_mergeable_deltas')
                    def measured_resources():
                        sample=call('status')['resources']
                        return sample if sample['cpu_usage'] is not None and sample['fresh'] else None
                    resources=wait(measured_resources)
                    self.assertEqual(resources['schema_version'],'r2r.resources.v1')
                    self.assertEqual(resources['source'],'linux_proc_sysfs')
                    self.assertIsInstance(resources['cpu_usage'], (int,float))
                    self.assertTrue(resources['fresh'])
                    result = subprocess.run([str(BUILD/'bin/r2r_cli'),'--url',
                        'ws://127.0.0.1:'+str(config['network']['visualization']['port']),
                        '--token',token,'scheduler','status','--json'],env=env,
                        capture_output=True,text=True,timeout=15)
                    self.assertEqual(result.returncode,0,result.stderr+result.stdout)
                    self.assertEqual(json.loads(result.stdout)['data']['profiles'][0]['samples'],4)
                    sdk=DaemonClient(socket_path=str(root/'daemon.sock'),token=token)
                    self.assertEqual(sdk.scheduler_status(limit=1)['profiles'][0]['samples'],4)
                    invalid_plan=dict(id='invalid-result',steps=[dict(step_id='invalid',action='R2R.Test.InvalidResult')])
                    call('task_register',dict(plan=invalid_plan,expected_revision=call('task_list')['revision']))
                    invalid_session=call('task_run',dict(task_id=invalid_plan['id'],
                        expected_revision=call('task_list')['revision']))['session_id']
                    def invalid_terminal():
                        value=call('session_report',dict(session_id=invalid_session))
                        return value if value['summary']['status']!='RUNNING' else None
                    self.assertEqual(wait(invalid_terminal)['summary']['status'],'FAILED')
                    failed=next(item for item in call('scheduler_status')['profiles']
                                if item['primitive'].startswith('R2R.Test.InvalidResult'))
                    self.assertEqual(failed['samples'],0)
                    self.assertEqual(failed['failed_samples'],1)
                except Exception:
                    log.flush()
                    print((root/'daemon.log').read_text()[-10000:])
                    raise
                finally:
                    if ws is not None:
                        ws.socket.close()
                    if daemon.poll() is None:
                        daemon.terminate()
                    try:
                        daemon.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        daemon.kill()
                        daemon.wait(timeout=5)


if __name__ == '__main__':
    unittest.main()
