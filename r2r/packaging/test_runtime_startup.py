#!/usr/bin/env python3
"""Verify startup against an extracted Runtime ZIP with freshly built binaries."""
import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import select
import signal
import struct
import subprocess
import sys
import tempfile
import time


def hostile_environment(root):
    env = dict(os.environ, PYTHONHOME='/host/python-must-not-be-used',
               PYTHONPATH='/host/site-packages-must-not-be-used',
               PYTHONUSERBASE='/host/user-must-not-be-used', PYTHONPLATLIBDIR='lib64',
               R2R_ROOT='/stale/installation', R2R_PY_MODULE_DIR='/stale/lib',
               R2R_PYTHON_RUNTIME_DIR='/stale/runtime', R2R_ZENOH_ISOLATED='1',
               R2R_STATE_FILE=str(root / 'state.json'), XDG_STATE_HOME=str(root / 'state'),
               XDG_CONFIG_HOME=str(root / 'config'))
    env.pop('LD_LIBRARY_PATH', None)
    return env


def read_exact(fd, size):
    result = bytearray()
    deadline = time.monotonic() + 30
    while len(result) < size:
        if not select.select([fd], [], [], max(0, deadline - time.monotonic()))[0]:
            raise TimeoutError('Worker response timed out')
        part = os.read(fd, size - len(result))
        if not part:
            raise RuntimeError('Worker exited before returning a result')
        result.extend(part)
    return result


@contextmanager
def process(command, cwd, env, log, **kwargs):
    with log.open('w') as output:
        child = subprocess.Popen(command, cwd=cwd, env=env, stdout=output,
                                 stderr=subprocess.STDOUT, start_new_session=True, **kwargs)
        try:
            yield child
        except Exception:
            print(log.read_text()[-6000:], file=sys.stderr)
            raise
        finally:
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGTERM)
                try:
                    child.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()
                    raise


def probe_worker(pkg, root, version, worker):
    scripts = root / ('scripts-' + version)
    scripts.mkdir()
    (scripts / 'Bootstrap_Probe.py').write_text('''
import sys, ssl, sqlite3, importlib.util, r2r
from r2r import R2RPrimitiveBase
class UserPrimitive(R2RPrimitiveBase):
    def execute(self):
        return {"success": True, "data": {"version": "%d.%d" % sys.version_info[:2],
            "prefix": sys.base_prefix, "paths": sys.path, "isolated": sys.flags.isolated,
            "user_site": sys.flags.no_user_site, "sdk": r2r.__file__,
            "marker": importlib.util.find_spec("bootstrap_named_marker") is not None}}
''', encoding='utf-8')
    site = root / ('named-' + version) / 'site-packages'
    site.mkdir(parents=True)
    (site / 'bootstrap_named_marker.py').write_text('value = 1\n')
    for named in (False, True):
        env = hostile_environment(root)
        if named:
            env['R2R_WORKER_PYTHON_HOME_OVERRIDE'] = str(pkg / 'python' / version)
            env['R2R_WORKER_VENV_SITE_OVERRIDE'] = str(site)
        incoming, send = os.pipe()
        receive, outgoing = os.pipe()
        label = f'worker-{version}-{"named" if named else "default"}'
        try:
            with process([str(pkg / worker), '--in-fd', str(incoming), '--out-fd', str(outgoing),
                          '--worker-id', '0', '--script-dir', str(scripts)], root, env,
                         root / (label + '.log'), pass_fds=(incoming, outgoing)) as child:
                os.close(incoming)
                incoming = None
                os.close(outgoing)
                outgoing = None
                request = json.dumps({'primitive_id': 'Bootstrap.Probe', 'params_json': '{}'}).encode()
                packet = struct.pack('!III', 0x52325250, len(request), 0) + request
                while packet:
                    packet = packet[os.write(send, packet):]
                magic, length, blobs = struct.unpack('!III', read_exact(receive, 12))
                assert (magic, blobs) == (0x52325250, 0)
                result = json.loads(read_exact(receive, length))
                assert result['success'], result
                data = result['data']
                assert data['version'] == version, data
                assert data['prefix'] == str(pkg / 'python' / version), data
                assert data['isolated'] == data['user_site'] == 1, data
                assert data['sdk'].startswith(str(pkg) + '/'), data
                assert data['marker'] == named, data
                assert not any('/host/' in path or '/stale/' in path for path in data['paths']), data
                default_sites = [path for path in data['paths'] if '/venv/lib/python' in path]
                if named or version != default_version(pkg):
                    assert default_sites == [], data
                else:
                    assert default_sites, data
                os.close(send)
                send = None
                child.wait(timeout=15)
                assert child.returncode == 0, child.returncode
                print(label + ': isolated Python, stdlib, native modules and SDK OK', flush=True)
        finally:
            for fd in (incoming, outgoing, send, receive):
                if fd is not None:
                    os.close(fd)


