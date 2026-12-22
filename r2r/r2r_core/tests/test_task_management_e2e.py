"""Task selection and definition edits on one live Daemon/Worker pool."""
import json
import base64
import socket
import struct
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
import uuid

from test_step_management_e2e import ROOT, BUILD, port, wait
from r2r import DaemonClient, TaskClient, SessionClient, CapabilityClient, StepManagementError


class WebSocket:
    """Minimal test-only WebSocket framing; no optional TLS/client dependencies."""
    def __init__(self, port):
        self.socket=socket.create_connection(('127.0.0.1',port),timeout=5)
        key=base64.b64encode(os.urandom(16)).decode()
        self.socket.sendall(('GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n'
            'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
            'Sec-WebSocket-Protocol: r2r-protocol\r\nSec-WebSocket-Key: '+key+'\r\n\r\n').encode())
        header=b''
        while not header.endswith(b'\r\n\r\n'):header+=self.socket.recv(1)
        if b'101' not in header.split(b'\r\n')[0]:raise AssertionError(header)

    def read(self,size):
        data=b''
        while len(data)<size:
            chunk=self.socket.recv(size-len(data))
            if not chunk:raise EOFError()
            data+=chunk
        return data

    def receive(self):
        first,length=self.read(2)
        if first!=0x81:raise AssertionError(first)
        size=length&127
        if size==126:size=struct.unpack('!H',self.read(2))[0]
        elif size==127:size=struct.unpack('!Q',self.read(8))[0]
        return json.loads(self.read(size))

    def call(self,command,params):
        correlation=uuid.uuid4().hex
        body=json.dumps(dict(command=command,params=params,request_id=correlation)).encode()
        mask=os.urandom(4)
        length=bytes([128+len(body)]) if len(body)<126 else b'\xfe'+struct.pack('!H',len(body))
        self.socket.sendall(b'\x81'+length+mask+bytes(value^mask[i%4] for i,value in enumerate(body)))
        while True:
            response=self.receive()
            if response.get('request_id')==correlation:return response


