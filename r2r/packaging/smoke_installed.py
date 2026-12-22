#!/usr/bin/env python3
"""Run inside a freshly extracted, setup.sh-initialized ZIP on an isolated runner.

Use the package's ./venv/bin/python; no third-party Python packages are needed.
"""
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager

from r2r import SessionClient, TaskClient


@contextmanager
def service(command, log, env):
    with log.open('w') as output:
        child = subprocess.Popen(command, env=env, stdout=output, stderr=subprocess.STDOUT,
                                 start_new_session=True)
        try:
            yield child
        except Exception:
            print(log.read_text()[-5000:], file=sys.stderr)
            raise
        finally:
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGTERM)
                try:
                    child.wait(timeout=25)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()
                    raise
            if child.returncode not in (0, -signal.SIGTERM):
                raise RuntimeError(f'{command[0]} exited {child.returncode}')


def wait_until(check, child, timeout=60):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if child.poll() is not None:
            raise RuntimeError(f'service exited {child.returncode}')
        value = check()
        if value:
            return value
        time.sleep(.1)
    raise TimeoutError('packaged service did not become ready')


def main():
    pkg = Path.cwd()
    if Path(sys.prefix).resolve() != (pkg / 'venv').resolve():
        sys.exit('Run from the extracted package with ./venv/bin/python after ./setup.sh')
    cli = str(pkg / 'bin/r2r_cli')
    with tempfile.TemporaryDirectory(prefix='r2r-zip-') as tmp:
        root = Path(tmp)
        env = dict(os.environ, R2R_ZENOH_ISOLATED='1', R2R_STATE_FILE=str(root / 'state.json'),
                   XDG_STATE_HOME=str(root / 'state'), XDG_CONFIG_HOME=str(root / 'config'))
        env.pop('LD_LIBRARY_PATH', None)
        # An external venv directory checks that library lookup is independent of its depth.
        named_home = root / 'envs'
        version = f'{sys.version_info.major}.{sys.version_info.minor}'
        subprocess.run([cli, 'env', 'create', 'smoke', '--python', version,
                        '--venvs-dir', str(named_home)], env=env, check=True, timeout=120)
        subprocess.run([str(named_home / 'smoke/bin/python'), '-I', '-c', 'import ssl, sqlite3'],
                       env=env, check=True, timeout=30)
        print('named Python environment: executable from a custom directory', flush=True)
        sock = '/tmp/r2r_quickstart.sock'  # The published config; run in a fresh container.
        if Path(sock).exists():
            sys.exit('quickstart socket is in use; run the smoke test on an isolated runner')
        startup_env = dict(env, PYTHONHOME='/host/python-must-not-be-used',
                           PYTHONPATH='/host/site-packages-must-not-be-used',
                           PYTHONUSERBASE='/host/user-must-not-be-used', PYTHONPLATLIBDIR='lib64')
        for label, entry in [('direct', './bin/r2r_daemon'), ('wrapper', './run.sh')]:
            with service([entry, 'config/quickstart_single.yaml'], root / f'quickstart-{label}.log', startup_env) as daemon:
                tasks = TaskClient(socket_path=sock)
                sessions = SessionClient(socket_path=sock)

                def ready():
                    try:
                        return tasks.call('status').get('ready')
                    except (OSError, RuntimeError):
                        return False

                wait_until(ready, daemon)
                tag = sock.translate(str.maketrans('/@:.', '____'))
                credential = root / 'config/r2r' / ('token_' + tag)
                token = credential.read_text() if credential.exists() else None
                tasks = TaskClient(socket_path=sock, token=token)
                sessions = SessionClient(socket_path=sock, token=token)
                out = subprocess.check_output([cli, '--socket', sock, 'run', 'quickstart_add', '--wait'], env=env,
                                              text=True, timeout=60)
                sid = re.search(r'\bsess_[0-9a-f-]+', out).group()
                events = sessions.events(sid)['events']
                results = [event['result'] for event in events if event['step_id'] == 'add_node'
                           and event['status'] == 'COMPLETED']
                if sessions.wait(sid)['summary']['status'] != 'COMPLETED' or results != [{'sum': 5}]:
                    raise ValueError(f'unexpected quickstart result: {results}')
                print(f'{label}: quickstart_add result.sum = 5', flush=True)

        example = pkg / 'examples/comprehensive_reception'
        run = root / 'reception'
        log = root / 'reception.log'
        with service([sys.executable, str(example / 'run_demo.py'), '--port', '0', '--runtime-dir', str(run)],
                     log, env) as demo:
            match = wait_until(lambda: re.search(r'http://127\.0\.0\.1:\d+/v1/agents/frontdesk', log.read_text()), demo)
            token = subprocess.check_output([cli, 'interaction', 'token', 'reception_app', '--config',
                                             str(run / 'interaction.json')], env=env, text=True).strip()
            client_env = dict(env, R2R_APP_TOKEN=token, R2R_AGENT_URL=match.group())

            def client(*args):
                return json.loads(subprocess.check_output([sys.executable, str(example / 'client.py'), *args],
                                                          env=client_env, text=True, timeout=30))

            def session_ready():
                status = client('status')
                if status['terminal'] or status['state'] == 'UNKNOWN':
                    raise ValueError(f'reception failed to start: {status}')
                # Conversation arbitration can report IDLE while the task is active.
                return status['generation'] > 0 and status['state'] not in ('QUEUED', 'STARTING')

            wait_until(session_ready, demo)
            order = ('--message-id', 'offline-order', 'order', 'coffee')
            first, second = client(*order), client(*order)
            if not first['accepted'] or first['duplicate'] or not second['duplicate']:
                raise ValueError(f'unexpected order receipts: {first}, {second}')
            if not client('cancel')['accepted']:
                raise ValueError('reception cancellation was refused')
            print('comprehensive_reception: started, accepted order, deduplicated retry, accepted cancellation')


if __name__ == '__main__':
    main()
