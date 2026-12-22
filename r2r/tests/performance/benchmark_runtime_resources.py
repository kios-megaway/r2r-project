#!/usr/bin/env python3
"""Isolated Daemon/Worker integration and resource monitoring overhead probe."""
import argparse
import json
import time
import os
import subprocess
import tempfile
import threading
import statistics
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
from benchmark_task_startup import rpc, port, await_value, worker_python_home
PRIM = '''import r2r, os, time, hashlib
from r2r import R2RPrimitiveBase
@r2r.primitive(name="R2R.Test.Resources",version="1.0.0",author="tests",spec={"summary":"resource probe","args":[{"name":"iterations","type":"int","default":300000}],"inputs":[],"outputs":[],"waits":[],"emits":[]})
class UserPrimitive(R2RPrimitiveBase):
 def execute(self):
  buf=bytearray(16*1024*1024)
  start=time.perf_counter()
  hashlib.pbkdf2_hmac('sha256',b'x',b'y',int(self.params.get('iterations',300000)))
  return {'success':True,'data':{'pid':os.getpid(),'elapsed_ms':(time.perf_counter()-start)*1000}}
'''

def main(args):
    build = args.build.resolve()
    with tempfile.TemporaryDirectory(prefix='r2r-resource-e2e-') as temp:
        root = Path(temp)
        (root / 'python').mkdir()
        (root / 'python/R2R_Test_Resources.py').write_text(PRIM)
        uid = 'resource_e2e_' + os.urandom(6).hex()
        (root / 'manifest.json').write_text(json.dumps({'uuid': uid, 'morphology': {'type': 'Generic'}, 'capabilities': [{'id': 'R2R.Test.Resources', 'implementations': [{'name': 'default', 'profiles': [{'name': 'default', 'quality': 1, 'costs': {'latency': 0.01, 'energy': 0, 'compute': 0.01}}]}]}]}))
        (root / 'tasks.json').write_text('{"tasks":[]}')
        sock = root / 'daemon.sock'
        wsport = port()
        config = {'node': {'manifest_path': 'manifest.json', 'log_level': 'warn'}, 'network': {'interface_ip': '127.0.0.1', 'zenoh': {'mode': 'peer', 'connect': [], 'listen_port': port()}, 'visualization': {'port': wsport}}, 'tasks': {'config_path': 'tasks.json', 'journal_dir': str(root / 'sessions')}, 'extensions': {'python_primitive_dir': str(root / 'python'), 'worker_pool_size': 1, 'worker_pool_min': 1, 'worker_pool_max': 1}, 'collaboration': {'bidding_window_ms': 100, 'silent_threshold': 0, 'safety': {'min_battery_soc': 0}}, 'time_sync': {'enabled': False}, 'daemon': {'socket_path': str(sock)}}
        (root / 'node.json').write_text(json.dumps(config))
        env = dict(os.environ, PYTHONHOME=worker_python_home(build / 'bin/r2r_worker'), LD_LIBRARY_PATH=str(build / 'lib') + ':' + os.environ.get('LD_LIBRARY_PATH', ''), R2R_STATE_FILE=str(root / 'state.json'), XDG_STATE_HOME=str(root / 'state'), XDG_CONFIG_HOME=str(root / 'config'), R2R_WEBSOCKET_HOST='127.0.0.1')
        for key in ('R2R_DAEMON_TOKEN', 'R2R_PROCESS_POOL_SIZE', 'R2R_WORKER_COUNT', 'R2R_WORKER_BIN'):
            env.pop(key, None)
        log = (root / 'daemon.log').open('w+')
        daemon = subprocess.Popen([str(build / 'bin/r2r_daemon'), str(root / 'node.json')], env=env, stdout=log, stderr=log)
        try:
            await_value(lambda: sock.exists())
            await_value(lambda: any((p['id'] == 'R2R.Test.Resources' for p in rpc(sock, 'list_primitives')['primitives'])))
            starts = {}

            def run(iterations=300000):
                started = time.perf_counter()
                before = {s['session_id'] for s in rpc(sock, 'list_sessions', {'limit': 100})['sessions']}
                rpc(sock, 'inject_plan', {'plan': {'type': 'graph', 'steps': [{'step_id': 'measure', 'action': 'R2R.Test.Resources', 'params': {'iterations': iterations}}]}})
                sid = await_value(lambda: next((s['session_id'] for s in rpc(sock, 'list_sessions', {'limit': 100})['sessions'] if s['session_id'] not in before), None))
                starts[sid] = started
                return sid

            def finish(sid):
                done = await_value(lambda: next((s for s in rpc(sock, 'list_sessions', {'limit': 100})['sessions'] if s['session_id'] == sid and s['status'] not in ('RUNNING', 'PENDING', 'ACCEPTED', 'BIDDING')), None))
                assert done['status'] == 'COMPLETED', done
                report = rpc(sock, 'session_report', {'session_id': sid})
                ev = [e for e in report['events'] if e.get('step_id') == 'measure' and e.get('status') == 'COMPLETED'][-1]
                primitive_ms = ev['result']['data']['elapsed_ms'] if 'data' in ev['result'] else ev['result']['elapsed_ms']
                return (primitive_ms, (time.perf_counter() - starts[sid]) * 1000)
            for _ in range(2):
                finish(run())
            first = rpc(sock, 'resource_snapshot')
            assert first['sequence'] == 1, first
            assert first['daemon']['resources']['available'], first
            sid = run(14000000)
            time.sleep(1.1)
            busy = rpc(sock, 'resource_snapshot', {'session_id': sid})
            assert len(busy['workers']) == 1, busy
            worker = busy['workers'][0]
            assert worker['step_id'] == 'measure' and worker['busy'], busy
            assert worker['resources']['rss_bytes'] > 16 * 1048576, busy
            time.sleep(1.1)
            sample = rpc(sock, 'resource_snapshot', {'session_id': sid})
            assert sample['workers'][0]['resources']['cpu_percent'] > 0, sample
            assert sample['steps'][0]['resource_scope'] == 'worker_process', sample
            result = subprocess.run([str(build / 'bin/r2r_cli'), '--socket', str(sock), '--json', 'top', '--once'], env=env, capture_output=True, text=True, timeout=10)
            assert result.returncode == 0, result.stderr + result.stdout
            assert json.loads(result.stdout)['data']['schema_version'] == 'r2r.runtime.resources.v1', result.stdout
            finish(sid)
            measures = {'off': [], 'on': []}
            wall = {'off': [], 'on': []}
            collections = []
            stop = threading.Event()

            monitor_errors = []

            def monitor():
                try:
                    while not stop.is_set():
                        data = rpc(sock, 'resource_snapshot')
                        if not data['cached']:
                            collections.append(data['collection_us'])
                        stop.wait(0.1)
                except Exception as exc:
                    monitor_errors.append(exc)
            for enabled in [False, True, True, False]:
                stop.clear()
                thread = threading.Thread(target=monitor) if enabled else None
                if thread:
                    thread.start()
                try:
                    for _ in range(args.samples):
                        primitive_ms, wall_ms = finish(run(1000000))
                        measures['on' if enabled else 'off'].append(primitive_ms)
                        wall['on' if enabled else 'off'].append(wall_ms)
                finally:
                    stop.set()
                    if thread:
                        thread.join()
                if monitor_errors:
                    raise monitor_errors[0]
            assert collections
            print(json.dumps({'worker_cpu_percent': sample['workers'][0]['resources']['cpu_percent'], 'rss_bytes': sample['workers'][0]['resources']['rss_bytes'], 'collection_us': sample['collection_us'], 'gpu_status': sample.get('gpu_status'), 'off_ms': measures['off'], 'on_ms': measures['on'], 'off_median_ms': statistics.median(measures['off']), 'on_median_ms': statistics.median(measures['on']), 'active_collection_us': collections, 'off_wall_median_ms': statistics.median(wall['off']), 'on_wall_median_ms': statistics.median(wall['on'])}, indent=2))
        except BaseException:
            log.flush()
            print((root / 'daemon.log').read_text()[-12000:])
            raise
        finally:
            daemon.terminate()
            try:
                daemon.wait(timeout=10)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait()
if __name__ == '__main__':
    parser = argparse.ArgumentParser(description='Real Worker resource attribution and on/off execution overhead probe')
    parser.add_argument('--build', type=Path, default=ROOT / 'build-e2e')
    parser.add_argument('--samples', type=int, default=8)
    args = parser.parse_args()
    if args.samples < 1:
        parser.error('--samples must be positive')
    main(args)
