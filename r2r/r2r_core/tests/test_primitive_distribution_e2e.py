"""Exercise authenticated peer installation through real WebSocket tasks and workers."""
import asyncio
from contextlib import ExitStack
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get('R2R_TEST_BUILD', ROOT / 'build'))
sys.path.insert(0, str(ROOT / 'llm_agent'))
from daemon_client import DaemonClient, DaemonError

FILE = 'R2R.Test.Transfer__alice'
PACKAGE = 'R2R.Test.TransferPackage'
BROKEN = 'R2R.Test.TransferBroken'
NATIVE = 'R2R.Test.TransferNative'
SERVICE = 'R2R.Test.TransferService'


def primitive(identity, version='1.0.0', prefix='', body='self.params["text"]'):
    return f'''import os
import r2r
{prefix}
@r2r.primitive(name={identity!r}, version={version!r}, author='alice', spec={{
 "summary":"Peer transfer fixture", "args":[{{"name":"text","type":"string","default":"hello"}}],
 "inputs":[],"outputs":[],"waits":[],"emits":[],
 "result_channels":[{{"name":"text","type":"string"}},{{"name":"node","type":"string"}}]}})
class Transfer(r2r.R2RPrimitiveBase):
 def execute(self):
  return self.create_result().add_data("text", {body}).add_data("node", os.environ['R2R_NODE_UUID'])
'''


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


class Node:
    def __init__(self, stack, root, name, secret, capabilities, sources, *, connect=None,
                 enabled=True, group='test', native=None, named_environment=None, robot=None):
        self.root = root / name
        self.root.mkdir()
        self.primitives = self.root / 'python'
        self.primitives.mkdir()
        self.native = self.root / 'cpp'
        self.native.mkdir()
        for path, source in sources.items():
            target = self.primitives / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(source)
        if native:
            shutil.copytree(native, self.native / NATIVE.replace('.', '_'))
        self.uid = name
        self.listen = port()
        self.url = f'ws://127.0.0.1:{port()}'
        manifest = dict(uuid=name, morphology=dict(type='Generic'), groups=[group], capabilities=[
            dict(id=ident, implementations=[dict(name='Default', driver='cpp' if ident == NATIVE else 'python',
                profiles=[dict(name='Default', quality=1., params={}, costs=dict(compute=.01))])])
            for ident in capabilities])
        if robot is not None:
            manifest['robot'] = robot
        (self.root / 'manifest.json').write_text(json.dumps(manifest))
        (self.root / 'tasks.json').write_text('{"tasks":[]}')
        config = dict(node=dict(manifest_path='manifest.json'),
            network=dict(interface_ip='127.0.0.1', zenoh=dict(mode='peer', listen_port=self.listen,
                connect=[connect] if connect else []), visualization=dict(host='127.0.0.1', port=int(self.url.rsplit(':', 1)[1]))),
            extensions=dict(python_primitive_dir=str(self.primitives), cpp_primitive_dir=str(self.native),
                worker_pool_min=1, worker_pool_max=4, primitive_distribution=dict(enabled=enabled)),
            tasks=dict(config_path='tasks.json', journal_dir='sessions'),
            security=dict(local_auth=False, require_auth=True, cluster_secret=secret),
            collaboration=dict(bidding_window_ms=100, silent_threshold=0, safety=dict(min_battery_soc=0)),
            time_sync=dict(enabled=False), daemon=dict(socket_path=str(self.root / 'daemon.sock')))
        if named_environment:
            default = self.root / 'default-python'
            default.mkdir()
            config['extensions']['python_primitive_dir'] = str(default)
            config['extensions']['environments'] = [dict(name=named_environment, primitive_dir=str(self.primitives))]
        (self.root / 'config.json').write_text(json.dumps(config))
        env = {key: value for key, value in os.environ.items() if not key.startswith('R2R_')}
        env.update(R2R_STATE_FILE=str(self.root / 'state.json'),
            XDG_STATE_HOME=str(self.root / 'state'), XDG_CONFIG_HOME=str(self.root / 'credentials'),
            PYTHONHOME=os.environ.get('R2R_TEST_PYTHON_HOME', '/usr'),
            R2R_PYTHON_RUNTIME_DIR=str(ROOT / 'r2r_core/python_runtime'), PYTHONPATH=str(ROOT / 'python_sdk'))
        log = stack.enter_context((self.root / 'daemon.log').open('w'))
        self.proc = subprocess.Popen([str(BUILD / 'bin/r2r_daemon'), str(self.root / 'config.json')],
            env=env, cwd=self.root, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        stack.callback(self.stop)

    def stop(self):
        if self.proc.poll() is None:
            os.killpg(self.proc.pid, signal.SIGTERM)
            try:
                self.proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid, signal.SIGKILL)
                self.proc.wait()

    async def call(self, command, params=None):
        async with DaemonClient(self.url) as client:
            return await client.call(command, params)

    async def ready(self):
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise AssertionError((self.root / 'daemon.log').read_text()[-8000:])
            try:
                status = await self.call('status')
                if status['ready']:
                    self.uid = status['node_id']
                    return
            except OSError:
                pass
            await asyncio.sleep(.05)
        raise TimeoutError('daemon startup')

    async def peers(self, nodes):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            known = {n['uuid'] for n in (await self.call('list_nodes'))['nodes'] if n['ready']}
            if {n.uid for n in nodes} <= known:
                return
            await asyncio.sleep(.1)
        raise TimeoutError('peer discovery')

    async def run(self, identity, target, *, version='1.0.0', requirements=None, service=False):
        plan = dict(id='transfer_' + uuid.uuid4().hex, graph_version=2, steps=[dict(step_id='execute',
            action=identity + '@' + version, requirements=requirements or {'uuid': target.uid}, params={'text': 'hello'})])
        if service:
            plan['services'] = {'worker': {'primitive': identity + '@' + version, 'requirements': {'uuid': target.uid}}}
            plan['steps'] = [dict(step_id='first', service='worker', request={'text': 'first'}),
                dict(step_id='second', service='worker', depends_on='first', request={'text': 'second'})]
        validation = await self.call('validate_plan', {'plan': plan, 'strict': True})
        if not validation['valid']:
            raise AssertionError(validation)
        revision = (await self.call('task_list'))['revision']
        await self.call('task_register', {'plan': plan, 'expected_revision': revision})
        revision = (await self.call('task_list'))['revision']
        try:
            sid = (await self.call('task_run', {'task_id': plan['id'], 'params': {}, 'expected_revision': revision}))['session_id']
        except DaemonError as error:
            if str(error) != 'task failed to start':
                raise
            return {'summary': {'status': 'FAILED'}, 'failure': error.data}
        deadline = time.monotonic() + 35
        while time.monotonic() < deadline:
            report = await self.call('session_report', {'session_id': sid, 'include_events': True})
            if report['summary']['status'] in ('COMPLETED', 'FAILED', 'CANCELLED', 'INTERRUPTED'):
                return report
            await asyncio.sleep(.1)
        raise TimeoutError('task execution')


