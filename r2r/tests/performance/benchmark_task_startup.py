#!/usr/bin/env python3
"""End-to-end local task startup probe (not a ROS transport comparison).

One cold sample per daemon process, then N warm samples using its existing
Worker. The clock starts before inject_plan and stops when list_sessions first
observes a terminal session; this is an upper bound containing polling/RPC.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import re
import shutil
import socket
import statistics
import struct
import subprocess
import tempfile
import time
import uuid


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def worker_python_home(worker):
    """Match the embedded worker libpython, not the benchmark script interpreter."""
    linked = subprocess.check_output(['ldd', str(worker)], text=True)
    match = re.search(r'libpython(\d+\.\d+)\.so[^\s]*\s+=>\s+([^\s]+)', linked)
    if not match:
        raise RuntimeError('Cannot detect worker libpython; pass --python-home')
    interpreter = Path(match.group(2)).resolve().parent.parent / 'bin' / ('python' + match.group(1))
    if not interpreter.exists():
        interpreter = shutil.which('python' + match.group(1))
    if not interpreter:
        raise RuntimeError('Worker Python ' + match.group(1) + ' not installed; pass --python-home')
    return subprocess.check_output([interpreter, '-c', 'import sys; print(sys.prefix)'],
                                   text=True).strip()


def rpc(path, command, params=None):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(15)
        sock.connect(str(path))
        payload = json.dumps({'command': command, 'params': params or {}}).encode()
        sock.sendall(struct.pack('!I', len(payload)) + payload)
        def read(size):
            buf = bytearray()
            while len(buf) < size:
                part = sock.recv(size - len(buf))
                if not part:
                    raise RuntimeError('daemon disconnected during ' + command)
                buf.extend(part)
            return buf
        result = json.loads(read(struct.unpack('!I', read(4))[0]))
        if not result.get('success'):
            raise RuntimeError('%s: %s' % (command, result))
        return result.get('data') or {}


def await_value(fn, timeout=30):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        try:
            value = fn()
            if value:
                return value
        except (OSError, ConnectionError):
            pass
        time.sleep(.005)
    raise TimeoutError('daemon/task did not become ready within %ds' % timeout)


def session_list(sock):
    return rpc(sock, 'list_sessions', {'limit': 100})['sessions']


def measure(sock, run, category):
    old = {item['session_id'] for item in session_list(sock)}
    plan = {'type': 'graph', 'steps': [{'step_id': 'probe',
                                       'action': 'R2R.Test.Startup__benchmark',
                                       'params': {}}]}
    start = time.perf_counter_ns()
    rpc(sock, 'inject_plan', {'plan': plan})
    accepted = time.perf_counter_ns()
    result = await_value(lambda: next((item for item in session_list(sock)
                                       if item['session_id'] not in old and
                                       item['status'] not in ('RUNNING', 'PENDING', 'ACCEPTED', 'BIDDING')), None))
    observed = time.perf_counter_ns()
    if result['status'] != 'COMPLETED':
        raise RuntimeError('task failed: ' + str(result))
    report = rpc(sock, 'session_report', {'session_id': result['session_id']})
    events = report.get('events', [])
    completed = [event for event in events if event.get('step_id') == 'probe' and
                 event.get('status') == 'COMPLETED']
    if not completed:
        raise RuntimeError('no completed step event: ' + str(report))
    return {'run': run, 'category': category,
            'client_accept_ms': round((accepted - start) / 1e6, 3),
            'client_terminal_observed_ms': round((observed - start) / 1e6, 3),
            'journal_session_duration_ms': result.get('duration_ms'),
            'journal_step_runtime_ms': round((completed[0]['timestamp_us'] -
                next((event['timestamp_us'] for event in events if
                      event.get('step_id') == 'probe' and event.get('status') == 'RUNNING'),
                     completed[0]['timestamp_us'])) / 1000, 3),
            'session_id': result['session_id']}


def trial(args, index, records):
    build = args.build.resolve()
    with tempfile.TemporaryDirectory(prefix='r2r-startup-probe-') as dirname:
        root = Path(dirname)
        python_dir = root / 'python'
        python_dir.mkdir()
        (python_dir / 'R2R_Test_Startup__benchmark.py').write_text('''\
import os
import r2r
from r2r import R2RPrimitiveBase
@r2r.primitive(name='R2R.Test.Startup__benchmark', version='1.0.0', author='benchmark', spec={
 'summary':'startup probe','waits':[],'emits':[],'args':[],'inputs':[],'outputs':[]})
class UserPrimitive(R2RPrimitiveBase):
 def execute(self):
  return {'success':True,'data':{'pid':os.getpid()}}
''')
        uid = 'startup_bench_' + uuid.uuid4().hex
        (root / 'manifest.json').write_text(json.dumps({'uuid': uid,
            'morphology': {'type': 'Generic'}, 'capabilities': [
                {'id': 'R2R.Test.Startup__benchmark', 'implementations': [
                    {'name': 'default', 'profiles': [
                        {'name': 'default', 'quality': 1, 'costs':
                            {'latency': .01, 'energy': 0, 'compute': .01}}]}]}]}))
        (root / 'tasks.json').write_text('{"tasks": []}')
        sock = root / 'daemon.sock'
        config = {
            'node': {'manifest_path': 'manifest.json', 'log_level': 'warn'},
            'network': {'interface_ip': '127.0.0.1', 'zenoh': {'mode': 'peer',
                        'connect': [], 'listen_port': port()},
                        'visualization': {'port': port()}},
            'tasks': {'config_path': 'tasks.json', 'journal_dir': str(root / 'sessions')},
            'extensions': {'python_primitive_dir': str(python_dir), 'worker_pool_size': 1,
                           'worker_pool_min': 1, 'worker_pool_max': 1},
            'collaboration': {'bidding_window_ms': 100, 'silent_threshold': 0,
                              'safety': {'min_battery_soc': 0}},
            'time_sync': {'enabled': False}, 'daemon': {'socket_path': str(sock)}}
        conf = root / 'node.json'
        conf.write_text(json.dumps(config))
        env = dict(os.environ, LD_LIBRARY_PATH=str(build / 'lib') + ':' +
                   os.environ.get('LD_LIBRARY_PATH', ''), R2R_STATE_FILE=str(root / 'state.json'),
                   XDG_STATE_HOME=str(root / 'state'), XDG_CONFIG_HOME=str(root / 'config'),
                   R2R_WEBSOCKET_HOST='127.0.0.1')
        env['PYTHONHOME'] = args.python_home or worker_python_home(build / 'bin/r2r_worker')
        for key in ('R2R_DAEMON_TOKEN', 'R2R_PROCESS_POOL_SIZE', 'R2R_WORKER_COUNT', 'R2R_WORKER_BIN'):
            env.pop(key, None)
        with (root / 'daemon.log').open('w+') as log:
            daemon = subprocess.Popen([str(build / 'bin/r2r_daemon'), str(conf)],
                                      env=env, stdout=log, stderr=log)
            try:
                await_value(lambda: sock.exists())
                await_value(lambda: any(p['id'] == 'R2R.Test.Startup__benchmark'
                                        for p in rpc(sock, 'list_primitives')['primitives']))
                for run in range(args.hot + 1):
                    category = 'cold_first_task' if run == 0 else 'warm_reused_worker'
                    record = measure(sock, index, category)
                    records.append(record)
                    print(json.dumps(record), flush=True)
            except Exception:
                log.flush()
                print('daemon log (tail):\n' + (root / 'daemon.log').read_text()[-12000:])
                raise
            finally:
                daemon.terminate()
                try:
                    daemon.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    daemon.kill()
                    daemon.wait()


def main(args):
    if args.cold < 1 or args.hot < 0:
        raise ValueError('cold must be >=1 and hot >=0')
    records = []
    for i in range(args.cold):
        trial(args, i, records)
    summary = {category: {'n': len(items),
                          'median_terminal_observed_ms': round(statistics.median(items), 3)}
               for category in ('cold_first_task', 'warm_reused_worker')
               if (items := [r['client_terminal_observed_ms'] for r in records
                            if r['category'] == category])}
    output = {'protocol': 'inject_plan -> list_sessions terminal (includes 5ms polling and RPC)',
              'conditions': {'build': str(args.build.resolve()), 'host': platform.platform(),
                             'cold_daemons': args.cold, 'hot_per_daemon': args.hot,
                             'affinity': sorted(os.sched_getaffinity(0)),
                             'worker_pool_size': 1,
                             'python_home': args.python_home or worker_python_home(
                                 args.build.resolve() / 'bin/r2r_worker')},
              'summary': summary, 'runs': records}
    args.out.write_text(json.dumps(output, indent=2) + '\n')
    print('saved', args.out, json.dumps(summary), flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--cold', type=int, default=3)
    parser.add_argument('--hot', type=int, default=5)
    parser.add_argument('--python-home', default=None, help='override detected embedded Worker Python prefix')
    main(parser.parse_args())
