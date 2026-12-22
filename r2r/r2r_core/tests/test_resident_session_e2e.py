"""Real Daemon/Workers: background-only sessions survive start and other sessions."""
import copy
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest
import uuid

from test_step_management_e2e import BUILD, ROOT, port, wait
from r2r import DaemonClient, DaemonError

EXAMPLE = ROOT / 'examples/multi_algorithm_inference'
PROBE = '''import time
from pathlib import Path
import r2r
@r2r.primitive(name='R2R.Test.ResidentSession', version='1.0.0', author='R2R', spec=dict(
    summary='resident session lifecycle probe', args=[
        dict(name='marker', type='string', required=True),
        dict(name='keep_alive', type='bool', default=True)],
    inputs=[], outputs=[], waits=[], emits=[]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        marker = Path(self.params['marker'])
        deadline = time.monotonic() + .3
        try:
            while time.monotonic() < deadline and not r2r.is_cancelled():
                time.sleep(.01)
            if not r2r.is_cancelled():
                marker.write_text('ready')
            while self.params.get('keep_alive', True) and not r2r.is_cancelled():
                time.sleep(.01)
            return self.create_result(True)
        finally:
            marker.with_suffix('.stopped').write_text('stopped')
'''


class ResidentSessionE2E(unittest.TestCase):
    def test_background_lifetime_operations_and_finite_completion(self):
        with tempfile.TemporaryDirectory(prefix='r2r-resident-session-') as tmp:
            root = Path(tmp)
            primitives = root / 'primitives'
            primitives.mkdir()
            shutil.copytree(EXAMPLE / 'primitives/python/R2R_Perception_Inference',
                            primitives / 'R2R_Perception_Inference')
            (primitives / 'R2R_Test_ResidentSession.py').write_text(PROBE)
            manifest = dict(uuid='resident_session_' + uuid.uuid4().hex,
                morphology=dict(type='Generic'), capabilities=[
                    dict(id=name, implementations=[dict(name='python', driver='python',
                        profiles=[dict(name='default', quality=1.,
                                       costs=dict(latency=.01, energy=0, compute=0))])])
                    for name in ('R2R.Perception.Inference', 'R2R.Test.ResidentSession')])
            (root / 'manifest.json').write_text(json.dumps(manifest))
            operation_plan = dict(id='multi_algorithm_inference', operations=dict(
                steps=['inference'], ready_timeout_ms=15000, operation_timeout_ms=20000),
                steps=[dict(step_id='inference', action='R2R.Perception.Inference', params=dict(
                    simulation_delay_ms=30, algorithms=[dict(id=name, description=name,
                        version='1.0.0-sim', input_format='r2r.features.v1', output_format='r2r.anomaly.v1',
                        weights_asset='assets/' + name + '_mock_weights.json')
                        for name in ('vibration', 'temperature', 'pressure')]))])
            config = dict(node=dict(manifest_path='manifest.json', log_level='info'),
                network=dict(interface_ip='127.0.0.1', visualization=dict(port=port()),
                             zenoh=dict(mode='peer', connect=[], listen_port=port())),
                tasks=dict(config_path=str(EXAMPLE / 'config/tasks.yaml'), journal_dir=str(root / 'sessions')),
                extensions=dict(python_primitive_dir=str(primitives),
                                worker_pool_size=4, worker_pool_min=4, worker_pool_max=4),
                collaboration=dict(bidding_window_ms=50, silent_threshold=0,
                                   safety=dict(min_battery_soc=0)),
                security=dict(local_auth=False), time_sync=dict(enabled=False),
                daemon=dict(socket_path=str(root / 'daemon.sock')))
            (root / 'node.json').write_text(json.dumps(config))
            env = dict(os.environ, R2R_STATE_FILE=str(root / 'state.json'),
                XDG_STATE_HOME=str(root / 'state'), XDG_CONFIG_HOME=str(root / 'config'),
                R2R_OPERATION_AUDIT_DIR=str(root / 'audit'), R2R_WEBSOCKET_HOST='127.0.0.1',
                R2R_ZENOH_ISOLATED='1')
            for key in ('R2R_DAEMON_TOKEN', 'R2R_PROCESS_POOL_SIZE', 'R2R_WORKER_COUNT', 'R2R_WORKER_BIN', 'R2R_WORKER_ZENOH_MODE'):
                env.pop(key, None)
            env['PYTHONHOME'] = os.environ.get('R2R_TEST_PYTHON_HOME', '/usr')
            api = DaemonClient(socket_path=str(root / 'daemon.sock'), token='', timeout=15)
            with (root / 'daemon.log').open('w+') as log:
                proc = subprocess.Popen([str(BUILD / 'bin/r2r_daemon'), str(root / 'node.json')],
                    cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
                def report(sid):
                    return api.call('session_report', dict(session_id=sid, include_events=True))
                def active(sid):
                    self.assertTrue(api.call('session_inspect', dict(session_id=sid))['live'])
                    state = report(sid)
                    self.assertEqual(state['summary']['status'], 'RUNNING', state)
                    self.assertFalse(any(e['status'] == 'SESSION_COMPLETED' for e in state['events']), state)
                    return state
                def cancel(sid):
                    api.call('cancel', dict(session_id=sid))
                    state = report(sid)
                    self.assertEqual(state['summary']['status'], 'CANCELLED', state)
                    self.assertFalse(api.call('session_inspect', dict(session_id=sid))['live'])
                def launch(plan):
                    before = {s['session_id'] for s in api.call('list_sessions', dict(limit=100))['sessions']}
                    api.call('inject_plan', dict(plan=plan))
                    return wait(lambda: next((s['session_id'] for s in api.call('list_sessions',
                        dict(limit=100))['sessions'] if s['session_id'] not in before), None))
                def probe(name, background=True, keep_alive=True, **extra):
                    return dict(step_id=name, action='R2R.Test.ResidentSession', background=background,
                        params=dict(marker=str(root / name), keep_alive=keep_alive), **extra)
                try:
                    wait(lambda: (root / 'daemon.sock').exists())
                    wait(lambda: api.call('list_tasks'))
                    # Includes initialization delay, unrelated
                    # task signals, and a background step that returns normally.
                    raw = launch(dict(steps=[probe('resident'), probe('short_background', keep_alive=False)]))
                    active(raw)
                    wait(lambda: (root / 'resident').exists() and (root / 'short_background.stopped').exists())
                    active(raw)
                    finite = launch(dict(steps=[probe('finite', background=False, keep_alive=False)]))
                    wait(lambda: report(finite)['summary']['status'] != 'RUNNING')
                    self.assertEqual(report(finite)['summary']['status'], 'COMPLETED')
                    active(raw)
                    cancel(raw)
                    wait(lambda: (root / 'resident.stopped').exists())

                    # Returning from every background step is still not an
                    # implicit stop request for a resident session.
                    returned = launch(dict(steps=[probe('returned_a', keep_alive=False),
                        probe('returned_b', keep_alive=False)]))
                    wait(lambda: all((root / (name + '.stopped')).exists()
                        for name in ('returned_a', 'returned_b')))
                    wait(lambda: sum(e['status'] == 'COMPLETED'
                        for e in report(returned)['events']) == 2)
                    active(returned)
                    cancel(returned)

                    # Mixed foreground/background graphs keep finite completion.
                    mixed = launch(dict(steps=[probe('mixed_owner'),
                        probe('mixed_finite', background=False, keep_alive=False, depends_on='mixed_owner')]))
                    wait(lambda: report(mixed)['summary']['status'] != 'RUNNING')
                    self.assertEqual(report(mixed)['summary']['status'], 'COMPLETED')
                    wait(lambda: (root / 'mixed_owner.stopped').exists())

                    # Both registry and inline start_task use the same resident
                    # inference contract; requests reuse one loaded model.
                    for inline in (False, True):
                        params = dict(plan=copy.deepcopy(operation_plan)) if inline else dict(task_name=operation_plan['id'])
                        sid = api.call('start_task', params)['session_id']
                        active(sid)
                        def ready():
                            try:
                                state = api.call('goal_status', dict(session_id=sid))
                                self.assertNotEqual(state.get('state'), 'RECOVERY_REQUIRED', state)
                                return state.get('ready')
                            except DaemonError as error:
                                if 'goal service unavailable; no request was sent' not in str(error):
                                    raise
                                return False
                        wait(ready)
                        if not inline:
                            time.sleep(3.2)
                            self.assertTrue(ready())
                            active(sid)
                        inventory = api.call('step_list', dict(session_id=sid))['steps']
                        self.assertEqual({row['step_id'] for row in inventory}, {'inference', 'r2r_task_service'})
                        self.assertTrue(all(row['background'] for row in inventory))
                        for rid, algorithms in (('first', ['vibration', 'temperature']), ('second', ['pressure'])):
                            reply = api.call('submit_goal', dict(session_id=sid, request_id=rid,
                                payload=dict(action='infer', algorithm_ids=algorithms,
                                    observation=dict(schema_version='r2r.features.v1',
                                        features=dict(vibration_rms=4.2, temperature_c=79., pressure_bar=5.1)))))
                            self.assertTrue(reply['accepted'])
                            terminal = wait(lambda: (lambda state: state if state.get('terminal') else None)(
                                api.call('goal_status', dict(session_id=sid, request_id=rid))))
                            self.assertEqual(terminal['status'], 'COMPLETED', terminal)
                            active(sid)
                        page = api.call('session_report', dict(session_id=sid, include_events=False,
                            include_business=True, business_coordinator_step_id='r2r_task_service', business_limit=200))['business']
                        results = {row['payload']['request_id']: row['payload']['data']
                            for row in page['observations'] if row['payload'].get('status') == 'OPERATION_COMPLETED'
                            and row['payload'].get('disposition') == 'applied'}
                        self.assertEqual(set(results), {'first', 'second'}, page)
                        self.assertTrue(all(result['ok'] for result in results.values()))
                        self.assertEqual(results['first']['runtime']['load_id'], results['second']['runtime']['load_id'])
                        self.assertEqual(results['first']['runtime']['worker_pid'], results['second']['runtime']['worker_pid'])
                        cancel(sid)
                except BaseException:
                    log.flush()
                    print((root / 'daemon.log').read_text(errors='replace')[-22000:])
                    raise
                finally:
                    try:
                        api.call('shutdown')
                        proc.wait(timeout=10)
                    except Exception:
                        proc.kill()
                        proc.wait(timeout=5)


if __name__ == '__main__':
    unittest.main()
