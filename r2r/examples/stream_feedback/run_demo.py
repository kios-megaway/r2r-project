"""Run the Stream feedback task using two workers on a local daemon."""
import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import uuid

from r2r import SessionClient, TaskClient

HERE = Path(__file__).resolve().parent


def available_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def run(daemon, root):
    capabilities = []
    for source in sorted((HERE / 'primitives').glob('R2R_*.py')):
        capabilities.append({
            'id': source.stem.replace('_', '.'),
            'implementations': [{'name': 'python', 'driver': 'python', 'profiles': [
                {'name': 'default', 'quality': 1.0, 'costs': {'latency': .01, 'energy': 0, 'compute': .01}},
            ]}],
        })
    manifest = {'uuid': uuid.uuid4().hex, 'morphology': {'type': 'Generic'}, 'capabilities': capabilities}
    socket_path = str(root / 'daemon.sock')
    config = {
        'node': {'manifest_path': 'manifest.json', 'log_level': 'info'},
        'network': {'interface_ip': '127.0.0.1',
                    'zenoh': {'mode': 'peer', 'connect': [], 'listen_port': available_port()},
                    'visualization': {'port': available_port()}},
        'tasks': {'config_path': str(HERE / 'tasks.yaml'), 'journal_dir': str(root / 'sessions')},
        'extensions': {'python_primitive_dir': str(HERE / 'primitives'), 'worker_pool_size': 2},
        'time_sync': {'enabled': False},
        'daemon': {'socket_path': socket_path},
    }
    for name, value in [('manifest.json', manifest), ('node.json', config)]:
        (root / name).write_text(json.dumps(value), encoding='utf-8')
    env = dict(os.environ, R2R_STATE_FILE=str(root / 'state.json'),
               XDG_STATE_HOME=str(root / 'state'), XDG_CONFIG_HOME=str(root / 'config'),
               R2R_WEBSOCKET_HOST='127.0.0.1', R2R_ZENOH_ISOLATED='1')
    for name in ('R2R_DAEMON_TOKEN', 'R2R_PROCESS_POOL_SIZE', 'R2R_WORKER_COUNT', 'R2R_WORKER_BIN'):
        env.pop(name, None)
    log_path = root / 'daemon.log'
    with log_path.open('w') as log:
        process = subprocess.Popen([str(daemon), str(root / 'node.json')], env=env, cwd=root,
                                   stdout=log, stderr=subprocess.STDOUT)
        try:
            tag = socket_path.translate(str.maketrans('/@:.', '____'))
            token_file = root / 'config/r2r' / ('token_' + tag)
            deadline = time.monotonic() + 20
            while not token_file.exists() and process.poll() is None and time.monotonic() < deadline:
                time.sleep(0.05)
            tasks = TaskClient(socket_path=socket_path, token=token_file.read_text())
            deadline = time.monotonic() + 20
            while process.poll() is None and time.monotonic() < deadline:
                try:
                    if tasks.call('status').get('ready'):
                        break
                except OSError:
                    pass
                time.sleep(.05)
            else:
                raise RuntimeError('Daemon 未就绪')
            session = tasks.run('stream_feedback')['session_id']
            sessions = SessionClient(socket_path=socket_path, token=tasks.token)
            report = sessions.wait(session, timeout=20)
            status = report['summary']['status']
            if status != 'COMPLETED':
                raise RuntimeError(f'任务终态为 {status}')
            events = sessions.get(session, include_events=True)['events']
            command = next((event['result']['command'] for event in events
                            if event.get('step_id') == 'simulator' and event.get('status') == 'COMPLETED'
                            and 'command' in (event.get('result') or {})), None)
            if command != 42:
                raise RuntimeError(f'预期命令 42，实际收到 {command}')
            print(f'{session} {status} command={command}')
        except Exception:
            print(log_path.read_text(encoding='utf-8', errors='replace')[-8000:])
            raise
        finally:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True, help='源码构建目录或 Runtime ZIP 根目录')
    args = parser.parse_args()
    daemon = args.build.resolve() / 'bin/r2r_daemon'
    if not daemon.is_file():
        parser.error(f'未找到 {daemon}')
    with tempfile.TemporaryDirectory(prefix='r2r-feedback-') as directory:
        run(daemon, Path(directory))


if __name__ == '__main__':
    main()