def default_version(pkg):
    return dict(line.split('=', 1) for line in (pkg / 'VERSION').read_text().splitlines()
                if '=' in line)['default_python']


def probe_daemon(pkg, root, environments):
    sys.path.insert(0, str(pkg / 'python_runtime'))
    from r2r import SessionClient, TaskClient
    import socket as sockets
    with sockets.socket() as reservation:
        reservation.bind(('127.0.0.1', 0))
        zenoh_port = reservation.getsockname()[1]
    socket = str(root / 'bootstrap.sock')
    config = {
        'node': {'manifest_path': 'manifest.json'},
        'network': {'interface_ip': '127.0.0.1', 'zenoh': {'mode': 'peer', 'connect': [], 'listen_port': zenoh_port},
                    'visualization': {'port': 0}},
        'tasks': {'config_path': 'tasks.json'}, 'time_sync': {'enabled': False},
        'extensions': {'python_primitive_dir': str(root / 'empty'), 'worker_pool_size': 1,
                       'worker_pool_max': 8, 'environments': []},
        'daemon': {'socket_path': socket}}
    (root / 'empty').mkdir()
    capabilities, tasks = [], []
    for version, worker in environments:
        name = 'py' + version.replace('.', '')
        primitive = 'R2R.Bootstrap.' + name
        directory = root / ('daemon-' + name)
        directory.mkdir()
        site = root / ('named-' + version) / 'site-packages'
        (directory / ('R2R_Bootstrap_' + name + '.py')).write_text(f'''
import sys, r2r
from r2r import R2RPrimitiveBase
@r2r.primitive(name={primitive!r}, version="1.0.0", author="R2R",
    spec={{"environment": {name!r}, "summary": "Runtime compatibility probe",
          "args": [], "inputs": [], "outputs": [], "waits": [], "emits": []}})
class UserPrimitive(R2RPrimitiveBase):
    def execute(self):
        import bootstrap_named_marker
        return {{"success": True, "data": {{"version": "%d.%d" % sys.version_info[:2],
                "paths": sys.path, "root": __import__("os").getenv("R2R_ROOT"),
                "preload": __import__("os").getenv("LD_PRELOAD", ""),
                "cxx_policy": __import__("os").getenv("R2R_CXX_RUNTIME", "auto")}}}}
''', encoding='utf-8')
        config['extensions']['environments'].append(dict(name=name,
            python_worker_bin='${R2R_ROOT}/' + worker, python_home='${R2R_ROOT}/python/' + version,
            venv_site=str(site), primitive_dir=str(directory), pool_size=1))
        capabilities.append(dict(id=primitive, implementations=[dict(name=name, driver='python', profiles=[
            dict(name='Default', quality=1.0, params={}, costs=dict(energy=0, compute=0, latency=.1))])]))
        tasks.append(dict(id=name, type='graph', roles=[dict(id='node', requirements=dict(type='Humanoid'))],
                          steps=[dict(step_id='probe', role='node', action=primitive)]))
    for name, data in [('node.json', config), ('tasks.json', dict(tasks=tasks)), ('manifest.json', dict(
            uuid='bootstrap_test', morphology=dict(type='Humanoid'), capabilities=capabilities))]:
        (root / name).write_text(json.dumps(data), encoding='utf-8')
    lint_env = hostile_environment(root)
    for name in ('PYTHONHOME', 'PYTHONPATH', 'PYTHONUSERBASE', 'PYTHONPLATLIBDIR',
                 'R2R_PY_MODULE_DIR', 'R2R_PYTHON_RUNTIME_DIR'):
        lint_env.pop(name, None)
    lint = subprocess.run([str(pkg / 'bin/r2r_cli'), 'lint', '--config', str(root / 'node.json')],
                          cwd=root, env=lint_env, text=True, capture_output=True, timeout=60)
    assert lint.returncode == 0, lint.stdout + lint.stderr
    print('CLI lint: installation root resolved before reading named-environment configuration', flush=True)
    alias = root / 'daemon symlink'
    alias.symlink_to(pkg / 'bin/r2r_daemon')
    env = hostile_environment(root)
    env['R2R_WORKER_ENV_ALLOWLIST'] = ''
    workflow_root = root / 'custom-workflow-root'
    workflow_root.mkdir()
    (workflow_root / 'workflow').symlink_to(pkg / 'workflow', target_is_directory=True)
    deployment = root / 'deployment.json'
    deployment.write_text(json.dumps(dict(schema_version='r2r.workflow.deployment.v1',
        state_dir=str(root / 'workflow-state'), targets={}, workflows={})))
    with process([str(alias), str(root / 'node.json'), '--workflow-config', str(deployment),
                  '--workflow-root', str(workflow_root)], root, env, root / 'daemon.log') as child:
        client, sessions = TaskClient(socket_path=socket), SessionClient(socket_path=socket)
        deadline = time.monotonic() + 60
        while True:
            if child.poll() is not None:
                raise RuntimeError('Daemon exited: ' + str(child.returncode))
            try:
                if client.call('status').get('ready'):
                    break
            except (OSError, RuntimeError):
                pass
            if time.monotonic() > deadline:
                raise TimeoutError('Daemon did not become ready')
            time.sleep(.1)
        # The daemon stores credentials in its isolated configuration directory.
        token_tag = socket.translate(str.maketrans('/@:.', '____'))
        token_file = Path(env['XDG_CONFIG_HOME']) / 'r2r' / ('token_' + token_tag)
        sessions.token = token_file.read_text().strip()
        output = subprocess.check_output([str(pkg / 'bin/r2r_cli'), '--socket', socket,
                                          'workflow', 'list'], env=env, text=True, timeout=30)
        print('Workflow service: bundled Python selected with a custom workflow root', flush=True)
        for version, _ in environments:
            name = 'py' + version.replace('.', '')
            output = subprocess.check_output([str(pkg / 'bin/r2r_cli'), '--socket', socket,
                                              'run', name, '--wait'], env=env, text=True, timeout=60)
            import re
            session = re.search(r'\bsess_[0-9a-f-]+', output).group()
            assert sessions.wait(session)['summary']['status'] == 'COMPLETED', output
            results = [event['result'] for event in sessions.events(session)['events']
                       if event['status'] == 'COMPLETED' and event.get('result')]
            assert len(results) == 1 and results[0]['version'] == version, results
            assert results[0]['root'] == str(pkg), results
            daemon_env = dict(entry.split('=', 1) for entry in
                Path(f'/proc/{child.pid}/environ').read_bytes().decode().split('\0') if '=' in entry)
            assert results[0]['preload'] == daemon_env.get('LD_PRELOAD', ''), results
            assert results[0]['cxx_policy'] == env.get('R2R_CXX_RUNTIME', 'auto'), results
            assert not any('/venv/lib/python' in path for path in results[0]['paths']), results
            print('daemon named ' + version + ': task routing and dependency isolation OK', flush=True)