class PrimitiveDistributionE2E(unittest.IsolatedAsyncioTestCase):
    async def test_model_constraints_for_installed_transferred_and_service_primitives(self):
        with tempfile.TemporaryDirectory(prefix='r2r-model-admission-') as directory, ExitStack() as stack:
            root = Path(directory)
            restricted, local = 'R2R.Test.ModelTransfer', 'R2R.Test.ModelLocal'
            path = lambda identity: identity.replace('.', '_') + '.py'
            def for_g1(source):
                return source.replace('"summary":', '"compatible":[{"vendor":"Unitree","product":"G1"}],"summary":', 1)
            restricted_code = for_g1(primitive(restricted)).replace(
                '"args":[{"name":"text","type":"string","default":"hello"}]', '"args":[]').replace('"inputs":[]',
                '"request_schema":{"type":"object","properties":{"text":{"type":"string"}},"required":["text"]},"inputs":[]')
            restricted_code += '\n def serve(self, request, context):\n  return {"text": request["text"], "node": os.environ["R2R_NODE_UUID"]}\n'
            secret = uuid.uuid4().hex
            coordinator = Node(stack, root, 'coordinator', secret, [], {
                path(restricted): restricted_code, path(local): primitive(local)})
            wrong = Node(stack, root, 'wrong-model', secret, [restricted, local], {
                path(local): for_g1(primitive(local))}, connect=f'tcp/127.0.0.1:{coordinator.listen}',
                robot={'vendor': 'Unitree', 'product': 'Go2'})
            correct = Node(stack, root, 'correct-model', secret, [restricted], {}, connect=f'tcp/127.0.0.1:{coordinator.listen}',
                robot={'vendor': 'Unitree', 'product': 'G1'})
            await asyncio.gather(*(node.ready() for node in (coordinator, wrong, correct)))
            await coordinator.peers([wrong, correct])
            await asyncio.gather(wrong.peers([coordinator]), correct.peers([coordinator]))
            # An explicit task model cannot widen the primitive contract.
            plan = {'graph_version': 2, 'steps': [{'step_id': 'conflict', 'action': restricted,
                'requirements': {'robot': 'Unitree/Go2'}, 'params': {}}]}
            validation = await coordinator.call('validate_plan', {'plan': plan, 'strict': True})
            self.assertFalse(validation['valid'])
            self.assertIn('robot-model-conflict', json.dumps(validation))
            # Local and transferred code both decline a target of the wrong model.
            for identity in (local, restricted):
                report = await coordinator.run(identity, wrong)
                self.assertEqual(report['summary']['status'], 'FAILED', report)
            self.assertFalse((wrong.primitives / path(restricted)).exists())
            # Service owners obey the same placement constraints.
            report = await coordinator.run(restricted, wrong, service=True)
            self.assertEqual(report['summary']['status'], 'FAILED', report)
            self.assertFalse((wrong.primitives / path(restricted)).exists())
            report = await coordinator.run(restricted, correct)
            self.assertEqual(report['summary']['status'], 'COMPLETED', report)
            self.assertTrue((correct.primitives / path(restricted)).exists())
            report = await coordinator.run(restricted, correct, service=True)
            self.assertEqual(report['summary']['status'], 'COMPLETED', report)

    async def test_authenticated_fetch_version_coexistence_package_and_reuse(self):
        with tempfile.TemporaryDirectory(prefix='r2r-peer-transfer-') as directory, ExitStack() as stack:
            root = Path(directory)
            sources = {FILE.replace('.', '_') + '.py': primitive(FILE, '2.0.0'),
                PACKAGE.replace('.', '_') + '/__init__.py': primitive(PACKAGE,
                    prefix='from .helper import text', body='text()'),
                PACKAGE.replace('.', '_') + '/helper.py': 'from pathlib import Path\ndef text(): return (Path(__file__).parent / "data.txt").read_text()\n',
                PACKAGE.replace('.', '_') + '/data.txt': 'package-data',
                BROKEN.replace('.', '_') + '.py': primitive(BROKEN, prefix='from .missing import dependency'),
                SERVICE.replace('.', '_') + '.py': '''import r2r
@r2r.primitive(name="R2R.Test.TransferService", version="1.0.0", author="alice", spec={
 "summary":"Transferred service", "args":[], "inputs":[], "outputs":[], "waits":[], "emits":[],
 "request_schema":{"type":"object","required":["text"],"properties":{"text":{"type":"string"}}},
 "result_channels":[{"name":"text","type":"string"}]})
class TransferService(r2r.R2RPrimitiveBase):
 def serve(self, request, context): return {"text": request["text"]}
'''}
            # This import works only on the donor. The missing top-level helper stays local.
            sources[BROKEN.replace('.', '_') + '.py'] = primitive(BROKEN, prefix='import donor_only_dependency')
            sources['donor_only_dependency.py'] = 'available = True\n'
            secret = uuid.uuid4().hex
            coordinator = Node(stack, root, 'z-coordinator', secret, [], sources, named_environment='vision')
            receiver = Node(stack, root, 'm-receiver', secret, [FILE, PACKAGE, BROKEN, SERVICE],
                {FILE.replace('.', '_') + '.py': primitive(FILE)}, named_environment='vision', connect=f'tcp/127.0.0.1:{coordinator.listen}')
            empty = Node(stack, root, 'a-empty', secret, [], {}, connect=f'tcp/127.0.0.1:{coordinator.listen}')
            try:
                await asyncio.gather(*(node.ready() for node in (coordinator, receiver, empty)))
                await asyncio.gather(coordinator.peers([receiver, empty]), receiver.peers([coordinator, empty]))
                report = await coordinator.run(FILE, receiver, version='2.0.0')
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertIn(receiver.uid, json.dumps(report))
                old = receiver.primitives / (FILE.replace('.', '_') + '.py')
                new = receiver.primitives / (FILE.replace('.', '_') + '@2.0.0.py')
                self.assertEqual(old.read_text(), primitive(FILE))
                self.assertEqual(new.read_text(), sources[FILE.replace('.', '_') + '.py'])
                stamp = new.stat().st_mtime_ns
                report = await coordinator.run(FILE, receiver, version='2.0.0')
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertEqual(new.stat().st_mtime_ns, stamp)
                self.assertEqual((receiver.root / 'daemon.log').read_text().count('Installed R2R.Test.Transfer__alice@2.0.0'), 1)
                report = await coordinator.run(PACKAGE, receiver)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertEqual((receiver.primitives / PACKAGE.replace('.', '_') / 'data.txt').read_text(), 'package-data')
                self.assertFalse(list((receiver.root / 'default-python').iterdir()))
                report = await coordinator.run(SERVICE, receiver, service=True)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertTrue((receiver.primitives / (SERVICE.replace('.', '_') + '.py')).is_file())
                report = await coordinator.run(BROKEN, receiver)
                self.assertEqual(report['summary']['status'], 'FAILED', report)
                self.assertFalse((receiver.primitives / (BROKEN.replace('.', '_') + '.py')).exists())
                self.assertFalse(list(receiver.primitives.glob('.r2r-distribute-*')))
                self.assertIn('probe failed', (receiver.root / 'daemon.log').read_text())
                report = await coordinator.run(PACKAGE, empty)
                self.assertEqual(report['summary']['status'], 'FAILED', report)
                self.assertFalse(list(empty.primitives.iterdir()))
            except BaseException:
                for node in (coordinator, receiver, empty):
                    print(node.uid, (node.root / 'daemon.log').read_text()[-14000:], file=sys.stderr)
                raise

    async def test_native_package_becomes_executable_without_daemon_restart(self):
        with tempfile.TemporaryDirectory(prefix='r2r-peer-native-') as directory, ExitStack() as stack:
            root, secret = Path(directory), uuid.uuid4().hex
            package = root / 'native-package'
            (package / 'lib').mkdir(parents=True)
            declaration = dict(id=NATIVE, lang='cpp', version='1.0.0', author='alice', summary='Native transfer fixture',
                args=[dict(name='text', type='string', default='hello')], inputs=[], outputs=[], waits=[], emits=[],
                result_channels=[dict(name='text', type='string')])
            (package / 'r2r_package.yaml').write_text(json.dumps(declaration))
            import platform
            (package / 'native-build.json').write_text(json.dumps(dict(sdk_abi=1, id=NATIVE,
                system=platform.system(), architecture=platform.machine())))
            (root / 'primitive.cpp').write_text('''#include <r2r/primitive.hpp>
class Transfer final : public r2r::Primitive {
public:
 r2r::Json execute(r2r::Context& context) override { return {{"text", context.param<std::string>("text", "hello")}}; }
};
R2R_EXPORT_PRIMITIVE(Transfer)
''')
            command = ['c++', '-std=c++17', '-shared', '-fPIC', '-pthread', '-I' + str(BUILD / 'sdk/include'),
                '-DR2R_PRIMITIVE_ID="' + NATIVE + '"', str(root / 'primitive.cpp'), '-o', str(package / 'lib/primitive.so')]
            compiled = await asyncio.to_thread(subprocess.run, command, capture_output=True, text=True, timeout=60)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            source = Node(stack, root, 'native-source', secret, [], {}, native=package)
            target = Node(stack, root, 'native-target', secret, [NATIVE], {}, connect=f'tcp/127.0.0.1:{source.listen}')
            try:
                await asyncio.gather(source.ready(), target.ready())
                await asyncio.gather(source.peers([target]), target.peers([source]))
                report = await source.run(NATIVE, target)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertTrue((target.native / NATIVE.replace('.', '_') / 'lib/primitive.so').is_file())
                report = await source.run(NATIVE, target)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertEqual((target.root / 'daemon.log').read_text().count('Installed ' + NATIVE + '@1.0.0'), 1)
            except BaseException:
                for node in (source, target):
                    print(node.uid, (node.root / 'daemon.log').read_text()[-16000:], file=sys.stderr)
                raise

    async def test_disabled_receiver_and_group_filter_keep_code_local(self):
        with tempfile.TemporaryDirectory(prefix='r2r-peer-optin-') as directory, ExitStack() as stack:
            root, secret = Path(directory), uuid.uuid4().hex
            source = Node(stack, root, 'source', secret, [], {PACKAGE.replace('.', '_') + '.py': primitive(PACKAGE)})
            disabled = Node(stack, root, 'disabled', secret, [PACKAGE], {}, enabled=False,
                connect=f'tcp/127.0.0.1:{source.listen}')
            try:
                await asyncio.gather(source.ready(), disabled.ready())
                await source.peers([disabled])
                report = await source.run(PACKAGE, disabled)
                self.assertEqual(report['summary']['status'], 'FAILED', report)
                self.assertFalse(list(disabled.primitives.iterdir()))
                report = await source.run(PACKAGE, disabled, requirements={'group': 'another-group'})
                self.assertEqual(report['summary']['status'], 'FAILED', report)
                self.assertFalse(list(disabled.primitives.iterdir()))
            except BaseException:
                for node in (source, disabled):
                    print(node.uid, (node.root / 'daemon.log').read_text()[-12000:], file=sys.stderr)
                raise


if __name__ == '__main__':
    unittest.main()
