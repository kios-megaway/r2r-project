"""Start an isolated local reception task, model mock and HTTP gateway."""
import argparse
import json
import os
from pathlib import Path
import shlex
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time
import uuid

from r2r import TaskClient, SessionClient
from r2r.interaction_gateway import Gateway, HTTPServer
from mock_model import MockModelServer

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]


def available_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, help='构建目录或 Runtime ZIP 根目录')
    parser.add_argument('--runtime-dir', type=Path, help='全新运行目录，默认自动创建私有临时目录')
    parser.add_argument('--python-home', help='覆盖源码 Worker 的 Python 安装目录')
    parser.add_argument('--port', type=int, default=8766)
    args = parser.parse_args()
    candidates = (REPO, REPO / 'build-e2e', REPO / 'build')
    runtime = args.build.resolve() if args.build else next(
        (path for path in candidates if (path / 'bin/r2r_daemon').is_file()), REPO)
    daemon = runtime / 'bin/r2r_daemon'
    if not daemon.is_file():
        parser.error('找不到 r2r_daemon，请通过 --build 指定构建目录')
    packaged = (runtime / 'ENVIRONMENTS').is_file() and (runtime / 'run.sh').is_file()
    launcher = runtime / 'run.sh' if packaged else daemon
    cli = runtime / 'bin/r2r_cli'
    if args.runtime_dir:
        root = args.runtime_dir.resolve()
        root.mkdir(mode=0o700, parents=True, exist_ok=False)
    else:
        root = Path(tempfile.mkdtemp(prefix='r2r-reception-demo-'))
    primitives = root / 'primitives'
    shutil.copytree(HERE / 'primitives', primitives, ignore=shutil.ignore_patterns('__pycache__'))
    shutil.copy2(REPO / 'primitives/python/R2R_Perception_CameraObservation.py', primitives)
    names = [p.stem.replace('_', '.') for p in primitives.glob('*.py')]
    manifest = {'uuid': 'reception_demo_' + uuid.uuid4().hex, 'morphology': {'type': 'Generic'},
                'capabilities': [{'id': name, 'implementations': [{'name': 'python', 'driver': 'python',
                    'profiles': [{'name': 'default', 'quality': 1., 'costs': {'latency': .01, 'energy': 0, 'compute': .01}}]}]}
                                 for name in names]}
    node = {'node': {'manifest_path': 'manifest.json', 'log_level': 'info'},
            'network': {'interface_ip': '127.0.0.1', 'zenoh': {'mode': 'peer', 'connect': [], 'listen_port': available_port()},
                        'visualization': {'port': available_port()}},
            'tasks': {'config_path': 'tasks.yaml', 'journal_dir': str(root / 'sessions')},
            'extensions': {'python_primitive_dir': str(primitives), 'worker_pool_size': 12, 'worker_pool_min': 12, 'worker_pool_max': 12},
            'collaboration': {'bidding_window_ms': 20, 'silent_threshold': 0, 'safety': {'min_battery_soc': 0}},
            'time_sync': {'enabled': False}, 'daemon': {'socket_path': str(root / 'daemon.sock')}}
    for name, value in [('manifest.json', manifest), ('node.json', node)]:
        (root / name).write_text(json.dumps(value, ensure_ascii=False, indent=2) + '\n')
    shutil.copyfile(HERE / 'tasks.yaml', root / 'tasks.yaml')
    env = dict(os.environ, R2R_RECEPTION_MODEL_KEY='local-mock-only',
               R2R_STATE_FILE=str(root / 'state.json'), XDG_STATE_HOME=str(root / 'state'),
               XDG_CONFIG_HOME=str(root / 'config'), R2R_WEBSOCKET_HOST='127.0.0.1', R2R_ZENOH_ISOLATED='1')
    if args.python_home and not packaged:
        env['PYTHONHOME'] = args.python_home
    for key in ('R2R_DAEMON_TOKEN', 'R2R_PROCESS_POOL_SIZE', 'R2R_WORKER_COUNT', 'R2R_WORKER_BIN', 'R2R_ARBITRATION_PROFILES'):
        env.pop(key, None)
    stopped = threading.Event()
    def stop(*_):
        stopped.set()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, stop)
    gateway = server = model = process = None
    gateway_thread = model_thread = None
    with (root / 'daemon.log').open('w') as log:
        try:
            model = MockModelServer(('127.0.0.1', 0))
            model_thread = threading.Thread(target=model.serve_forever, daemon=True)
            model_thread.start()
            process = subprocess.Popen([str(launcher), str(root / 'node.json')], cwd=root, env=env,
                                       stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            tasks = TaskClient(socket_path=str(root / 'daemon.sock'))
            deadline = time.monotonic() + 45
            while not stopped.is_set():
                if process.poll() is not None:
                    raise RuntimeError(f'Daemon 启动失败，请查看 {root / "daemon.log"}')
                try:
                    if tasks.call('status').get('ready'):
                        break
                except (OSError, RuntimeError):
                    pass
                if time.monotonic() >= deadline:
                    raise TimeoutError('等待 Daemon 就绪超时')
                stopped.wait(.1)
            if stopped.is_set():
                return
            tag = str(root / 'daemon.sock').translate(str.maketrans('/@:.', '____'))
            management_token = (root / 'config/r2r' / ('token_' + tag)).read_text()
            tasks = TaskClient(socket_path=str(root / 'daemon.sock'), token=management_token)
            # Use the runtime parser so the offline package needs no PyYAML.
            plan = tasks.get('comprehensive_reception')['task']['plan']
            plan['input']['image_root'] = str(root / 'frames')
            plan['arbitrators']['reception']['params']['model']['endpoint'] = f'http://127.0.0.1:{model.server_port}/v1/chat/completions'
            validation = tasks.validate(plan)
            if not validation['valid']:
                raise ValueError(validation)
            tasks.register(plan)
            (root / 'resolved-tasks.json').write_text(json.dumps({'tasks': [plan]}, ensure_ascii=False, indent=2) + '\n')
            config = json.loads((HERE / 'interaction.json').read_text())
            config.update(socket_path=str(root / 'daemon.sock'), state_path=str(root / 'interaction.sqlite3'))
            (root / 'interaction.json').write_text(json.dumps(config, ensure_ascii=False, indent=2) + '\n')
            gateway = Gateway(config['agents'], None, socket_path=config['socket_path'],
                              state_path=config['state_path'], token_config=config, tasks=tasks,
                              sessions=SessionClient(socket_path=config['socket_path'], token=management_token))
            server = HTTPServer(('127.0.0.1', args.port), gateway)
            gateway_thread = threading.Thread(target=server.serve_forever, daemon=True)
            gateway_thread.start()
            print(f'运行目录：{root}\n外部接口：http://127.0.0.1:{server.server_port}/v1/agents/frontdesk\n'
                  f'令牌查询：{shlex.join([str(cli), "interaction", "token", "reception_app", "--config", str(root / "interaction.json")])}\n'
                  '按 Ctrl+C 停止本示例。', flush=True)
            while not stopped.wait(.5):
                if process.poll() is not None:
                    raise RuntimeError('Daemon 意外退出，请查看运行目录中的 daemon.log')
        finally:
            if server:
                if gateway_thread:
                    server.shutdown(); gateway_thread.join(3)
                server.server_close()
            if gateway:
                gateway.close()
            if process and process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(10)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL); process.wait(5)
            if model:
                model.shutdown(); model.server_close()
                if model_thread:
                    model_thread.join(3)


if __name__ == '__main__':
    main()