def probe_errors(pkg, root):
    env = hostile_environment(root)
    worker = [str(pkg / 'bin/r2r_worker'), '--in-fd', '0', '--out-fd', '1',
              '--worker-id', '0', '--script-dir', str(root)]
    incompatible = dict(env, R2R_WORKER_PYTHON_HOME_OVERRIDE=str(root / 'wrong-python'))
    result = subprocess.run(worker, env=incompatible, cwd=root, capture_output=True, timeout=15)
    assert result.returncode == 2 and b'standard library' in result.stdout + result.stderr, result
    for name, message in [('VERSION', b'Incomplete R2R package'),
                          ('ENVIRONMENTS', b'Incomplete R2R package'),
                          ('python_runtime/r2r_worker_stream.py', b'Incomplete R2R package'),
                          ('python/' + default_version(pkg) + '/lib/python' + default_version(pkg) +
                           '/encodings/__init__.py', b'standard library')]:
        path = pkg / name
        backup = path.with_name(path.name + '.startup-test-backup')
        path.rename(backup)
        try:
            result = subprocess.run([str(pkg / 'bin/r2r_daemon')], env=env, cwd=root,
                                    capture_output=True, timeout=15)
            assert result.returncode == 2 and message in result.stdout + result.stderr, result
        finally:
            backup.rename(path)
    print('Incomplete package and incompatible Python errors: actionable diagnostics and exit 2', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--package', type=Path, required=True)
    args = parser.parse_args()
    pkg = args.package.resolve()
    environments = []
    for line in (pkg / 'ENVIRONMENTS').read_text().splitlines():
        if line.strip() and not line.lstrip().startswith('#'):
            version, mode, _, worker = line.split()
            if mode == 'full':
                environments.append((version, worker))
    with tempfile.TemporaryDirectory(prefix='r2r-startup-') as temp:
        root = Path(temp)
        for version, worker in environments:
            probe_worker(pkg, root, version, worker)
        probe_daemon(pkg, root, environments)
        probe_errors(pkg, root)
    print('Runtime startup compatibility checks passed', flush=True)


if __name__ == '__main__':
    main()
