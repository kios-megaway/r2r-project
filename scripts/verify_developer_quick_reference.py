#!/usr/bin/env python3
"""Execute the marked quick-reference commands against real CLI and Workers."""
import argparse
import importlib.util
from contextlib import contextmanager
import os
from pathlib import Path
import re
import signal
import shlex
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
GUIDE = ROOT / 'docs/developer-guide/quick-reference.md'
BLOCK = re.compile(r'<!-- verify: ([\w-]+) -->\s*```bash\n(.*?)\n```', re.S)


@contextmanager
def daemon(binary, app, env, log, *, quickstart=False):
    endpoint = Path('/tmp/r2r_quickstart.sock' if quickstart else '/tmp/r2r_textlab.sock')
    config = app / ('config/quickstart_single.yaml' if quickstart else 'config/node.yaml')
    if endpoint.exists():
        raise RuntimeError('The tutorial socket is occupied; stop that tutorial instance first')
    with log.open('w') as output:
        child = subprocess.Popen([str(binary), str(config)], cwd=app, env=env,
                                 stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            for _ in range(400):
                if child.poll() is not None:
                    raise RuntimeError(log.read_text()[-6000:])
                if endpoint.exists():
                    break
                time.sleep(.05)
            else:
                raise TimeoutError('tutorial daemon startup')
            yield
        finally:
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGTERM)
                try:
                    child.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--language', choices=('zh', 'en'), default='zh', help='Handbook language to execute and capture')
    parser.add_argument('--build', type=Path, help='Current source CMake build directory')
    parser.add_argument('--package', type=Path, help='Idle, extracted Runtime ZIP (setup.sh runs first)')
    parser.add_argument('--work', type=Path, required=True, help='New output directory')
    parser.add_argument('--skip-optional', action='store_true', help='Verify the main workflow without optional checks or the Python WebSocket dependency')
    parser.add_argument('--capture-run', action='store_true', help='Refresh only the CLI execution screenshot')
    parser.add_argument('--capture-cli', action='store_true', help='Capture CLI steps using GNOME Terminal, Xvfb and Gdk')
    args = parser.parse_args()
    if bool(args.build) == bool(args.package):
        parser.error('Select --build or --package')
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    runtime = args.package.resolve() if args.package else ROOT / 'r2r'
    build = args.build.resolve() if args.build else runtime
    python = sys.executable
    websocket_spec = importlib.util.find_spec('websockets')
    if websocket_spec is None and not args.skip_optional:
        parser.error('Install the guide client dependency first: python -m pip install websockets')
    client_packages = str(Path(websocket_spec.origin).parents[1]) if websocket_spec and not args.skip_optional else ''
    if args.package:
        subprocess.run(['bash', str(runtime / 'setup.sh')], cwd=runtime, check=True)
        python = str(runtime / 'venv/bin/python')
    home = work / 'home'
    home.mkdir()
    version = (ROOT / 'r2r/VERSION').read_text().strip()
    package_root = home / f'r2r-runtime/r2r-{version}-linux-x86_64'
    package_root.mkdir(parents=True)
    (package_root / 'bin').symlink_to(build / 'bin', target_is_directory=True)
    for name in ('config', 'primitives'):
        (package_root / name).symlink_to(runtime / name, target_is_directory=True)
    (package_root / 'venv/bin').mkdir(parents=True)
    (package_root / 'venv/bin/python').write_text('#!/bin/sh\nexec ' + shlex.quote(python) + ' "$@"\n')
    (package_root / 'venv/bin/python').chmod(0o755)
    env = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(work / 'credentials'),
        XDG_STATE_HOME=str(work / 'state'), R2R_STATE_FILE=str(work / 'state.json'),
        R2R_ZENOH_ISOLATED='1')
    for name in ('R2R_LOCAL_TOKEN', 'R2R_LOCAL_TOKEN_FILE', 'R2R_PROCESS_POOL_SIZE', 'R2R_WEBSOCKET_HOST'):
        env.pop(name, None)
    if args.build:
        env.update(PYTHONPATH=str(runtime / 'python_sdk') + os.pathsep + client_packages, R2R_PYTHON_RUNTIME_DIR=str(runtime / 'r2r_core/python_runtime'),
                   PYTHONHOME=sys.base_prefix)
    else:
        env.pop('PYTHONHOME', None)
        env['PYTHONPATH'] = client_packages
    guide = GUIDE if args.language == 'zh' else ROOT / 'docs/en/developer-guide/quick-reference.md'
    env['R2R_LANG'] = args.language
    blocks = dict(BLOCK.findall(guide.read_text()))
    app = package_root / 'projects/textlab'
    env['R2R_LOCAL_TOKEN_FILE'] = str(work / 'credentials/r2r/token__tmp_r2r_textlab_sock')
    menu_names = {'create-project', 'scaffold-execute', 'scaffold-handler', 'scaffold-arbiter',
                  'task-execute', 'task-dag', 'task-service', 'task-composition', 'task-arbitration'}
    images = {'create-project': 'cli-project', 'scaffold-handler': 'cli-primitive', 'task-dag': 'cli-task'}
    def run(names, cwd, screenshot=None):
        for name in names:
            commands = blocks[name]
            log_path = work / ('commands-' + name + '.log')
            if name in menu_names:
                from quick_reference_menu import verify_menu
                frame = verify_menu(name, commands, cwd=cwd, env=env, work=work,
                                    language=args.language, guide=guide.read_text())
                if args.capture_cli and name in images:
                    from capture_cli_session import capture
                    image = images[name]
                    capture('cat ' + shlex.quote(str(frame)), cwd=cwd, env=env,
                            log=work / (image + '.log'),
                            output=guide.parent / ('assets/quick-reference/' + image + '.png'),
                            work=work / image)
            elif screenshot:
                from capture_cli_session import capture
                capture(commands, cwd=cwd, env=env, log=log_path,
                        output=guide.parent / ('assets/quick-reference/' + screenshot + '.png'),
                        work=work / screenshot)
            else:
                with log_path.open('w') as log:
                    result = subprocess.run(['bash', '-euo', 'pipefail', '-c', commands], cwd=cwd, env=env,
                                            stdout=log, stderr=subprocess.STDOUT, timeout=180)
                if result.returncode:
                    raise RuntimeError(log_path.read_text()[-10000:])
            print('Passed:', name, flush=True)
    with daemon(build / 'bin/r2r_daemon', package_root, env, work / 'daemon-quickstart.log', quickstart=True):
        run(['quickstart-cli'], package_root)
    optional = {'execute-check', 'lint', 'contracts', 'reload', 'websocket-call', 'pre-package'}
    setup = [name for name in list(blocks)[:list(blocks).index('cli-status')]
             if name != 'quickstart-cli' and (not args.skip_optional or name not in optional)]
    run(setup, package_root)
    live = [name for name in ('cli-status', 'cli-finite', 'contracts', 'reload', 'sdk-call', 'sdk-event', 'websocket-call', 'pre-package')
            if name != 'quickstart-cli' and (not args.skip_optional or name not in optional)]
    with daemon(build / 'bin/r2r_daemon', app, env, work / 'daemon-development.log'):
        if args.capture_cli or args.capture_run:
            run(['cli-status'], package_root)
            run(['cli-finite'], package_root, 'cli-run')
            run(live[2:], package_root)
        else:
            run(live, package_root)
    run(['package', 'reinstall'], package_root)
    installed = package_root / 'projects/textlab-installed'
    with daemon(build / 'bin/r2r_daemon', installed, env, work / 'daemon-installed.log'):
        run(['installed-checks'], package_root)
    print('Guide verified:', work, flush=True)


if __name__ == '__main__':
    main()
