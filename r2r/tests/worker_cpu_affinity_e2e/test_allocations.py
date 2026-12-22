"""Separate daemon and Worker CPU allocations using real daemon/service processes."""
import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import signal
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'python_sdk'))
from r2r import DaemonClient, SessionClient, TaskClient
from r2r.management import DaemonError

PRIMITIVE = '''import os, time
from concurrent.futures import ThreadPoolExecutor
import r2r
@r2r.primitive(name='R2R.Test.CpuAllocation', version='1.0.0', author='tests', spec={
    'summary':'CPU allocation probe', 'args':[], 'inputs':[], 'outputs':[], 'waits':[], 'emits':[],
    'request_schema':{'type':'object','additionalProperties':False,
        'properties':{'delay_ms':{'type':'integer','default':0}}},
    'result_channels':[{'name':'pid','type':'integer'}, {'name':'setup','type':'array'},
        {'name':'serve','type':'array'}, {'name':'background','type':'array'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.cpus = sorted(os.sched_getaffinity(0))
        self.pool = ThreadPoolExecutor(max_workers=1)
    def serve(self, request, context):
        time.sleep(request['delay_ms'] / 1000)
        return {'pid':os.getpid(), 'setup':self.cpus, 'serve':sorted(os.sched_getaffinity(0)),
            'background':self.pool.submit(lambda:sorted(os.sched_getaffinity(0))).result()}
    def teardown(self):
        self.pool.shutdown()
'''


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def wait(check, timeout=20):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        value = check()
        if value:
            return value
        time.sleep(.05)
    raise TimeoutError('CPU allocation check timed out')


def worker_masks(pid):
    result = {}
    for task in Path(f'/proc/{pid}/task').iterdir():
        try:
            children = (task / 'children').read_text().split()
        except FileNotFoundError:
            continue
        for child in children:
            try:
                if Path(f'/proc/{child}/comm').read_text().startswith('r2r_worker'):
                    result[int(child)] = sorted(os.sched_getaffinity(int(child)))
            except (FileNotFoundError, ProcessLookupError):
                pass
    return result


