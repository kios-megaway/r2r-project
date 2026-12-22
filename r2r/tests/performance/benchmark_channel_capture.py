#!/usr/bin/env python3
"""Compare ordinary, debug-idle and active two-channel SHM capture execution."""
import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'python_sdk'))
from r2r import DaemonClient, SessionClient, TaskClient
from benchmark_task_startup import port, worker_python_home

PRIMITIVE = '''import hashlib, time
import r2r
@r2r.primitive(name='R2R.Test.CaptureBench',version='1.0.0',author='tests',spec=dict(summary='capture benchmark',args=[],
 inputs=[dict(name='in',type='bytes',method='stream')],outputs=[dict(name='out',type='bytes',method='stream')],waits=[],emits=[]))
class UserPrimitive(r2r.R2RPrimitiveBase):
 def serve(self, request, context):
  output=self.get_output_stream('out'); payload=b'x'*4096
  start=time.perf_counter_ns()
  for _ in range(400):
   hashlib.pbkdf2_hmac('sha256',b'x',b'y',2000)
   output.write(payload)
  return dict(elapsed_ms=(time.perf_counter_ns()-start)/1e6)
'''

def wait(fn, timeout=30):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        try:
            value=fn()
            if value:return value
        except (OSError, RuntimeError):pass
        time.sleep(.01)
    raise TimeoutError('benchmark condition timed out')

def main(args):
    build=args.build.resolve()
    with tempfile.TemporaryDirectory(prefix='r2r-capture-bench-') as tmp:
        root=Path(tmp); (root/'primitives').mkdir(); (root/'primitives/R2R_Test_CaptureBench.py').write_text(PRIMITIVE)
        (root/'manifest.json').write_text(json.dumps(dict(uuid='capture_bench_'+os.urandom(6).hex(),morphology=dict(type='Generic'),capabilities=[dict(
            id='R2R.Test.CaptureBench',implementations=[dict(name='python',driver='python',profiles=[dict(name='default',quality=1,costs=dict(latency=.01,energy=0,compute=.01))])])])))
        (root/'tasks.json').write_text('{"tasks":[]}')
        config=dict(node=dict(manifest_path='manifest.json',log_level='warn'),network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',connect=[],listen_port=port()),visualization=dict(port=port())),
            tasks=dict(config_paths=['tasks.json'],journal_dir=str(root/'sessions')),extensions=dict(python_primitive_dir=str(root/'primitives'),worker_pool_size=2,worker_pool_min=2,worker_pool_max=2),
            collaboration=dict(bidding_window_ms=20,silent_threshold=0,safety=dict(min_battery_soc=0)),security=dict(local_auth=False),time_sync=dict(enabled=False),daemon=dict(socket_path=str(root/'daemon.sock')))
        (root/'node.json').write_text(json.dumps(config))
        env=dict(os.environ,PYTHONHOME=args.python_home or worker_python_home(build/'bin/r2r_worker'),R2R_STATE_FILE=str(root/'state.json'),XDG_STATE_HOME=str(root/'state'),XDG_CONFIG_HOME=str(root/'config'),R2R_WEBSOCKET_HOST='127.0.0.1')
        for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):env.pop(key,None)
        with (root/'daemon.log').open('w') as log:
            daemon=subprocess.Popen([str(build/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
            try:
                wait(lambda:(root/'daemon.sock').exists()); client=DaemonClient(socket_path=str(root/'daemon.sock')); sessions=SessionClient(socket_path=str(root/'daemon.sock'),timeout=30); tasks=TaskClient(socket_path=str(root/'daemon.sock'))
                wait(lambda:client.call('list_primitives',dict(warm=True)))
                steps=[dict(step_id=step,action='R2R.Test.CaptureBench',inputs={'in':other},outputs={'out':step}) for step,other in [('a','b'),('b','a')]]
                tasks.register(dict(id='capture_bench',steps=steps))
                results={mode:[] for mode in ('normal','debug_idle','capture')}
                for iteration in range(args.samples+2):
                    for mode in (('normal','debug_idle','capture') if iteration%2==0 else ('capture','debug_idle','normal')):
                        sid=tasks.run('capture_bench',**({} if mode=='normal' else dict(debug={'start_paused':True})))['session_id']
                        cid=None
                        if mode!='normal':
                            wait(lambda:len(sessions.debug(sid)['ready'])==2)
                            if mode=='capture':cid=sessions.capture_start(sid,[dict(step_id=s,port='out') for s in ('a','b')],duration_ms=10000,max_hz=30)['capture_id']
                        before=time.perf_counter()
                        if mode!='normal':sessions.resume(sid)
                        report=sessions.wait(sid,timeout=30,interval=.005)
                        if report['summary']['status']!='COMPLETED':raise RuntimeError(report)
                        report=sessions.get(sid,include_events=True)
                        elapsed=[(event['result'].get('data') or event['result'])['elapsed_ms'] for event in report['events'] if event['status']=='COMPLETED' and event.get('step_id') in ('a','b')]
                        frames=None
                        if cid:
                            frames=sessions.capture_stop(cid)['frames']; sessions.capture_delete(cid)
                        if iteration>=2:results[mode].append(dict(primitive_ms=statistics.median(elapsed),observed_ms=(time.perf_counter()-before)*1000,frames=frames))
                summary={mode:dict(samples=len(rows),primitive_median_ms=statistics.median(r['primitive_ms'] for r in rows),observed_median_ms=statistics.median(r['observed_ms'] for r in rows),frames=[r['frames'] for r in rows]) for mode,rows in results.items()}
                print(json.dumps(dict(benchmark='r2r.channel_capture',summary=summary,raw=results),indent=2))
            finally:
                daemon.terminate()
                try:daemon.wait(timeout=10)
                except subprocess.TimeoutExpired:daemon.kill();daemon.wait()
if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--build',type=Path,default=ROOT/'build-e2e');p.add_argument('--samples',type=int,default=12);p.add_argument('--python-home');main(p.parse_args())
