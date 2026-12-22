"""Real Daemon/Worker: scheduler debugging, durable launch identity and trace."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest
import uuid

from test_step_management_e2e import BUILD, port, wait
from r2r import DaemonClient, DaemonError, SessionClient, TaskClient

MOCK = '''import os, time
from pathlib import Path
import r2r
@r2r.primitive(name='R2R.Test.Debug',version='1.0.0',author='R2R',spec=dict(
    summary='debug admission probe',args=[],inputs=[dict(name='in',type='string',method='stream',required=False)],outputs=[dict(name='out',type='string',method='stream')],waits=[],emits=[],
    request_schema=dict(type='object',properties=dict(marker=dict(type='string',default=''),
        delay=dict(type='number',default=0))),
    result_channels=[dict(name='marker',type='string')]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        with Path(MARKER).open('a') as stream:stream.write(request['marker']+'\\n')
        self.logger.info('debug-log-'+request['marker'])
        output=self.get_output_stream('out') if request['marker']=='streaming' else None
        end=time.monotonic()+request['delay']
        while time.monotonic()<end and not context.cancelled():
            if output:output.write(request['marker'])
            time.sleep(.01)
        return dict(marker=request['marker'])
'''

class DebugE2E(unittest.TestCase):
    def test_debug_and_normal_execution(self):
        with tempfile.TemporaryDirectory(prefix='r2r-debug-') as tmp:
            root=Path(tmp);primitives=root/'primitives';primitives.mkdir()
            marker=root/'calls'
            (primitives/'R2R_Test_Debug.py').write_text('MARKER='+repr(str(marker))+'\n'+MOCK)
            manifest=dict(uuid='debug_'+uuid.uuid4().hex,morphology=dict(type='Generic'),capabilities=[dict(
                id='R2R.Test.Debug',implementations=[dict(name='python',driver='python',profiles=[dict(
                    name='default',quality=1.,costs=dict(latency=.01,energy=0,compute=.01))])])])
            (root/'manifest.json').write_text(json.dumps(manifest))
            (root/'tasks.json').write_text(json.dumps(dict(tasks=[])))
            config=dict(node=dict(manifest_path='manifest.json',log_level='warn'),
                network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',connect=[],listen_port=port()),visualization=dict(port=port())),
                tasks=dict(config_paths=['tasks.json'],journal_dir=str(root/'sessions')),
                extensions=dict(python_primitive_dir=str(primitives),worker_pool_size=3,worker_pool_min=3,worker_pool_max=3),
                collaboration=dict(bidding_window_ms=20,silent_threshold=0,safety=dict(min_battery_soc=0)),
                security=dict(local_auth=False),time_sync=dict(enabled=False),daemon=dict(socket_path=str(root/'daemon.sock')))
            (root/'node.json').write_text(json.dumps(config))
            env=dict(os.environ,R2R_STATE_FILE=str(root/'state.json'),XDG_STATE_HOME=str(root/'state'),XDG_CONFIG_HOME=str(root/'config'),R2R_WEBSOCKET_HOST='127.0.0.1')
            env['PYTHONHOME']=os.environ.get('R2R_TEST_PYTHON_HOME','/usr/local')
            for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):env.pop(key,None)
            with (root/'daemon.log').open('w') as log:
                daemon=subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
                try:
                    wait(lambda:(root/'daemon.sock').exists())
                    tasks=TaskClient(socket_path=str(root/'daemon.sock'));sessions=SessionClient(socket_path=str(root/'daemon.sock'))
                    wait(lambda:DaemonClient(socket_path=str(root/'daemon.sock')).call('list_primitives',dict(warm=True)))
                    def calls():return marker.read_text().splitlines() if marker.exists() else []
                    def node(ident,dependencies=None,delay=0):
                        value=dict(step_id=ident,action='R2R.Test.Debug',params=dict(marker=ident,delay=delay))
                        if dependencies is not None:value['depends_on']=dependencies
                        return value
                    def paused(sid):
                        return wait(lambda:(value if (value:=sessions.debug(sid))['state']=='PAUSED' else None))
                    def terminal(sid):return sessions.wait(sid,timeout=15,interval=.02)
                    plan=dict(id='debug_graph',graph_version=2,steps=[node('a'),node('b'),node('c',['a','b'])])
                    tasks.register(plan)
                    launch=tasks.run('debug_graph',debug=dict(start_paused=True,capture_inputs=True),run_request_id='durable_one')
                    sid=launch['session_id'];state=paused(sid)
                    wait(lambda:len(sessions.debug(sid)['ready'])==2)
                    time.sleep(.1);self.assertEqual(calls(),[])
                    snapshot=sessions.snapshot(sid)
                    self.assertEqual(snapshot['definition']['plan'],plan)
                    self.assertGreater(snapshot['cursor'],0)
                    sessions.step(sid,step_id='b')
                    wait(lambda:calls()==['b']);paused(sid)
                    self.assertEqual(calls(),['b'])
                    # A parked debug session must not consume the worker pool.
                    tasks.register(dict(id='normal',steps=[node('normal')]))
                    normal=tasks.run('normal')['session_id']
                    self.assertEqual(terminal(normal)['summary']['status'],'COMPLETED')
                    self.assertEqual(sessions.debug(normal)['enabled'],False)
                    sessions.step(sid,step_id='a');wait(lambda:'a' in calls());paused(sid)
                    self.assertNotIn('c',calls())
                    sessions.resume(sid);self.assertEqual(terminal(sid)['summary']['status'],'COMPLETED')
                    self.assertEqual(calls().count('c'),1)
                    receipt=tasks.lookup_run('durable_one');self.assertEqual(receipt['session_id'],sid)
                    duplicate=tasks.run('debug_graph',debug=dict(start_paused=True,capture_inputs=True),run_request_id='durable_one')
                    self.assertEqual(duplicate['session_id'],sid);self.assertTrue(duplicate['duplicate'])
                    with self.assertRaises(DaemonError):tasks.run('normal',run_request_id='durable_one')
                    logs=sessions.logs(sid,limit=1000)
                    self.assertTrue(any('debug-log-' in event['result'].get('message','') for event in logs['events']),logs)
                    whole=sessions.snapshot(sid,limit=1000)
                    collected={key:[] for key in ('steps','structure','details')}
                    offset=0
                    while True:
                        page=sessions.snapshot(sid,offset=offset,limit=1,expected_cursor=whole['cursor'])
                        for key in collected:
                            self.assertLessEqual(len(page[key]),1)
                            collected[key].extend(page[key])
                        if not page['has_more']:break
                        self.assertGreater(page['next_offset'],offset)
                        offset=page['next_offset']
                    for key in collected:
                        self.assertEqual(collected[key],whole[key])
                        self.assertEqual(len(collected[key]),whole['total_'+key])
                    trace=sessions.events(sid,limit=1000)
                    self.assertTrue(any(e['status']=='INPUT_RESOLVED' for e in trace['events']))
                    # Breakpoints are tested before effects, then continue crosses once.
                    tasks.register(dict(id='bp',graph_version=2,steps=[node('before'),node('hit',['before']),node('after',['hit'])]))
                    bp=tasks.run('bp',debug=dict(breakpoints=['hit']))['session_id']
                    state=paused(bp);self.assertEqual(state['breakpoint_hit'],'hit');self.assertNotIn('hit',calls())
                    sessions.step(bp);wait(lambda:'hit' in calls());paused(bp);self.assertNotIn('after',calls())
                    sessions.resume(bp);self.assertEqual(terminal(bp)['summary']['status'],'COMPLETED')
                    stream_plan=dict(id='stream_debug',steps=[dict(step_id='producer',action='R2R.Test.Debug',
                        params=dict(marker='streaming',delay=2),outputs={'out':'samples'}),dict(step_id='consumer',action='R2R.Test.Debug',params=dict(marker='sink',delay=2),inputs={'in':'samples'})])
                    tasks.register(stream_plan)
                    stream=tasks.run('stream_debug',debug={})['session_id']
                    wait(lambda:'streaming' in calls())
                    sample=sessions.stream_sample(stream,'producer','out',timeout_ms=1000)
                    self.assertTrue(sample['available'],sample)
                    data=sessions.artifact(sample['artifact_id'])
                    self.assertIn(b'streaming',bytes.fromhex(data['data']))
                    sessions.cancel(stream);terminal(stream)
                    # A composite expands while paused, without consuming the leaf
                    # step credit or charging debugger idle time to its deadline.
                    wrapped=dict(id='wrapped_debug',graph_version=2,services=dict(wrapped=dict(
                        timeout_ms=250,request_schema=dict(type='object',properties=dict(marker=dict(type='string')),required=['marker']),
                        result_channels=[dict(name='marker',type='string')],
                        steps=[dict(step_id='work',action='R2R.Test.Debug',params=dict(marker={'from':'request.marker'}))],
                        result=dict(marker={'from':'steps.work.result.marker'}))),steps=[
                            dict(step_id='call',service='wrapped',request=dict(marker='nested')),
                            node('nested_after',['call'])])
                    tasks.register(wrapped)
                    composite=tasks.run('wrapped_debug',debug=dict(start_paused=True,capture_inputs=True))['session_id']
                    wait(lambda:sessions.debug(composite)['ready'])
                    time.sleep(.4);self.assertNotIn('nested',calls())
                    sessions.step(composite);wait(lambda:'nested' in calls());paused(composite)
                    self.assertNotIn('nested_after',calls())
                    sessions.resume(composite)
                    self.assertEqual(terminal(composite)['summary']['status'],'COMPLETED')
                    # Pause drains an already admitted call before becoming PAUSED.
                    tasks.register(dict(id='drain',graph_version=2,steps=[node('slow',delay=.6),node('drained',['slow'])]))
                    draining=tasks.run('drain',debug={})['session_id'];wait(lambda:'slow' in calls())
                    self.assertEqual(sessions.pause(draining)['state'],'PAUSING')
                    paused(draining);self.assertNotIn('drained',calls())
                    sessions.cancel(draining);self.assertEqual(terminal(draining)['summary']['status'],'CANCELLED')
                    tasks.register(dict(id='restart_paused',steps=[node('never_after_restart')]))
                    historical=tasks.run('restart_paused',debug=dict(start_paused=True),run_request_id='restart_identity')['session_id']
                    paused(historical)
                    daemon.kill();daemon.wait(timeout=10)
                    daemon=subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
                    wait(lambda:daemon.poll() is None and sessions.list(limit=100))
                    wait(lambda:DaemonClient(socket_path=str(root/'daemon.sock')).call('status')['ready'])
                    receipt=tasks.lookup_run('restart_identity');self.assertEqual(receipt['session_id'],historical)
                    self.assertEqual(sessions.get(historical)['summary']['status'],'INTERRUPTED')
                    self.assertTrue(any(row['session_id']==historical for row in sessions.list(limit=100)['sessions']))
                    self.assertEqual(sessions.snapshot(historical)['definition']['plan']['id'],'restart_paused')
                    self.assertNotIn('never_after_restart',calls())

                except Exception:
                    print((root/'daemon.log').read_text()[-24000:]);raise
                finally:
                    daemon.terminate()
                    try:daemon.wait(timeout=15)
                    except subprocess.TimeoutExpired:daemon.kill();daemon.wait()

if __name__=='__main__':unittest.main()
