"""Actual daemon -> workflow service -> managed Worker and CLI, including local auth."""
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get('R2R_TEST_BUILD', ROOT / 'build'))
CLI, DAEMON = BUILD / 'bin/r2r_cli', BUILD / 'bin/r2r_daemon'
EXAMPLE = ROOT / 'examples/reception_workflow'


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


class WorkflowDaemonTests(unittest.TestCase):
    def test_managed_scaffold_identity_and_execution(self):
        with tempfile.TemporaryDirectory(prefix='r2rd-') as tmp:
            root = Path(tmp)
            created = subprocess.run([str(CLI), 'new', 'managed-action', 'R2R.Test.Echo', '--author', 'acme',
                                      '--dir', str(root / 'managed actions')], capture_output=True, text=True)
            self.assertEqual(created.returncode, 0, created.stderr)
            package = root / 'managed actions/R2R_Test_Echo__acme'
            deployment = json.loads((package / 'deployment.json').read_text())
            target = deployment['targets']['R2R.Test.Echo__acme']
            self.assertEqual(target['author'], 'acme')
            for bad in ['bad-name', 'bad_name', '中文']:
                result = subprocess.run([str(CLI), 'new', 'managed-action', 'R2R.Test.Bad', '--author', bad,
                                         '--dir', str(root)], capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
            # Keep a short socket directory, independent of package installation location.
            deployment['state_dir'] = str(root / 's')
            (package / 'deployment.json').write_text(json.dumps(deployment))
            daemon, env, endpoint, log = self.launch(root, package / 'deployment.json')
            try:
                result = self.cli(env, endpoint, 'workflow', 'run', 'example', '--input', str(package / 'input.json'),
                                  '--request-key', 'scaffold', '--wait')
                self.assertEqual(result['data']['state'], 'COMPLETED', result)
                self.assertEqual(result['data']['output'], {'value': 'hello'})
            finally:
                self.stop(daemon, env, endpoint, log)

    def launch(self, root, deployment):
        import yaml
        cfg = yaml.safe_load((ROOT / 'config/r2r_config.yaml').read_text())
        cfg['node']['manifest_path'] = str(ROOT / 'config/default.yaml')
        cfg['network']['interface_ip'] = '127.0.0.1'
        cfg['network']['zenoh'].update(listen_port=port(), listen=[])
        cfg['network']['visualization']['port'] = port()
        cfg['daemon'] = {'socket_path': str(root / 'daemon.sock')}
        cfg['security']['local_auth'] = True
        cfg['security']['key_rotation_enabled'] = False
        cfg['tasks']['config_path'] = str(root / 'tasks.yaml')
        (root / 'tasks.yaml').write_text('tasks: []\n')
        for key in ('python_primitive_dir', 'cpp_primitive_dir'):
            path = root / key
            path.mkdir()
            cfg['extensions'][key] = str(path)
        node = root / 'node.yaml'
        node.write_text(yaml.safe_dump(cfg))
        env = dict(os.environ, XDG_CONFIG_HOME=str(root / 'config'), XDG_STATE_HOME=str(root / 'state'),
                   R2R_STATE_FILE=str(root / 'project-state.json'), R2R_WEBSOCKET_HOST='127.0.0.1')
        env.pop('R2R_LOCAL_TOKEN', None)
        env.pop('R2R_LOCAL_TOKEN_FILE', None)
        logfile = open(root / 'daemon.log', 'w')
        daemon = subprocess.Popen([str(DAEMON), str(node), '--workflow-config', str(deployment),
                                   '--workflow-python', sys.executable, '--workflow-root', str(ROOT)],
                                  cwd=ROOT, env=env, stdout=logfile, stderr=subprocess.STDOUT)
        endpoint = str(root / 'daemon.sock')
        for _ in range(500):
            if daemon.poll() is not None:
                logfile.close()
                self.fail((root / 'daemon.log').read_text())
            if Path(endpoint).exists():
                return daemon, env, endpoint, logfile
            time.sleep(.02)
        daemon.kill()
        daemon.wait()
        logfile.close()
        self.fail('daemon did not start: ' + (root / 'daemon.log').read_text())

    def cli(self, env, endpoint, *args, success=True):
        result = subprocess.run([str(CLI), '--socket', endpoint, '--json', *args], env=env,
                                capture_output=True, text=True, timeout=15)
        if success:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        return json.loads(result.stdout)

    def stop(self, daemon, env, endpoint, log):
        try:
            self.cli(env, endpoint, 'shutdown')
            daemon.wait(timeout=12)
            self.assertEqual(daemon.returncode, 0)
        finally:
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait()
            log.close()

    def test_daemon_commands_resource_switch_and_targeted_cancel(self):
        with tempfile.TemporaryDirectory(prefix='r2rd-') as tmp:
            root = Path(tmp)
            doc = json.loads((EXAMPLE / 'service/deployment.json').read_text())
            doc['state_dir'] = str(root / 's')
            for entry in doc['workflows'].values():
                for key in ('workflow', 'capabilities', 'bindings'):
                    entry[key] = str((EXAMPLE / 'service' / entry[key]).resolve())
            doc['resources'] = [str((EXAMPLE / 'service' / p).resolve()) for p in doc['resources']]
            target = doc['targets']['R2R.VLA.ManagedMock__acme']
            target['factory']['module'] = str(EXAMPLE / 'service/primitive.py')
            target['options']['delay_s'] = .3
            deployment = root / 'deployment.json'
            deployment.write_text(json.dumps(doc))
            inputs = root / 'input with spaces.json'
            inputs.write_text('{}')
            daemon, env, endpoint, log = self.launch(root, deployment)
            try:
                defs = self.cli(env, endpoint, 'workflow', 'definitions')['data']
                self.assertEqual(defs[0]['id'], 'reception')
                # Mutating workflow RPCs use the same local-token gate as legacy commands.
                for method in ('workflow_start', 'workflow_cancel', 'workflow_reconcile', 'workflow_publish'):
                    message = json.dumps({'command': method, 'params': {}}).encode()
                    with socket.socket(socket.AF_UNIX) as sock:
                        sock.settimeout(3)
                        sock.connect(endpoint)
                        sock.sendall(struct.pack('!I', len(message)) + message)
                        def exact(n):
                            data = b''
                            while len(data) < n:
                                data += sock.recv(n-len(data))
                            return data
                        body = json.loads(exact(struct.unpack('!I', exact(4))[0]))
                    self.assertFalse(body['success'])
                    self.assertIn('unauthorized', body['message'])
                result = self.cli(env, endpoint, 'workflow', 'run', 'reception', '--input', str(inputs),
                                  '--request-key', 'visit', '--wait')['data']
                self.assertEqual(result['state'], 'COMPLETED', result)
                self.assertEqual(result['output']['coffee']['policy'], 'make_coffee')
                rid = result['id']
                calls = self.cli(env, endpoint, 'workflow', 'calls', rid)['data']
                self.assertEqual(len(calls), 2)
                self.assertTrue(self.cli(env, endpoint, 'workflow', 'events', rid)['data']['events'])
                self.assertEqual(self.cli(env, endpoint, 'workflow', 'devices')['data'], [])
                again = self.cli(env, endpoint, 'workflow', 'run', 'reception', '--input', str(inputs), '--request-key', 'visit')['data']
                self.assertEqual(again['id'], rid)
                pending = self.cli(env, endpoint, 'workflow', 'run', 'reception', '--input', str(inputs), '--request-key', 'cancel')['data']
                for _ in range(100):
                    if self.cli(env, endpoint, 'workflow', 'devices')['data']:
                        break
                    time.sleep(.01)
                time.sleep(.03)
                cancelled = self.cli(env, endpoint, 'workflow', 'cancel', pending['id'])['data']
                self.assertEqual(cancelled['state'], 'CANCELLED', cancelled)
                self.assertEqual(self.cli(env, endpoint, 'workflow', 'devices')['data'], [])
                self.assertEqual(self.cli(env, endpoint, 'workflow', 'get', rid)['data']['state'], 'COMPLETED')
                failure = self.cli(env, endpoint, 'workflow', 'run', 'missing', '--input', str(inputs), '--request-key', 'bad', success=False)
                self.assertFalse(failure['success'])
                self.assertFalse(self.cli(env, endpoint, 'workflow', 'devices', '--force', success=False)['success'])
                visitor = root / 'visitor.json'
                visitor.write_text('{"visitor": "visitor_001"}')
                visit = self.cli(env, endpoint, 'workflow', 'run', 'reception_events', '--input', str(visitor),
                                 '--request-key', 'event_visit')['data']
                for _ in range(100):
                    if self.cli(env, endpoint, 'workflow', 'devices')['data']:
                        break
                    time.sleep(.01)
                time.sleep(.03)
                self.assertTrue(self.cli(env, endpoint, 'workflow', 'publish', 'visitor_left', '--correlation', 'visitor_001',
                                         '--event-id', 'left1', '--payload', str(inputs))['success'])
                for _ in range(100):
                    finished = self.cli(env, endpoint, 'workflow', 'get', visit['id'])['data']
                    if finished['state'] not in ('PENDING', 'RUNNING'):
                        break
                    time.sleep(.01)
                self.assertEqual(finished['state'], 'COMPLETED', finished)
                self.assertEqual(finished['output']['status'], 'visitor_left')
                self.assertEqual(len(self.cli(env, endpoint, 'workflow', 'calls', visit['id'])['data']), 1)

            finally:
                self.stop(daemon, env, endpoint, log)


if __name__ == '__main__':
    unittest.main()
