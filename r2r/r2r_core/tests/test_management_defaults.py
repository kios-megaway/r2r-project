"""Exercise management defaults and explicit remote access with a real Daemon."""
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
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ['R2R_TEST_BUILD'])
sys.path.insert(0, str(ROOT / 'python_sdk'))
from r2r import CapabilityClient, DaemonClient, DaemonError
from r2r._local_auth import local_token_path
from test_task_management_e2e import WebSocket


def port():
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        return listener.getsockname()[1]


class ManagementDefaults(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='r2r-management-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.socket = str(self.root / 'daemon.sock')
        self.port = port()
        self.env = dict(os.environ, XDG_CONFIG_HOME=str(self.root / 'credentials'),
                        XDG_STATE_HOME=str(self.root / 'state'), R2R_ZENOH_ISOLATED='1',
                        R2R_STATE_FILE=str(self.root / 'state.json'))
        for name in ('R2R_LOCAL_TOKEN', 'R2R_LOCAL_TOKEN_FILE', 'R2R_WEBSOCKET_HOST'):
            self.env.pop(name, None)
        (self.root / 'primitives').mkdir()
        (self.root / 'manifest.json').write_text(json.dumps(dict(uuid='management', capabilities=[])))
        (self.root / 'tasks.json').write_text('{"tasks":[]}')
        self.config = dict(node=dict(manifest_path='manifest.json'),
            network=dict(interface_ip='127.0.0.1', zenoh=dict(listen_port=port(), connect=[]),
                         visualization=dict(port=self.port)),
            tasks=dict(config_path='tasks.json'), extensions=dict(python_primitive_dir='primitives', worker_pool_size=1),
            time_sync=dict(enabled=False), daemon=dict(socket_path=self.socket))
        self.process = None
        self.addCleanup(self.stop)

    def start(self):
        path = self.root / 'node.json'
        path.write_text(json.dumps(self.config))
        self.log = (self.root / 'daemon.log').open('w')
        self.process = subprocess.Popen([str(BUILD / 'bin/r2r_daemon'), str(path)], env=self.env,
                                        stdout=self.log, stderr=subprocess.STDOUT, start_new_session=True)
        for _ in range(200):
            if self.process.poll() is not None:
                self.log.flush()
                self.fail((self.root / 'daemon.log').read_text())
            if Path(self.socket).exists():
                return
            time.sleep(.05)
        self.fail('Daemon startup timed out')

    def stop(self):
        if self.process:
            if self.process.poll() is None:
                os.killpg(self.process.pid, signal.SIGTERM)
                self.process.wait(timeout=20)
            self.log.close()
            self.process = None

    def test_default_auth_loopback_cli_sdk_and_rotation(self):
        with patch.dict(os.environ, self.env, clear=True):
            self.start()
            credentials = local_token_path(self.socket)
            token = credentials.read_text()
            self.assertEqual(credentials.stat().st_mode & 0o777, 0o600)
            with self.assertRaises(DaemonError) as caught:
                DaemonClient(socket_path=self.socket, token='').call('task_list')
            self.assertEqual(caught.exception.code, 'UNAUTHORIZED')
            client = CapabilityClient(socket_path=self.socket)
            client.primitives()
            with patch.dict(os.environ, R2R_LOCAL_TOKEN='wrong-token'):
                with self.assertRaises(DaemonError):
                    client.primitives()
                CapabilityClient(socket_path=self.socket, token=token).primitives()
            with patch.dict(os.environ, R2R_LOCAL_TOKEN_FILE=str(credentials)):
                client.primitives()
            result = subprocess.run([str(BUILD / 'bin/r2r_cli'), '--socket', self.socket, '--json', 'task', 'list'],
                                    env=self.env, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            remote = WebSocket(self.port)
            try:
                self.assertFalse(remote.call('task_list', {})['success'])
                self.assertTrue(remote.call('task_list', {'__token': token})['success'])
                result = subprocess.run([str(BUILD / 'bin/r2r_cli'), '--url',
                    'ws://127.0.0.1:' + str(self.port), '--token', token, '--json', 'task', 'list'],
                    env=self.env, capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            finally:
                remote.socket.close()
            self.assertIn('WebSocket: 127.0.0.1:', (self.root / 'daemon.log').read_text())
            self.stop()
            self.start()
            self.assertNotEqual(credentials.read_text(), token)
            client.primitives()  # Existing client resolves the rotated file per call.

    def test_explicit_remote_bind_keeps_authentication(self):
        self.config['network']['visualization']['host'] = '0.0.0.0'
        self.config['security'] = {}  # Auth also defaults on inside an existing security block.
        with patch.dict(os.environ, self.env, clear=True):
            self.start()
            self.assertIn('WebSocket: 0.0.0.0:', (self.root / 'daemon.log').read_text())
            remote = WebSocket(self.port)
            try:
                self.assertFalse(remote.call('task_list', {})['success'])
                self.assertTrue(remote.call('task_list', {'__token': local_token_path(self.socket).read_text()})['success'])
            finally:
                remote.socket.close()

    def test_sdk_rejects_publicly_readable_and_symlink_credentials(self):
        with patch.dict(os.environ, self.env, clear=True):
            self.start()
            path = local_token_path(self.socket)
            path.chmod(0o644)
            with self.assertRaises(DaemonError):
                CapabilityClient(socket_path=self.socket).primitives()
            path.chmod(0o600)
            real = path.with_suffix('.real')
            path.rename(real)
            path.symlink_to(real)
            with self.assertRaises(DaemonError):
                CapabilityClient(socket_path=self.socket).primitives()

    def test_project_and_doctor_expose_management_defaults(self):
        project = self.root / 'app'
        result = subprocess.run([str(BUILD / 'bin/r2r_cli'), 'project', 'create', str(project), '--name', 'app'],
                                env=self.env, capture_output=True, text=True, timeout=20, stdin=subprocess.DEVNULL)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        import yaml
        config = yaml.safe_load((project / 'config/node.yaml').read_text())
        self.assertEqual(config['network']['visualization']['host'], '127.0.0.1')
        self.assertTrue(config['security']['local_auth'])
        result = subprocess.run([str(BUILD / 'bin/r2r_cli'), '--json', 'doctor', '--config', str(project / 'config/node.yaml')],
                                env=self.env, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('management-endpoint', result.stdout)


if __name__ == '__main__':
    unittest.main()