@unittest.skipUnless(hasattr(os, 'sched_getaffinity'), 'Linux affinity is required')
class AllocationTests(unittest.TestCase):
    def setUp(self):
        self.available = sorted(os.sched_getaffinity(0))
        if len(self.available) < 2:
            self.skipTest('requires two available CPUs')
        self.launch = self.available[:2]
        self.daemon_core, self.worker_core = self.launch
        self.temp = tempfile.TemporaryDirectory(prefix='r2r-cpu-allocations-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        primitives = self.root / 'primitives'
        primitives.mkdir()
        (primitives / 'R2R_Test_CpuAllocation.py').write_text(PRIMITIVE)
        manifest = {'uuid':uuid.uuid4().hex, 'morphology':{'type':'Generic'}, 'capabilities':[{
            'id':'R2R.Test.CpuAllocation', 'implementations':[{'name':'python','driver':'python','profiles':[{
                'name':'default','quality':1.0,'costs':{'latency':.01,'energy':0,'compute':.01}}]}]}]}
        self.config = {'security': {'local_auth': False}, 'node':{'manifest_path':'manifest.json','log_level':'info'},
            'network':{'interface_ip':'127.0.0.1','zenoh':{'mode':'peer','connect':[],'listen_port':port()},
                       'visualization':{'port':port()}},
            'tasks':{'config_path':'tasks.json','journal_dir':str(self.root / 'sessions')},
            'extensions':{'python_primitive_dir':str(primitives),'worker_pool_size':5,'worker_pool_min':5,'worker_pool_max':5},
            'collaboration':{'bidding_window_ms':30,'silent_threshold':0,'safety':{'min_battery_soc':0}},
            'time_sync':{'enabled':False}, 'daemon':{'socket_path':str(self.root / 'daemon.sock')}}
        (self.root / 'manifest.json').write_text(json.dumps(manifest))
        (self.root / 'tasks.json').write_text('{"tasks":[]}')
        self.api = DaemonClient(socket_path=self.config['daemon']['socket_path'])
        self.tasks = TaskClient(socket_path=self.config['daemon']['socket_path'])
        self.sessions = SessionClient(socket_path=self.config['daemon']['socket_path'])

    def save_config(self):
        (self.root / 'node.json').write_text(json.dumps(self.config))

    @contextmanager
    def daemon(self, launch=None, ready=True):
        self.save_config()
        env = dict(os.environ, PYTHONHOME=ARGS.python_home, R2R_ZENOH_ISOLATED='1',
            LD_LIBRARY_PATH=str(ARGS.daemon.parent.parent / 'lib') + ':' + os.environ.get('LD_LIBRARY_PATH', ''),
            R2R_STATE_FILE=str(self.root / 'state.json'), XDG_STATE_HOME=str(self.root / 'state'),
            XDG_CONFIG_HOME=str(self.root / 'config'), R2R_WEBSOCKET_HOST='127.0.0.1')
        for key in ('PYTHONPATH','R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):
            env.pop(key, None)
        command = ['taskset','-c',','.join(map(str, self.launch if launch is None else launch)),
                   str(ARGS.daemon),str(self.root / 'node.json')]
        with (self.root / 'daemon.log').open('w') as log:
            process = subprocess.Popen(command, cwd=self.root, env=env, stdout=log, stderr=log)
            try:
                if ready:
                    wait(lambda: (self.root / 'daemon.sock').exists())
                    wait(lambda: self.api.call('status').get('ready'))
                    wait(lambda: len(worker_masks(process.pid)) == 5)
                yield process
            except BaseException:
                print((self.root / 'daemon.log').read_text()[-12000:])
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                try:
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=3)

    def call_service(self, cores, expected='COMPLETED', primitive='R2R.Test.CpuAllocation'):
        ident = 'allocation_' + uuid.uuid4().hex
        plan = {'id':ident,'graph_version':2,
            'services':{'probe':{'primitive':primitive + '@1.0.0','cpu_cores':cores}},
            'steps':[{'step_id':'request','service':'probe','request':{}}]}
        self.tasks.register(plan)
        session = self.tasks.run(ident)['session_id']
        report = self.sessions.wait(session, timeout=20)
        self.assertEqual(report['summary']['status'], expected, report)
        if expected != 'COMPLETED':
            self.assertIn('startup CPUs', report['summary']['first_error_detail'])
            return
        events = self.sessions.get(session, include_events=True)['events']
        result = next(event['result'] for event in events
            if event.get('step_id') == 'request' and event.get('status') == 'COMPLETED')
        self.assertEqual(result['setup'], cores)
        self.assertEqual(result['serve'], cores)
        self.assertEqual(result['background'], cores)
        return result

    def assert_restored(self, process, cpus):
        wait(lambda: (masks if (masks := worker_masks(process.pid)) and len(masks) == 5
                      and all(mask == cpus for mask in masks.values()) else None))
        for path in Path(f'/proc/{process.pid}/task').iterdir():
            try:
                self.assertEqual(sorted(os.sched_getaffinity(int(path.name))), [self.daemon_core])
            except ProcessLookupError:
                pass

    def test_taskset_daemon_can_allocate_other_cpus_to_workers(self):
        self.config['daemon']['cpu_cores'] = [self.daemon_core]
        self.config['extensions']['worker_cpu_cores'] = [self.worker_core]
        with self.daemon(launch=[self.daemon_core]) as process:
            self.call_service([self.worker_core])
            self.assert_restored(process, [self.worker_core])
            pid = self.call_service([self.worker_core])['pid']
            self.assert_restored(process, [self.worker_core])
            os.kill(pid, signal.SIGKILL)
            wait(lambda: len(worker_masks(process.pid)) == 5 and pid not in worker_masks(process.pid))
            self.call_service([self.worker_core])
            self.assert_restored(process, [self.worker_core])

    def test_daemon_binding_preserves_original_default_worker_allocation(self):
        self.config['daemon']['cpu_cores'] = [self.daemon_core]
        with self.daemon() as process:
            self.call_service([self.worker_core])
            self.assert_restored(process, self.launch)

    def test_unconfigured_taskset_keeps_its_original_limit(self):
        with self.daemon(launch=[self.daemon_core]):
            self.call_service([self.worker_core], expected='FAILED')

    def test_reload_updates_worker_allocation_and_default_uses_launch_mask(self):
        self.config['daemon']['cpu_cores'] = [self.daemon_core]
        self.config['extensions']['worker_cpu_cores'] = [self.worker_core]
        with self.daemon() as process:
            self.call_service([self.worker_core])
            self.assert_restored(process, [self.worker_core])
            self.config['extensions']['worker_cpu_cores'] = []
            self.save_config()
            self.api.call('reload_project')
            self.call_service([self.worker_core])
            self.assert_restored(process, self.launch)

    def test_native_worker_uses_the_same_independent_allocation(self):
        build = ARGS.daemon.parent.parent
        source = self.root / 'native-source'
        source.mkdir()
        ident = 'R2R.Test.CpuAllocationNative'
        spec = dict(id=ident, lang='cpp', version='1.0.0', author='tests', summary='Native CPU allocation probe',
            args=[], inputs=[], outputs=[], waits=[], emits=[],
            request_schema=dict(type='object', properties={}, additionalProperties=False),
            result_channels=[dict(name=name, type=kind) for name, kind in
                [('pid','integer'), ('setup','array'), ('serve','array'), ('background','array')]])
        (source / 'r2r_package.yaml').write_text('id: ' + ident + '\n' + '\n'.join(
            key + ': ' + json.dumps(value) for key, value in spec.items() if key != 'id') + '\n')
        (source / 'CMakeLists.txt').write_text('cmake_minimum_required(VERSION 3.16)\n'
            'project(Allocation LANGUAGES CXX)\nfind_package(R2RPrimitiveSDK CONFIG REQUIRED)\n'
            'r2r_add_primitive(Allocation SOURCES allocation.cpp MANIFEST r2r_package.yaml)\n')
        shutil.copyfile(Path(__file__).with_name('allocation.cpp'), source / 'allocation.cpp')
        env = dict(os.environ, PATH='/usr/bin:' + os.environ.get('PATH',''), PYTHONHOME=ARGS.python_home,
            LD_LIBRARY_PATH=str(build / 'lib') + ':' + os.environ.get('LD_LIBRARY_PATH',''))
        built = subprocess.run([str(build / 'bin/r2r_cli'), 'build', str(source), '--sdk', str(build / 'sdk')],
            env=env, capture_output=True, text=True, timeout=40)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        cpp = self.root / 'cpp'
        shutil.copytree(source / 'build/package', cpp / ident.replace('.', '_'))
        self.config['extensions'].update(cpp_primitive_dir=str(cpp), worker_pool_max=6, worker_cpu_cores=[self.worker_core])
        self.config['daemon']['cpu_cores'] = [self.daemon_core]
        manifest_path = self.root / 'manifest.json'
        manifest = json.loads(manifest_path.read_text())
        manifest['capabilities'].append(dict(id=ident, implementations=[dict(name='default', profiles=[
            dict(name='default', quality=1.0, costs=dict(latency=.01,energy=0,compute=.01))])]))
        manifest_path.write_text(json.dumps(manifest))
        with self.daemon(launch=[self.daemon_core]) as process:
            result = self.call_service([self.worker_core], primitive=ident)
            wait(lambda: sorted(os.sched_getaffinity(result['pid'])) == [self.worker_core])
            self.assert_restored(process, [self.worker_core])

    def test_online_cpu_outside_cpuset_is_rejected(self):
        online = Path('/sys/devices/system/cpu/online').read_text().strip()
        online_ids = set()
        for part in online.split(','):
            ends = list(map(int, part.split('-')))
            online_ids.update(range(ends[0], ends[-1] + 1))
        blocked = None
        for core in sorted(online_ids - set(self.available)):
            if core > 1023:
                continue
            probe = subprocess.run(['taskset', '-c', str(core), '/bin/true'], capture_output=True)
            if probe.returncode:
                blocked = core
                break
        if blocked is None:
            self.skipTest('no online CPU excluded by the current cpuset')
        self.config['extensions']['worker_cpu_cores'] = [self.daemon_core, blocked]
        with self.daemon(ready=False) as process:
            self.assertEqual(process.wait(timeout=5), 2)
            self.assertFalse((self.root / 'daemon.sock').exists())
            self.assertIn('CPU allocation contains unavailable CPUs', (self.root / 'daemon.log').read_text())

    def test_changing_daemon_allocation_requires_restart(self):
        self.config['daemon']['cpu_cores'] = [self.daemon_core]
        with self.daemon() as process:
            self.config['daemon']['cpu_cores'] = [self.worker_core]
            self.save_config()
            with self.assertRaisesRegex(DaemonError, 'restart the daemon'):
                self.api.call('reload_project')
            self.config['daemon']['cpu_cores'] = [self.daemon_core]
            self.save_config()
            self.api.call('reload_project')
            self.call_service([self.worker_core])
            self.assert_restored(process, self.launch)

    def test_unavailable_worker_cpu_fails_at_startup(self):
        online = Path('/sys/devices/system/cpu/online').read_text().strip()
        online_ids = set()
        for part in online.split(','):
            ends = list(map(int, part.split('-')))
            online_ids.update(range(ends[0], ends[-1] + 1))
        unavailable = next((core for core in range(1024) if core not in online_ids), None)
        if unavailable is None:
            self.skipTest('no offline CPU ID below 1024')
        self.config['extensions']['worker_cpu_cores'] = [self.daemon_core, unavailable]
        with self.daemon(ready=False) as process:
            self.assertEqual(process.wait(timeout=5), 2)
            self.assertFalse((self.root / 'daemon.sock').exists())
            self.assertIn('CPU allocation contains unavailable CPUs', (self.root / 'daemon.log').read_text())

    def test_malformed_cpu_config_does_not_fall_back_to_empty_daemon(self):
        self.config['daemon']['cpu_cores'] = '0-3'
        with self.daemon(ready=False) as process:
            self.assertEqual(process.wait(timeout=5), 2)
            self.assertFalse((self.root / 'daemon.sock').exists())
            self.assertIn('daemon.cpu_cores must be an array', (self.root / 'daemon.log').read_text())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--daemon', type=Path, required=True)
    parser.add_argument('--python-home', default='/usr')
    ARGS, remaining = parser.parse_known_args()
    ARGS.daemon = ARGS.daemon.resolve()
    unittest.main(argv=[sys.argv[0], *remaining])