class TaskManagementE2E(unittest.TestCase):
    def test_multiple_tasks_hot_edits_and_selection_without_worker_restart(self):
        with tempfile.TemporaryDirectory(prefix='r2r-tasks-api-') as tmp:
            root=Path(tmp);primitives=root/'primitives';primitives.mkdir()
            (primitives/'R2R_Test_TaskMock.py').write_text('''import json, os, time
import r2r
@r2r.primitive(name='R2R.Test.TaskMock',version='1.0.0',author='R2R',spec=dict(
    summary='task lifecycle mock',args=[],inputs=[],outputs=[],waits=[],emits=[],
    request_schema=dict(type='object',additionalProperties=False,properties=dict(
        marker=dict(type='string',default='default'),hold=dict(type='boolean',default=False),
        report=dict(type='string',default=''),
        camera_ids=dict(type='array',items=dict(type='integer'),default=[]))),
    result_channels=[dict(name='marker',type='string'),dict(name='pid',type='int'),
                     dict(name='camera_ids',type='array')]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        def record(phase):
            if request['report']:
                with open(request['report'],'a') as file:
                    file.write(json.dumps(dict(marker=request['marker'],phase=phase,pid=os.getpid()))+'\\n')
        record('started')
        self.logger.info('developer-api-log-'+request['marker'])
        while request['hold'] and not context.cancelled():time.sleep(.02)
        record('stopped')
        return dict(marker=request['marker'],pid=os.getpid(),camera_ids=request['camera_ids'])
''')
            port_primitive = """import r2r
@r2r.primitive(name={name!r}, version='1.0.0', author='R2R', spec=dict(
    summary='input contract mock', args=[], inputs=[{port!r}], outputs=[], waits=[], emits=[]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        return self.create_result()
"""
            for name, port_spec in (
                ('R2R.Test.UntypedInput', {'name': 'camera'}),
                ('R2R.Test.RequiredInput', {'name': 'camera', 'type': 'r2r_msgs/msg/Bytes'}),
            ):
                (primitives / (name.replace('.', '_') + '.py')).write_text(
                    port_primitive.format(name=name, port=port_spec))
            def plan(ident,marker,hold=False):
                return dict(id=ident,name='显示名称 '+marker,steps=[dict(step_id='run',action='R2R.Test.TaskMock',
                    params=dict(marker=marker,hold=hold,report=str(root/'calls.jsonl')))])
            first=root/'first.json';second=root/'second.json'
            first.write_text(json.dumps(dict(tasks=[plan('reception','original',True)])))
            second.write_text(json.dumps(dict(tasks=[plan('patrol','patrol')])))
            (root/'manifest.json').write_text(json.dumps(dict(uuid='tasks_'+uuid.uuid4().hex,morphology=dict(type='Generic'),
                capabilities=[dict(id='R2R.Test.TaskMock',implementations=[dict(name='python',driver='python',profiles=[dict(
                    name='default',quality=1.,costs=dict(latency=.01,energy=0,compute=.01))])])])))
            config=dict(node=dict(manifest_path='manifest.json',log_level='warn'),
                network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',connect=[],listen_port=port()),visualization=dict(port=port())),
                tasks=dict(config_paths=['first.json','second.json'],journal_dir=str(root/'sessions')),
                extensions=dict(python_primitive_dir=str(primitives),worker_pool_size=3,worker_pool_min=3,worker_pool_max=3),
                collaboration=dict(bidding_window_ms=30,silent_threshold=0,safety=dict(min_battery_soc=0)),
                security=dict(local_auth=True),time_sync=dict(enabled=False),daemon=dict(socket_path=str(root/'daemon.sock')))
            (root/'node.json').write_text(json.dumps(config))
            env=dict(os.environ,R2R_STATE_FILE=str(root/'state.json'),XDG_STATE_HOME=str(root/'state'),
                XDG_CONFIG_HOME=str(root/'config'),R2R_WEBSOCKET_HOST='127.0.0.1')
            for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):env.pop(key,None)
            env['PYTHONHOME']=os.environ.get('R2R_TEST_PYTHON_HOME','/usr/local')
            with (root/'daemon.log').open('w') as log:
                daemon=subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
                try:
                    wait(lambda:(root/'daemon.sock').exists())
                    token_path=wait(lambda:next((root/'config/r2r').glob('token_*'),None) if (root/'config/r2r').exists() else None)
                    token=token_path.read_text()
                    connection=dict(socket_path=str(root/'daemon.sock'),token=token)
                    tasks=TaskClient(**connection);api=DaemonClient(**connection)
                    sessions=SessionClient(**connection);capabilities=CapabilityClient(**connection)
                    for command in ('task_list','task_register','task_run','task_reload','session_events','session_inspect','session_report','list_sessions','list_primitives','describe_primitive','validate_plan','task_devices'):
                        with self.assertRaises(StepManagementError) as error:DaemonClient(socket_path=connection['socket_path']).call(command)
                        self.assertEqual(error.exception.response['code'],'UNAUTHORIZED')
                    self.assertTrue(tasks.validate(plan('check','check'))['valid'])
                    for name, code, field in (
                        ('R2R.Test.UntypedInput', 'invalid-primitive-spec', 'action'),
                        ('R2R.Test.RequiredInput', 'missing-required-input', 'inputs.camera'),
                    ):
                        invalid = dict(id='invalid_ports', steps=[dict(step_id='capture', action=name)])
                        validation = tasks.validate(invalid)
                        self.assertFalse(validation['valid'])
                        self.assertEqual(validation['issues'][0]['code'], code)
                        self.assertEqual(validation['issues'][0]['field'], field)
                        if code == 'invalid-primitive-spec':
                            self.assertIn('inputs[0].type', validation['issues'][0]['message'])
                            locked_step = dict(invalid['steps'][0], requires={'version': '0.1.0'})
                            locked_validation = tasks.validate(dict(invalid, steps=[locked_step]))
                            self.assertEqual(locked_validation['issues'][0]['code'], code)
                        with self.assertRaises(StepManagementError) as error:
                            tasks.register(invalid)
                        self.assertEqual(error.exception.code, 'INVALID_PLAN')
                    self.assertFalse(tasks.validate(dict(steps=[dict(step_id='broken',action='R2R.Missing.Primitive')]))['valid'])
                    self.assertTrue(any(item['id']=='R2R.Test.TaskMock' for item in capabilities.primitives()['primitives']))
                    self.assertTrue(capabilities.describe('R2R.Test.TaskMock')['supports_service'])
                    with self.assertRaises(StepManagementError) as error:
                        capabilities.describe('R2R.Test.UntypedInput')
                    self.assertEqual(error.exception.code, 'INVALID_PRIMITIVE_SPEC')
                    self.assertIn('inputs[0].type', str(error.exception))
                    with self.assertRaises(StepManagementError) as error:capabilities.describe('R2R.Missing.Primitive')
                    self.assertEqual(error.exception.code,'PRIMITIVE_NOT_FOUND')
                    initial=wait(lambda:(value if len((value:=tasks.list())['tasks'])==2 else None))
                    self.assertEqual([t['id'] for t in initial['tasks']],['patrol','reception'])
                    self.assertEqual(api.call('list_tasks'),['patrol','reception'])
                    self.assertEqual(len(initial['sources']),2)
                    # An unauthenticated observer cannot receive private log events.
                    observer=WebSocket(config['network']['visualization']['port'])
                    receiver=WebSocket(config['network']['visualization']['port'])
                    try:
                        self.assertTrue(observer.call('status',{})['success'])
                        self.assertTrue(receiver.call('status',{'__token':token})['success'])
                        running=tasks.run('reception')['session_id']
                        def received_log():
                            frame=receiver.receive()
                            return frame if frame.get('event')=='task_log' and 'developer-api-log-original' in frame.get('data',{}).get('message','') else None
                        self.assertTrue(wait(received_log))
                        observer.socket.settimeout(.2)
                        with self.assertRaises(socket.timeout):observer.receive()
                        # Each command is still authorized separately, even on a trusted log connection.
                        denied=receiver.call('session_events',{'session_id':running})
                        self.assertFalse(denied['success']);self.assertEqual(denied['error']['code'],'UNAUTHORIZED')
                        allowed=receiver.call('session_events',{'session_id':running,'__token':token})
                        self.assertTrue(allowed['success']);self.assertIn('next_cursor',allowed['data'])
                    finally:
                        observer.socket.close();receiver.socket.close()
                    def records():
                        return [json.loads(line) for line in (root/'calls.jsonl').read_text().splitlines()] if (root/'calls.jsonl').exists() else []
                    wait(lambda:any(row['marker']=='original' and row['phase']=='started' for row in records()))
                    def report(sid):return api.call('session_report',dict(session_id=sid))
                    def completed(sid):return wait(lambda:(value if (value:=report(sid))['summary']['status']!='RUNNING' else None))
                    def result(sid):
                        value=completed(sid);self.assertEqual(value['summary']['status'],'COMPLETED',value)
                        return next(e['result'] for e in value['events'] if e['step_id']=='run' and e['status']=='COMPLETED')
                    patrol=tasks.run('patrol')
                    self.assertEqual(result(patrol['session_id'])['marker'],'patrol')
                    self.assertEqual(sessions.wait(patrol['session_id'])['summary']['status'],'COMPLETED')
                    self.assertFalse(sessions.inspect(patrol['session_id'])['live'])
                    cursors=[];cursor=0
                    while True:
                        page=sessions.events(patrol['session_id'],after=cursor,limit=2)
                        self.assertFalse(page['gap']);cursors.extend(e['journal_cursor'] for e in page['events'])
                        cursor=page['next_cursor']
                        if not page['has_more']:break
                    self.assertEqual(cursors,list(range(1,cursor+1)))
                    self.assertEqual(len(cursors),len(sessions.get(patrol['session_id'],include_events=True)['events']))
                    self.assertTrue(list(sessions.watch(patrol['session_id'],timeout=5)))
                    self.assertTrue(sessions.steps(running)['steps'])
                    for params in (dict(after=-1),dict(limit=0),dict(limit=1001),dict(after=cursor+1),dict(after='bad')):
                        with self.assertRaises(StepManagementError) as error:api.call('session_events',dict(session_id=patrol['session_id'],**params))
                        self.assertEqual(error.exception.code,'INVALID_ARGUMENT')
                    with self.assertRaises(TimeoutError):sessions.wait(running,timeout=0)
                    self.assertEqual(sessions.get(running)['summary']['status'],'RUNNING')
                    with self.assertRaises(StepManagementError) as error:sessions.events('missing')
                    self.assertEqual(error.exception.code,'SESSION_NOT_FOUND')
                    self.assertEqual(report(running)['summary']['status'],'RUNNING')
                    self.assertEqual(result(tasks.run('patrol',params=dict(marker='override'))['session_id'])['marker'],'override')
                    for camera_ids in ([0], [0, 2, 4]):
                        session = tasks.run('patrol', params={'camera_ids': camera_ids})['session_id']
                        self.assertEqual(result(session)['camera_ids'], camera_ids)
                    first.write_text(json.dumps(dict(tasks=[plan('reception','updated',True)])))
                    reloaded=tasks.reload()
                    self.assertEqual(tasks.get('reception')['task']['plan']['name'],'显示名称 updated')
                    self.assertFalse(any(row['marker']=='updated' for row in records()))
                    self.assertEqual(report(running)['summary']['status'],'RUNNING')
                    with self.assertRaises(StepManagementError) as error:tasks.remove('patrol',expected=initial)
                    self.assertEqual(error.exception.response['code'],'REVISION_CONFLICT')
                    before=tasks.list();second.write_text('{bad json')
                    with self.assertRaises(StepManagementError):tasks.reload()
                    self.assertEqual(tasks.list(),before)
                    second.write_text(json.dumps(dict(tasks=[plan('patrol','patrol-v2')])))
                    tasks.reload()
                    self.assertEqual(result(tasks.run('patrol')['session_id'])['marker'],'patrol-v2')
                    # The same launch API handles service compositions too.
                    service_plan=dict(id='service_call',services=dict(model=dict(primitive='R2R.Test.TaskMock')),
                        steps=[dict(step_id='invoke',service='model',request=dict(marker='service-mode'))])
                    tasks.register(service_plan)
                    service_session=tasks.run('service_call')['session_id']
                    service_result=completed(service_session)
                    self.assertEqual(service_result['summary']['status'],'COMPLETED',service_result)
                    self.assertTrue(any(e.get('step_id')=='invoke' and e['status']=='COMPLETED' and e['result']['marker']=='service-mode' for e in service_result['events']))
                    # Inline creation, automatic UUID, update, deletion, and returned run identity.
                    inline=plan('temporary','inline');inline.pop('id')
                    registered=tasks.register(inline);ident=registered['task']['id'];uuid.UUID(ident)
                    self.assertNotIn('id',inline)
                    self.assertEqual(result(tasks.run(ident)['session_id'])['marker'],'inline')
                    changed=plan(ident,'inline-v2');tasks.register(changed)
                    self.assertEqual(result(tasks.run(ident)['session_id'])['marker'],'inline-v2')
                    tasks.remove(ident)
                    with self.assertRaises(StepManagementError) as error:tasks.run(ident)
                    self.assertEqual(error.exception.response['code'],'TASK_NOT_FOUND')
                    with self.assertRaises(StepManagementError) as error:api.call('execute_task',dict(task_name='missing'))
                    self.assertEqual(error.exception.response['code'],'TASK_NOT_FOUND')
                    # A dedicated task directory can be added while the SDK is running.
                    folder=root/'extra';folder.mkdir()
                    (folder/'delivery.json').write_text(json.dumps(plan('delivery','delivery')))
                    tasks.load(folder)
                    self.assertEqual(result(tasks.run('delivery')['session_id'])['marker'],'delivery')
                    tasks.remove('reception')
                    self.assertEqual(report(running)['summary']['status'],'RUNNING')
                    sessions.cancel(running);sessions.wait(running,timeout=10)
                    wait(lambda:any(row['marker']=='original' and row['phase']=='stopped' for row in records()))
                    tasks.reload()  # restores file-backed reception after registry-only removal
                    fresh=tasks.run('reception')['session_id']
                    wait(lambda:any(row['marker']=='updated' and row['phase']=='started' for row in records()))
                    api.call('cancel',dict(session_id=fresh));completed(fresh)
                    # CLI uses the same authenticated API and does not restart the daemon.
                    cli_env=dict(env);cli_env.pop('PYTHONHOME',None)
                    for args in (['task','list'],['task','get','patrol'],['task','run','patrol'],['task','reload']):
                        response=subprocess.run([str(BUILD/'bin/r2r_cli'),'--socket',connection['socket_path'],'--json',*args],
                            env=cli_env,capture_output=True,text=True,timeout=15)
                        self.assertEqual(response.returncode,0,response.stdout+response.stderr)
                        self.assertTrue(json.loads(response.stdout)['success'])
                    # Run the documented client as a separate application process.
                    demo_env=dict(cli_env,PYTHONPATH=str(ROOT/'python_sdk'),R2R_DAEMON_TOKEN=token)
                    demo=subprocess.run([sys.executable,str(ROOT/'examples/developer_api/run_demo.py'),
                        '--socket',connection['socket_path'],'--task','patrol'],env=demo_env,
                        capture_output=True,text=True,timeout=30)
                    self.assertEqual(demo.returncode,0,demo.stdout+demo.stderr)
                    self.assertIn('COMPLETED',demo.stdout)
                    for suffix in (['inspect'],['events','0','2']):
                        response=subprocess.run([str(BUILD/'bin/r2r_cli'),'--socket',connection['socket_path'],'--json',
                            'session',patrol['session_id'],*suffix],env=cli_env,capture_output=True,text=True,timeout=15)
                        self.assertEqual(response.returncode,0,response.stdout+response.stderr)
                        self.assertTrue(json.loads(response.stdout)['success'])
                    self.assertIsNone(daemon.poll())
                except BaseException:
                    log.flush();print((root/'daemon.log').read_text()[-16000:],file=sys.stderr);raise
                finally:
                    daemon.terminate()
                    try:daemon.wait(timeout=8)
                    except subprocess.TimeoutExpired:daemon.kill();daemon.wait(timeout=5)


if __name__=='__main__':unittest.main()
