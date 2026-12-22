"""Run the exact same source as a file and an installed package in real Workers."""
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
import uuid

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get('R2R_TEST_BUILD', ROOT / 'build-e2e'))
CLI = BUILD / 'bin/r2r_cli'
sys.path.insert(0, str(ROOT / 'r2r_core/python_runtime'))
from r2r import DaemonClient

ID = 'R2R.Example.Text__demo'
MODULE = ID.replace('.', '_')
SOURCE = ROOT / 'examples/single_file_primitive' / (MODULE + '.py')


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def wait(fn, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = fn()
        if value:
            return value
        time.sleep(.05)
    raise TimeoutError('primitive runtime did not reach the expected state')


class PythonPackageRuntimeTests(unittest.TestCase):
    def test_file_and_installed_package_have_identical_calls_and_contracts(self):
        self.check_source(SOURCE)

    def test_function_primitive_runs_in_real_workers_as_file_and_package(self):
        with tempfile.TemporaryDirectory(prefix='r2r-function-source-') as tmp:
            source = Path(tmp) / SOURCE.name
            declaration = SOURCE.read_text().split('class Text(')[0].replace(
                '@r2r.primitive(', '@r2r.primitive(request_handler=True,')
            source.write_text(declaration + 'def format_text(text: str, *, context=None):\n    # Stateless business handler; request/config/result validation is shared.\n    return {"text": "Hello " + text.upper(), "call_index": 1}\n')
            self.check_source(source, second_index=1)

    def check_source(self, source, second_index=2):
        contracts = []
        for form in ('single-file', 'package'):
            with self.subTest(form=form), tempfile.TemporaryDirectory(prefix='r2r-package-runtime-') as tmp:
                root = Path(tmp)
                primitives = root / 'primitives'
                primitives.mkdir()
                if form == 'single-file':
                    (primitives / source.name).write_bytes(source.read_bytes())
                else:
                    result = subprocess.run([str(CLI), 'install', str(source), '--dir', str(primitives)],
                                            capture_output=True, text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                alternate = root / 'alternate' / SOURCE.name
                alternate.parent.mkdir()
                alternate.write_text(source.read_text().replace('version="1.0.0"', 'version="2.0.0"').replace('"Hello "', '"V2 "').replace('self.config["prefix"] + text', '"V2 " + text'))
                installed = subprocess.run([str(CLI), 'install', str(alternate), '--dir', str(primitives)], capture_output=True, text=True, timeout=30)
                self.assertEqual(installed.returncode, 0, installed.stdout + installed.stderr)
                self.assertTrue((primitives / (MODULE + '@2.0.0') / '__init__.py').is_file())
                manifest = {'uuid': 'single_' + uuid.uuid4().hex, 'morphology': {'type': 'Generic'},
                            'capabilities': [{'id': ID, 'implementations': [{'name': 'python', 'driver': 'python',
                                'profiles': [{'name': 'default', 'quality': 1.,
                                              'costs': {'latency': .01, 'energy': 0, 'compute': .01}}]}]}]}
                (root / 'manifest.json').write_text(json.dumps(manifest))
                (root / 'tasks.json').write_text('{"tasks": []}')
                config = {
                    'security': {'local_auth': False},
                    'node': {'manifest_path': 'manifest.json', 'log_level': 'info'},
                    'network': {'interface_ip': '127.0.0.1', 'zenoh': {'mode': 'peer', 'connect': [], 'listen_port': port()},
                                'visualization': {'port': port()}},
                    'tasks': {'config_path': 'tasks.json', 'journal_dir': str(root / 'sessions')},
                    'extensions': {'python_primitive_dir': str(primitives), 'worker_pool_size': 3,
                                   'worker_pool_min': 3, 'worker_pool_max': 3},
                    'collaboration': {'bidding_window_ms': 20, 'silent_threshold': 0, 'safety': {'min_battery_soc': 0}},
                    'time_sync': {'enabled': False}, 'daemon': {'socket_path': str(root / 'daemon.sock')},
                }
                (root / 'node.json').write_text(json.dumps(config))
                env = dict(os.environ, R2R_STATE_FILE=str(root / 'state.json'), XDG_STATE_HOME=str(root / 'state'),
                           XDG_CONFIG_HOME=str(root / 'config'), R2R_WEBSOCKET_HOST='127.0.0.1',
                           PYTHONHOME=os.environ.get('R2R_TEST_PYTHON_HOME', '/usr/local'))
                for key in ('R2R_DAEMON_TOKEN', 'R2R_PROCESS_POOL_SIZE', 'R2R_WORKER_COUNT', 'R2R_WORKER_BIN'):
                    env.pop(key, None)
                with (root / 'daemon.log').open('w') as log:
                    proc = subprocess.Popen([str(BUILD / 'bin/r2r_daemon'), str(root / 'node.json')],
                                            cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
                    client = DaemonClient(socket_path=str(root / 'daemon.sock'), timeout=15)
                    try:
                        def ready():
                            if proc.poll() is not None:
                                raise RuntimeError((root / 'daemon.log').read_text()[-6000:])
                            try:
                                return client.call('status').get('ready')
                            except OSError:
                                return False
                        wait(ready)
                        description = client.call('describe_primitive', {'primitive_id': ID})
                        self.assertEqual(description['id'], ID)
                        self.assertTrue(description['supports_service'])
                        self.assertIn('text', description['request_schema']['properties'])
                        self.assertIn('prefix', description['config_schema']['properties'])
                        contracts.append(description)
                        plan = {'graph_version': 2,
                                'services': {'formatter': {'primitive': ID, 'params': {'config': {'prefix': 'Hello ', 'case': 'upper'}}},
                                             'formatter_v2': {'primitive': ID, 'requires': {'version': '2.0.0'}, 'params': {'config': {'case': 'upper'}}}},
                                'steps': [
                                    {'step_id': 'ordinary', 'action': ID, 'params': {'text': 'world', 'config': {'prefix': 'Hello ', 'case': 'upper'}}},
                                    {'step_id': 'release', 'action': ID + '@2.0.0', 'params': {'text': 'world', 'config': {'case': 'upper'}}},
                                    {'step_id': 'pinned', 'action': ID, 'requires': {'version': '1.0.0'}, 'depends_on': ['release'], 'params': {'text': 'world', 'config': {'prefix': 'Hello ', 'case': 'upper'}}},
                                    {'step_id': 'first', 'service': 'formatter', 'request': {'text': 'world'}},
                                    {'step_id': 'second', 'service': 'formatter', 'depends_on': ['first'], 'request': {'text': 'visitor'}},
                                    {'step_id': 'service_v2', 'service': 'formatter_v2', 'request': {'text': 'visitor'}},
                                ]}
                        releases = [p for p in client.call('list_primitives', {'warm': True})['primitives'] if p['id'] == ID]
                        self.assertEqual({p['version'] for p in releases}, {'1.0.0', '2.0.0'})
                        self.assertEqual(client.call('describe_primitive', {'primitive_id': ID + '@2.0.0'})['version'], '2.0.0')
                        from r2r import CapabilityClient
                        capability = CapabilityClient(socket_path=str(root / 'daemon.sock'))
                        snapshot = capability.export()
                        self.assertEqual(len([p for p in snapshot['primitives'] if p['id'] == ID]), 2)
                        locked = capability.lock(plan)
                        self.assertEqual(locked['steps'][1]['requires']['version'], '2.0.0')
                        valid = client.call('validate_plan', {'plan': plan})
                        self.assertTrue(valid['valid'], valid)
                        client.call('inject_plan', {'plan': plan})
                        sid = wait(lambda: next((s['session_id'] for s in client.call('list_sessions', {'limit': 10})['sessions']), None))
                        def terminal():
                            report = client.call('session_report', {'session_id': sid})
                            return report if report['summary']['status'] in ('COMPLETED', 'FAILED', 'CANCELLED') else None
                        report = wait(terminal)
                        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                        completed = {event['step_id']: event['result'] for event in report['events']
                                     if event['status'] == 'COMPLETED' and event.get('step_id') in ('ordinary', 'first', 'second', 'release', 'pinned', 'service_v2')}
                        self.assertEqual(completed['ordinary']['text'], 'Hello WORLD')
                        self.assertEqual(completed['release']['text'], 'V2 WORLD')
                        self.assertEqual(completed['service_v2']['text'], 'V2 VISITOR')
                        self.assertEqual(completed['pinned']['text'], 'Hello WORLD')
                        self.assertEqual(completed['first'], completed['ordinary'])
                        self.assertEqual(completed['second'], {'text': 'Hello VISITOR', 'call_index': second_index})
                    finally:
                        try:
                            os.killpg(proc.pid, signal.SIGTERM)
                            proc.wait(timeout=10)
                        except (ProcessLookupError, subprocess.TimeoutExpired):
                            try:
                                os.killpg(proc.pid, signal.SIGKILL)
                                proc.wait()
                            except ProcessLookupError:
                                pass
        # Descriptions may contain source locations; only compare public contract data.
        for key in ('id', 'request_schema', 'result_channels', 'config_schema', 'supports_service'):
            self.assertEqual(contracts[0].get(key), contracts[1].get(key), key)


if __name__ == '__main__':
    unittest.main()
