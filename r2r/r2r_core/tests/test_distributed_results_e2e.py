"""Run the same finite graph on one daemon and on two real Zenoh peers."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import unittest
import uuid

from test_step_management_e2e import BUILD, port, wait
from r2r import DaemonClient, DaemonError, SessionClient, TaskClient


ASR = 'R2R.Test.ResultAsr'
INTENT = 'R2R.Test.ResultIntent'
MOCK = '''import os, platform, time
from pathlib import Path
import r2r

@r2r.primitive(name=NAME, version='1.0.0', author='R2R', spec=dict(
    summary='distributed result mock', args=[], inputs=[], outputs=[], waits=[], emits=[],
    request_schema=dict(type='object', properties=dict(text=dict(type='string', default='coffee'),
        delay=dict(type='number', default=0), fail=dict(type='boolean', default=False),
        omit_text=dict(type='boolean', default=False), size=dict(type='integer', default=0))),
    result_channels=[dict(name='text', type='string', required=False), dict(name='executor', type='string'),
        dict(name='architecture', type='string')]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        if self.params.get('size'):
            # Exercise the scheduler limit independently of serve's message limit.
            return (self.create_result().add_data('text', 'x' * self.params['size'])
                    .add_data('executor', os.environ['R2R_NODE_UUID'])
                    .add_data('architecture', platform.machine()))
        return super().execute()

    def serve(self, request, context):
        with Path(MARKER).open('a') as stream:
            stream.write(NAME + '\\n')
        self.logger.info('distributed debug marker')
        time.sleep(request['delay'])
        if request['fail']:
            return context.result({}, success=False, message='mock ASR failed')
        result = dict(executor=os.environ['R2R_NODE_UUID'], architecture=platform.machine())
        if not request['omit_text']:
            result['text'] = request['text']
        return result
'''


def reception_plan(group):
    shared = {'group': group}
    return dict(id='reception', graph_version=2, steps=[
        dict(step_id='asr', action=ASR, requirements=shared, params=dict(text='请给我一杯咖啡')),
        dict(step_id='intent', action=INTENT, requirements=shared, params=dict(
            text={'from': 'steps.asr.result.text', 'type': 'string', 'default': 'fallback'})),
    ])


def grouped_plan(group):
    shared = {'group': group}
    output = [{'name': 'text', 'type': 'string'}]
    bound = lambda ref: {'from': ref, 'type': 'string'}
    return dict(id='grouped_reception', graph_version=2, steps=[
        dict(step_id='asr', action=ASR, requirements=shared, params={'text': 'coffee'},
             branches={'field': 'text', 'cases': {'coffee': 'coffee', 'tea': 'tea'}}),
        dict(step_id='drinks', depends_on='asr.coffee', context={'text': bound('steps.asr.result.text')},
             result_channels=output, result={'text': bound('steps.inner.result.text')}, steps=[
                 dict(step_id='inner', context={'text': bound('context.text')}, result_channels=output,
                      result={'text': bound('steps.pour.result.text')}, steps=[
                          dict(step_id='pour', action=INTENT, requirements=shared,
                               params={'text': bound('context.text')})]),
                 ]),
        dict(step_id='tea', depends_on='asr.tea', steps=[
            dict(step_id='prepare', action=ASR, requirements=shared),
            dict(step_id='present', action=INTENT, requirements=shared, depends_on='prepare'),
        ]),
        dict(step_id='join', action=INTENT, requirements=shared, depends_on={'or': ['drinks', 'tea_child']}),
        dict(step_id='tea_child', action=INTENT, requirements=shared, depends_on='tea'),
        dict(step_id='result', action=ASR, requirements=shared, params={'text': bound('steps.drinks.result.text')}),
    ])


class Node:
    def __init__(self, stack, root, name, group, secret, capabilities, listen, connect=None, build=BUILD,
                 *, preload=None, cancel_timeout_ms=5000, launch_release=None, output_type=None, primitive_sources=None, profile_quality=1, admission_fault=None, worker_pool_size=2, prepare_primitives=None):
        self.root = root / name
        self.root.mkdir()
        primitives = self.root / 'primitives'
        primitives.mkdir()
        self.marker = self.root / 'executions'
        template = MOCK if output_type is None else MOCK.replace('outputs=[]', f'outputs=[dict(name="image", type={output_type!r})]')
        for ident in (ASR, INTENT):
            (primitives / (ident.replace('.', '_') + '.py')).write_text(
                template.replace('NAME', repr(ident)).replace('MARKER', repr(str(self.marker))))
        manifest = dict(uuid=name + '_' + group, morphology=dict(type='Generic'), groups=[group],
                        capabilities=[dict(id=ident, implementations=[dict(name='python', driver='python',
                            profiles=[dict(name='default', quality=profile_quality, costs=dict(latency=.01, energy=0, compute=.01))])])
                                      for ident in capabilities])
        for ident, source in (primitive_sources or {}).items():
            (primitives / (ident.replace('.', '_') + '.py')).write_text(source)
        if prepare_primitives:
            prepare_primitives(primitives, manifest)
        (self.root / 'manifest.json').write_text(json.dumps(manifest))
        (self.root / 'tasks.json').write_text('{"tasks":[]}')
        sock = str(self.root / 'daemon.sock')
        config = dict(node=dict(manifest_path='manifest.json', log_level='info'), network=dict(
            interface_ip='127.0.0.1', zenoh=dict(mode='peer', listen_port=listen, connect=[connect] if connect else []),
            visualization=dict(port=port())), tasks=dict(config_path='tasks.json', journal_dir='journal'),
            extensions=dict(python_primitive_dir=str(primitives), cpp_primitive_dir=str(self.root/'cpp'), worker_pool_size=worker_pool_size,
                            worker_pool_min=worker_pool_size, worker_pool_max=worker_pool_size,
                            worker_cancel_kill_timeout_ms=cancel_timeout_ms),
            collaboration=dict(bidding_window_ms=200, silent_threshold=0, safety=dict(min_battery_soc=0)),
            security=dict(local_auth=False, require_auth=True, cluster_secret=secret),
            time_sync=dict(enabled=False), daemon=dict(socket_path=sock))
        (self.root / 'node.json').write_text(json.dumps(config))
        env = {key: value for key, value in os.environ.items()
               if not key.startswith('R2R_') or key in {'R2R_PY_MODULE_DIR', 'R2R_PYTHON_RUNTIME_DIR'}}
        env.update(R2R_STATE_FILE=str(self.root / 'state.json'), XDG_STATE_HOME=str(self.root / 'state'),
                   XDG_CONFIG_HOME=str(self.root / 'config'), R2R_RESOURCE_STORE=str(self.root / 'resources'),
                   PYTHONHOME=os.environ.get('R2R_TEST_PYTHON_HOME', '/usr'), R2R_WEBSOCKET_HOST='127.0.0.1')
        if preload:
            env['LD_PRELOAD'] = preload
        if admission_fault:
            env['R2R_TEST_ADMISSION_FAULT'] = admission_fault
        if launch_release:
            env['R2R_TEST_LAUNCH_RELEASE'] = str(launch_release)
        log = stack.enter_context((self.root / 'daemon.log').open('w'))
        self.env, self.log = env, log
        self.proc = subprocess.Popen([str(build / 'bin/r2r_daemon'), str(self.root / 'node.json')],
                                     cwd=self.root, env=env, stdout=log, stderr=subprocess.STDOUT,
                                     start_new_session=True)
        stack.callback(self.stop)
        self.api = DaemonClient(socket_path=sock, timeout=5)
        self.tasks = TaskClient(socket_path=sock, timeout=15)
        self.sessions = SessionClient(socket_path=sock, timeout=5)
        wait(lambda: Path(sock).exists() and self.api.call('status')['ready'])
        self.uid = self.api.call('status')['node_id']

    def stop(self, kill=False):
        if self.proc.poll() is None:
            os.killpg(self.proc.pid, signal.SIGKILL) if kill else self.proc.terminate()
            try:
                self.proc.wait(timeout=12)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid, signal.SIGKILL)
                self.proc.wait()

    def run(self, plan):
        validation = self.tasks.validate(plan)
        if not validation['valid']:
            raise AssertionError(validation)
        self.tasks.register(plan)
        return self.tasks.run(plan['id'])['session_id']

    def report(self, sid):
        self.sessions.wait(sid, timeout=20)
        return self.sessions.get(sid, include_events=True)

    def executions(self):
        return self.marker.read_text().splitlines() if self.marker.exists() else []


class DistributedResultsE2E(unittest.TestCase):
    def test_contract_export_and_authenticated_binary_transfer(self):
        from r2r import CapabilityClient
        group, secret = uuid.uuid4().hex, uuid.uuid4().hex
        with tempfile.TemporaryDirectory(prefix='r2r-auth-binary-') as tmp, ExitStack() as stack:
            root, listen = Path(tmp), port()
            a = Node(stack, root, 'coordinator', group, secret, [INTENT], listen, output_type='sensor_msgs/msg/Image')
            b = Node(stack, root, 'executor', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}')
            for me, peer in ((a, b), (b, a)):
                wait(lambda: any(n['uuid'] == peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            snapshot = CapabilityClient(socket_path=a.api.socket_path).export()
            self.assertIn(INTENT, [spec['id'] for spec in snapshot['primitives']])
            types = {message['type'] for message in snapshot['message_types']}
            self.assertTrue({'sensor_msgs/msg/Image', 'std_msgs/msg/Header', 'builtin_interfaces/msg/Time'} <= types)
            context = root / 'context.json'
            context.write_text(json.dumps(snapshot))
            tasks = root / 'tasks.json'
            plan = dict(id='offline', steps=[dict(step_id='intent', action=INTENT)])
            a.tasks.register(plan)
            locked = CapabilityClient(socket_path=a.api.socket_path).lock('offline')
            self.assertEqual(locked['steps'][0]['requires']['contract']['id'], INTENT)
            tasks.write_text(json.dumps({'tasks': [locked]}))
            result = subprocess.run([str(BUILD / 'bin/r2r_cli'), 'lint', '--contracts', str(context),
                                     '--tasks', str(tasks), '--json'], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            payload = bytes(range(256)) * 8193
            source, destination, returned = a.root / 'source.bin', b.root / 'received.bin', a.root / 'returned.bin'
            source.write_bytes(payload)
            transfer = DaemonClient(socket_path=a.api.socket_path, timeout=30)
            transfer.call('transfer_file', dict(remote_uuid=b.uid, local_file=str(source), remote_path=str(destination)))
            self.assertEqual(destination.read_bytes(), payload)
            transfer.call('pull_file', dict(remote_uuid=b.uid, local_file=str(returned), remote_path=str(destination)))
            self.assertEqual(returned.read_bytes(), payload)

    def test_same_plan_and_fail_closed(self):
        group, secret = uuid.uuid4().hex, uuid.uuid4().hex
        plan = reception_plan(group)
        with tempfile.TemporaryDirectory(prefix='r2r-results-') as tmp:
            root = Path(tmp)
            try:
                with ExitStack() as stack:
                    local = Node(stack, root, 'local', group, secret, [ASR, INTENT], port())
                    report = local.report(local.run(plan))
                    self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                    local_text = self.result(report, 'intent')['text']
                with ExitStack() as stack:
                    listen = port()
                    a = Node(stack, root, 'coordinator', group, secret, [INTENT], listen)
                    b = Node(stack, root, 'participant', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}')
                    for me, peer in ((a, b), (b, a)):
                        wait(lambda: any(n['uuid'] == peer.uid and n['ready']
                                         for n in me.api.call('list_nodes')['nodes']))
                    # ASR result travels back to the coordinator; initiating
                    # from the other node exercises a remote consumer read.
                    for coordinator in (a, b):
                        report = coordinator.report(coordinator.run(plan))
                        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                        self.assertEqual(self.result(report, 'asr')['executor'], b.uid)
                        self.assertEqual(self.result(report, 'intent')['executor'], a.uid)
                        self.assertEqual(self.result(report, 'intent')['text'], local_text)
                    missing = dict(plan, id='missing_field', steps=[
                        dict(plan['steps'][0], params={'omit_text': True}), plan['steps'][1]])
                    report = a.report(a.run(missing))
                    self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                    self.assertNotIn('text', self.result(report, 'asr'))
                    self.assertEqual(self.result(report, 'intent')['text'], 'fallback')
                    target = dict(plan, id='local_only_scope', steps=[
                        dict(step_id='phase', steps=[plan['steps'][0]], interrupt={'when': 'asr.finished'}),
                        dict(plan['steps'][1], params={'text': 'fixed'}),
                    ])
                    with self.assertRaises(DaemonError) as rejected:
                        a.run(target)
                    self.assertIn("step 'phase__1__asr'", rejected.exception.response['data']['detail'])
                    initial = a.executions()
                    failed = dict(plan, id='failure', steps=[dict(plan['steps'][0], params={'fail': True}), plan['steps'][1]])
                    report = a.report(a.run(failed))
                    self.assertEqual(report['summary']['status'], 'FAILED', report)
                    self.assertEqual(report['summary']['first_error_class'], 'PRIMITIVE_ERROR', report)
                    self.assertIn('mock ASR failed', report['summary']['first_error_detail'], report)
                    self.assertEqual(sum(e['status'] == 'FAILED' and e['step_id'] == 'asr'
                                         for e in report['events']), 1, report)
                    self.assertEqual(a.executions(), initial)
                    oversized = dict(plan, id='oversized', steps=[
                        dict(plan['steps'][0], params={'size': 64 * 1024 + 1}), plan['steps'][1]])
                    report = a.report(a.run(oversized))
                    self.assertEqual(report['summary']['status'], 'FAILED', report)
                    self.assertEqual(report['summary']['first_error_class'], 'PRECONDITION', report)
                    self.assertEqual(a.executions(), initial)
                    sid = report['summary']['session_id']
                    wait(lambda: any(e['status'] == 'FAILED' and e['step_id'] == 'asr' and
                                     'exceeds 64 KiB' in e['error_detail']
                                     for e in b.sessions.get(sid, include_events=True)['events']))
                    slow = dict(plan, id='disconnect', steps=[dict(plan['steps'][0], params={'delay': 30}), plan['steps'][1]])
                    before = b.executions()
                    sid = a.run(slow)
                    wait(lambda: len(b.executions()) > len(before))
                    b.stop(kill=True)
                    report = a.report(sid)
                    self.assertEqual(report['summary']['status'], 'FAILED', report)
                    self.assertEqual(report['summary']['first_error_class'], 'NODE_LOST', report)
                    self.assertIn('execution outcome unknown', report['summary']['first_error_detail'])
                    self.assertEqual(a.executions(), initial)
                    self.assertEqual(b.executions(), before + [ASR])
            except Exception:
                for log in root.glob('*/daemon.log'):
                    print(log, log.read_text()[-13000:])
                raise

    def test_cancel_and_coordinator_loss_close_remote_execution(self):
        group, secret = uuid.uuid4().hex, uuid.uuid4().hex
        plan = grouped_plan(group)
        plan['steps'][0]['params']['delay'] = 30
        with tempfile.TemporaryDirectory(prefix='r2r-stop-') as tmp, ExitStack() as stack:
            root, listen = Path(tmp), port()
            a = Node(stack, root, 'coordinator', group, secret, [INTENT], listen)
            fault_fixture = os.environ.get('R2R_TEST_DROP_RECEIPT')
            release = root / 'release-launch'
            b = Node(stack, root, 'executor', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}',
                     cancel_timeout_ms=1200, preload=fault_fixture, launch_release=release if fault_fixture else None)
            for me, peer in ((a, b), (b, a)):
                wait(lambda: any(n['uuid'] == peer.uid and n['ready']
                                 for n in me.api.call('list_nodes')['nodes']))
            if fault_fixture:
                sid = a.run(plan)
                log = b.root / 'daemon.log'
                wait(lambda: '[fault fixture] launch paused' in log.read_text())
                a.sessions.cancel(sid)
                wait(lambda: a.sessions.get(sid)['summary']['stop_confirmation'] == 'CONFIRMED', timeout=5)
                release.touch()
                wait(lambda: '[fault fixture] delayed launch rejected' in log.read_text())
                self.assertEqual(b.executions(), [])
            sid = a.run(plan)
            wait(lambda: b.executions() == [ASR])
            a.sessions.cancel(sid)
            summary = a.sessions.get(sid)['summary']
            self.assertEqual(summary['status'], 'CANCELLED', summary)
            self.assertEqual(summary['stop_confirmation'], 'PENDING', summary)
            wait(lambda: a.sessions.get(sid)['summary']['stop_confirmation'] != 'PENDING', timeout=12)
            report = a.report(sid)
            self.assertEqual(report['summary']['stop_confirmation'], 'CONFIRMED', report)
            confirmation = next(e['result'] for e in report['events'] if e['status'] == 'SESSION_STOP_CONFIRMATION')
            self.assertEqual(confirmation['nodes'], {a.uid: True, b.uid: True})
            self.assertEqual(b.executions(), [ASR])
            self.assertEqual(a.executions(), [])
            sid = a.run(plan)
            wait(lambda: b.executions() == [ASR, ASR])
            a.stop(kill=True)
            worker_report = b.report(sid)
            self.assertEqual(worker_report['summary']['first_error_class'], 'NODE_LOST', worker_report)
            self.assertIn('coordinator disappeared', worker_report['summary']['first_error_detail'], worker_report)
            self.assertEqual(b.executions(), [ASR, ASR])

    @unittest.skipUnless(os.environ.get('R2R_TEST_DROP_RECEIPT'), 'requires Linux fault fixture')
    def test_lost_final_commit_ack_survives_session_close(self):
        group, secret = uuid.uuid4().hex, uuid.uuid4().hex
        # Final step executes remotely, so commit closes the coordinator session.
        plan = reception_plan(group)
        plan['steps'][-1]['branches'] = dict(field='text', cases={'coffee': '请给我一杯咖啡', 'tea': 'tea'})
        with tempfile.TemporaryDirectory(prefix='r2r-ack-') as tmp, ExitStack() as stack:
            root, listen = Path(tmp), port()
            a = Node(stack, root, 'coordinator', group, secret, [ASR], listen,
                     preload=os.environ['R2R_TEST_DROP_RECEIPT'])
            b = Node(stack, root, 'executor', group, secret, [INTENT], port(), f'tcp/127.0.0.1:{listen}')
            for me, peer in ((a, b), (b, a)):
                wait(lambda: any(n['uuid'] == peer.uid and n['ready']
                                 for n in me.api.call('list_nodes')['nodes']))
            sid = a.run(plan)
            report = a.report(sid)
            self.assertEqual(report['summary']['status'], 'COMPLETED', report)
            # The executor cannot log COMPLETED until it gets the retry ACK.
            def completed_on_executor():
                events = b.sessions.get(sid, include_events=True)['events']
                self.assertFalse(any(e['status'] in ('FAILED', 'RESULT_UNCONFIRMED') for e in events), events)
                return any(e['step_id'] == 'intent' and e['status'] == 'COMPLETED' for e in events)
            wait(completed_on_executor, timeout=6)
            self.assertIn('[fault fixture] dropped final commit reply', (a.root / 'daemon.log').read_text())
            self.assertEqual(b.executions(), [INTENT])
            self.assertEqual(sum(e['step_id'] == 'intent' and e['status'] == 'COMPLETED'
                                 for e in report['events']), 1, report)

    def test_branches_and_nested_groups_match_on_one_and_two_nodes(self):
        group, secret = uuid.uuid4().hex, uuid.uuid4().hex
        plan = grouped_plan(group)
        with tempfile.TemporaryDirectory(prefix='r2r-graph-') as tmp:
            root = Path(tmp)
            try:
                with ExitStack() as stack:
                    local = Node(stack, root, 'local', group, secret, [ASR, INTENT], port())
                    baseline = local.report(local.run(plan))
                    self.assertEqual(baseline['summary']['status'], 'COMPLETED', baseline)
                    self.assertEqual(self.result(baseline, 'result')['text'], 'coffee')
                    skipped = {'tea', 'tea__1__enter', 'tea__1__prepare', 'tea__1__present', 'tea_child'}
                    self.assertEqual({e['step_id'] for e in baseline['events'] if e['status'] == 'SKIPPED'}, skipped)
                with ExitStack() as stack:
                    listen = port()
                    a = Node(stack, root, 'intent', group, secret, [INTENT], listen)
                    b = Node(stack, root, 'speech', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}')
                    for me, peer in ((a, b), (b, a)):
                        wait(lambda: any(n['uuid'] == peer.uid and n['ready']
                                         for n in me.api.call('list_nodes')['nodes']))
                    for coordinator in (a, b):
                        before = {node: len(node.executions()) for node in (a, b)}
                        report = coordinator.report(coordinator.run(plan))
                        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                        for step in ('drinks', 'result'):
                            self.assertEqual(self.result(report, step)['text'], self.result(baseline, step)['text'])
                        self.assertEqual(self.result(report, 'result')['executor'], b.uid)
                        self.assertEqual(self.result(report, 'drinks__1__inner__1__pour')['executor'], a.uid)
                        self.assertEqual({e['step_id'] for e in report['events'] if e['status'] == 'SKIPPED'},
                                         skipped)
                        self.assertEqual(a.executions()[before[a]:], [INTENT, INTENT])
                        self.assertEqual(b.executions()[before[b]:], [ASR, ASR])
            except Exception:
                for log in root.glob('*/daemon.log'):
                    print(log, log.read_text()[-16000:])
                raise

    def test_debug_coordinator_gates_remote_leaf_and_preserves_telemetry(self):
        import time
        group,secret=uuid.uuid4().hex,uuid.uuid4().hex
        with tempfile.TemporaryDirectory(prefix='r2r-distributed-debug-') as tmp, ExitStack() as stack:
            root=Path(tmp);listen=port()
            a=Node(stack,root,'intent',group,secret,[INTENT],listen)
            b=Node(stack,root,'speech',group,secret,[ASR],port(),f'tcp/127.0.0.1:{listen}')
            wait(lambda:any(n['uuid']==b.uid and n['ready'] for n in a.api.call('list_nodes')['nodes']))
            plan=reception_plan(group);plan['steps'][0]['params']['delay']=.15
            a.tasks.register(plan)
            sid=a.tasks.run(plan['id'],debug=dict(start_paused=True,capture_inputs=True))['session_id']
            def paused():return wait(lambda:(v if (v:=a.sessions.debug(sid))['state']=='PAUSED' else None))
            paused();time.sleep(.15);self.assertEqual(a.executions()+b.executions(),[])
            a.sessions.step(sid,step_id='asr');wait(lambda:b.executions()==[ASR]);paused()
            self.assertEqual(a.executions(),[])
            wait(lambda:any(e['step_id']=='asr' and e['status']=='LOG' for e in a.sessions.events(sid,limit=1000)['events']))
            events=a.sessions.events(sid,limit=1000)['events']
            completed=next(e for e in events if e['step_id']=='asr' and e['status']=='COMPLETED')
            self.assertGreaterEqual(completed['duration_ms'],100)
            self.assertTrue(any(e['step_id']=='asr' and e['status']=='INPUT_RESOLVED' for e in events))
            self.assertEqual(sum(e['step_id']=='asr' and e['status']=='RUNNING' for e in events),1)
            a.sessions.resume(sid);self.assertEqual(a.report(sid)['summary']['status'],'COMPLETED')
            self.assertEqual(a.executions(),[INTENT]);self.assertEqual(b.executions(),[ASR])

    @unittest.skipUnless(os.environ.get('R2R_TEST_PRE_DEBUG_BUILD'), 'set R2R_TEST_PRE_DEBUG_BUILD to a pre-debug build')
    def test_old_graph_executor_cannot_silently_omit_debug_trace(self):
        group,secret=uuid.uuid4().hex,uuid.uuid4().hex
        with tempfile.TemporaryDirectory(prefix='r2r-old-debug-') as tmp, ExitStack() as stack:
            root=Path(tmp);listen=port()
            a=Node(stack,root,'current',group,secret,[INTENT],listen)
            b=Node(stack,root,'old',group,secret,[ASR],port(),f'tcp/127.0.0.1:{listen}',
                   build=Path(os.environ['R2R_TEST_PRE_DEBUG_BUILD']))
            wait(lambda:any(n['uuid']==b.uid and n['ready'] for n in a.api.call('list_nodes')['nodes']))
            plan=reception_plan(group);a.tasks.register(plan)
            with self.assertRaises(DaemonError) as rejected:
                a.tasks.run(plan['id'],debug=dict(start_paused=True))
            self.assertIn('session debug v1',rejected.exception.response['data']['detail'])
            self.assertEqual(a.executions()+b.executions(),[])

    def check_incompatible_executor(self, build, plan_factory, detail):
        group, secret = uuid.uuid4().hex, uuid.uuid4().hex
        with tempfile.TemporaryDirectory(prefix='r2r-legacy-results-') as tmp, ExitStack() as stack:
            root = Path(tmp)
            listen = port()
            a = Node(stack, root, 'current', group, secret, [INTENT], listen)
            b = Node(stack, root, 'legacy', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}',
                     build=Path(build))
            wait(lambda: any(n['uuid'] == b.uid and n['ready'] for n in a.api.call('list_nodes')['nodes']))
            with self.assertRaises(DaemonError) as rejected:
                a.run(plan_factory(group))
            self.assertIn(detail, rejected.exception.response['data']['detail'])
            self.assertEqual(a.executions(), [])
            self.assertEqual(b.executions(), [])

    @unittest.skipUnless(os.environ.get('R2R_TEST_LEGACY_BUILD'), 'set R2R_TEST_LEGACY_BUILD to a pre-protocol build')
    def test_legacy_executor_is_rejected_before_start(self):
        self.check_incompatible_executor(os.environ['R2R_TEST_LEGACY_BUILD'], reception_plan, '跨节点结果引用协议 v1')

    @unittest.skipUnless(os.environ.get('R2R_TEST_BOUND_V1_BUILD'), 'set R2R_TEST_BOUND_V1_BUILD to a result-only build')
    def test_result_only_executor_cannot_run_coordinated_graph(self):
        self.check_incompatible_executor(os.environ['R2R_TEST_BOUND_V1_BUILD'], grouped_plan, '跨节点任务图协议 v2')

    def result(self, report, step):
        records = [e for e in report['events'] if e['status'] == 'COMPLETED' and e['step_id'] == step]
        self.assertEqual(len(records), 1, report)
        return records[0]['result']


if __name__ == '__main__':
    unittest.main()
