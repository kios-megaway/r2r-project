"""Real Daemon API -> Worker -> background capture -> configure/drain/restart/query."""
import base64
import hashlib
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get('R2R_TEST_BUILD', ROOT / 'build'))
sys.path.insert(0, str(ROOT / 'python_sdk'))
from r2r import DaemonClient, ResourceClient, StepClient, StepManagementError


from test_ports import port


def wait(fn, timeout=20):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            value = fn()
            if value:
                return value
        except (OSError, StepManagementError) as error:
            last = error
        time.sleep(.05)
    raise TimeoutError('condition did not settle: ' + str(last))


class StepManagementE2E(unittest.TestCase):
    def test_capture_config_restart_exclusion_and_query(self):
        with tempfile.TemporaryDirectory(prefix='r2r-step-management-') as tmp:
            root = Path(tmp)
            primitives = root / 'primitives'; primitives.mkdir()
            (primitives / 'R2R_Example_ConfigurableAudio.py').write_bytes(
                (ROOT / 'examples/configurable_audio_service/primitives/R2R_Example_ConfigurableAudio.py').read_bytes())
            (primitives / 'R2R_Example_ConfigurableModel.py').write_bytes(
                (ROOT / 'examples/configurable_resource_service/primitives/R2R_Example_ConfigurableModel.py').read_bytes())
            (primitives / 'R2R_Test_Hold.py').write_text('''import time
import r2r
@r2r.primitive(name='R2R.Test.Hold', version='1.0.0', author='R2R', spec=dict(summary='hold session', args=[], inputs=[], outputs=[], waits=[], emits=[]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        while not context.cancelled():time.sleep(.02)
        return context.result({}, success=False, message='cancelled')
''')
            manifest = dict(uuid='lifecycle_'+uuid.uuid4().hex, morphology=dict(type='Generic'), capabilities=[
                dict(id=name, implementations=[dict(name='python', driver='python', profiles=[dict(
                    name='default', quality=1., costs=dict(latency=.01, energy=0, compute=.01))])])
                for name in ('R2R.Example.ConfigurableAudio','R2R.Example.ConfigurableModel','R2R.Test.Hold')])
            (root/'manifest.json').write_text(json.dumps(manifest))
            (root/'tasks.json').write_text('{"tasks":[]}')
            config=dict(security=dict(local_auth=True),node=dict(manifest_path='manifest.json',log_level='info'),
                network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',connect=[],listen_port=port()),visualization=dict(port=port())),
                tasks=dict(config_path='tasks.json',journal_dir=str(root/'sessions')),
                extensions=dict(python_primitive_dir=str(primitives),worker_pool_size=4,worker_pool_min=4,worker_pool_max=4),
                collaboration=dict(bidding_window_ms=50,silent_threshold=0,safety=dict(min_battery_soc=0)),
                time_sync=dict(enabled=False),daemon=dict(socket_path=str(root/'daemon.sock')))
            (root/'node.json').write_text(json.dumps(config))
            env=dict(os.environ,R2R_STATE_FILE=str(root/'state.json'),XDG_STATE_HOME=str(root/'state'),
                XDG_CONFIG_HOME=str(root/'config'),R2R_RESOURCE_STORE=str(root/'resources'),R2R_WEBSOCKET_HOST='127.0.0.1')
            for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):env.pop(key,None)
            env['PYTHONHOME']=os.environ.get('R2R_TEST_PYTHON_HOME','/usr')
            token=None
            def call(command,params=None):
                params=dict(params or {})
                if token:params['__token']=token
                body=json.dumps(dict(command=command,params=params)).encode()
                with socket.socket(socket.AF_UNIX) as sock:
                    sock.settimeout(5);sock.connect(str(root/'daemon.sock'));sock.sendall(struct.pack('!I',len(body))+body)
                    def read(size):
                        result=b''
                        while len(result)<size:
                            chunk=sock.recv(size-len(result))
                            if not chunk:raise EOFError(command)
                            result+=chunk
                        return result
                    result=json.loads(read(struct.unpack('!I',read(4))[0]))
                    self.assertTrue(result['success'],result)
                    return result.get('data',{})
            def launch(device):
                before={s['session_id'] for s in call('list_sessions',dict(limit=100)).get('sessions',[])}
                plan=dict(services=dict(model=dict(primitive='R2R.Example.ConfigurableModel'),microphone=dict(primitive='R2R.Example.ConfigurableAudio',
                    params=dict(config=dict(device_name=device)))),steps=[dict(step_id='inspect',service='microphone',request={}), dict(step_id='hold',action='R2R.Test.Hold')])
                validation=call('validate_plan',dict(plan=plan));self.assertTrue(validation['valid'],validation)
                self.assertFalse(any(x.get('code')=='unknown-arg' for x in validation.get('issues',[])),validation)
                call('inject_plan',dict(plan=plan))
                return wait(lambda:next((s['session_id'] for s in call('list_sessions',dict(limit=100)).get('sessions',[]) if s['session_id'] not in before),None))
            with (root/'daemon.log').open('w') as log:
                daemon=subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
                try:
                    wait(lambda:(root/'daemon.sock').exists())
                    token_path=wait(lambda:next((root/'config/r2r').glob('token_*'),None) if (root/'config/r2r').exists() else None)
                    token=token_path.read_text()
                    unauthenticated=ResourceClient(socket_path=str(root/'daemon.sock'))
                    for command in ('network_status','resource_list','resource_get','resource_import','step_bind_resource'):
                        with self.assertRaises(StepManagementError) as rejected:unauthenticated.call(command)
                        self.assertEqual(rejected.exception.response['code'],'UNAUTHORIZED')
                    api=DaemonClient(socket_path=str(root/'daemon.sock'),token=token)
                    self.assertIn('node_id',api.call('status',request_id='unix-status'))
                    self.assertEqual(api.network_status()['schema_version'], 'r2r.network.v1')
                    network_cli=subprocess.run([str(BUILD/'bin/r2r_cli'),'--socket',str(root/'daemon.sock'),'--token',token,'network','status','--json'],capture_output=True,text=True,timeout=10)
                    self.assertEqual(network_cli.returncode,0,network_cli.stderr+network_cli.stdout)
                    self.assertEqual(json.loads(network_cli.stdout)['data']['schema_version'],'r2r.network.v1')
                    # Protocol errors use the same envelope, with correlation when recoverable.
                    for envelope in (dict(command='status',params=[],request_id='invalid-params'),
                                     dict(schema_version='future',command='status',request_id='invalid-version')):
                        raw=json.dumps(envelope).encode()
                        with socket.socket(socket.AF_UNIX) as unix:
                            unix.settimeout(3);unix.connect(str(root/'daemon.sock'))
                            unix.sendall(struct.pack('!I',len(raw))+raw)
                            def receive(size):
                                data=b''
                                while len(data)<size:
                                    chunk=unix.recv(size-len(data))
                                    if not chunk:raise EOFError('invalid protocol response')
                                    data+=chunk
                                return data
                            rejected=json.loads(receive(struct.unpack('!I',receive(4))[0]))
                            self.assertEqual(rejected['request_id'],envelope['request_id'])
                            self.assertEqual(rejected['error']['code'],'INVALID_REQUEST')
                    resources=ResourceClient(socket_path=str(root/'daemon.sock'),token=token,timeout=10)
                    source=root/'weights-package';(source/'files').mkdir(parents=True)
                    (source/'resource.json').write_text(json.dumps(dict(schema_version='r2r.resource.v1',
                        id='mock-policy',kind='weights',version='1',uri='bundle://files/model.json',loader='json')))
                    (source/'files/model.json').write_text('{"scale":2,"bias":1}')
                    # Exercise WebSocket without third-party packages or TLS dependencies.
                    with socket.create_connection(('127.0.0.1',config['network']['visualization']['port']),timeout=10) as ws:
                        key=base64.b64encode(os.urandom(16)).decode()
                        ws.sendall(('GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n'
                            'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                            'Sec-WebSocket-Protocol: r2r-protocol\r\nSec-WebSocket-Key: '+key+'\r\n\r\n').encode())
                        headers=b''
                        while not headers.endswith(b'\r\n\r\n'):headers+=ws.recv(1)
                        self.assertIn(b'101',headers.split(b'\r\n')[0])
                        self.assertIn(base64.b64encode(hashlib.sha1((key+'258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()),headers)
                        def ws_read(size):
                            value=b''
                            while len(value)<size:
                                chunk=ws.recv(size-len(value))
                                if not chunk:raise EOFError('websocket closed')
                                value+=chunk
                            return value
                        def ws_call(command,params):
                            correlation='ws_'+command
                            raw=json.dumps(dict(schema_version='r2r.api.request.v1',command=command,
                                request_id=correlation,params=dict(params,__token=token))).encode()
                            mask=os.urandom(4)
                            length=bytes([0x80+len(raw)]) if len(raw)<126 else bytes([0xfe])+struct.pack('!H',len(raw))
                            ws.sendall(b'\x81'+length+mask+bytes(v^mask[i%4] for i,v in enumerate(raw)))
                            while True:
                                first,length=ws_read(2)
                                self.assertEqual(first,0x81)
                                size=length&0x7f
                                if size==126:size=struct.unpack('!H',ws_read(2))[0]
                                if size==127:size=struct.unpack('!Q',ws_read(8))[0]
                                self.assertLess(size,4*1048576)
                                response=json.loads(ws_read(size))
                                if response.get('request_id')==correlation:return response
                        for command,params in [('network_status',{}),('status',{}),('resource_list',{}),('resource_import',dict(source=str(source),request_id='ws_import'))]:
                            response=ws_call(command,params)
                            self.assertEqual(response['schema_version'],'r2r.api.response.v1')
                            self.assertTrue(response['success'],response)
                            self.assertIsNone(response['error'])
                        # New session observation commands share the same authenticated
                        # envelope on WebSocket, including blocking worker dispatch.
                        for command,params in [('session_events',dict(session_id='missing')),('session_inspect',dict(session_id='missing'))]:
                            response=ws_call(command,params)
                            self.assertFalse(response['success'])
                            self.assertEqual(response['error']['code'],'SESSION_NOT_FOUND')
                            self.assertEqual(response['schema_version'],'r2r.api.response.v1')
                        response=ws_call('resource_get',dict(package_id='f'*64))
                        self.assertFalse(response['success'])
                        self.assertEqual(response['error']['code'],'RESOURCE_NOT_FOUND')
                    first=resources.import_package(source,request_id='import_weights_v1')
                    self.assertEqual(resources.get(first['package_id'])['reference'],first['reference'])
                    self.assertTrue(resources.import_package(source,request_id='import_weights_v1')['already_exists'])
                    self.assertEqual(resources.list()['total'],1)
                    self.assertEqual(resources.list(offset=1)['items'],[])
                    with self.assertRaises(StepManagementError) as rejected:resources.get('bad-id')
                    self.assertEqual(rejected.exception.response['error']['code'],'INVALID_ARGUMENT')
                    with self.assertRaises(StepManagementError) as rejected:resources.list(limit=101)
                    self.assertEqual(rejected.exception.response['code'],'INVALID_ARGUMENT')
                    (source/'files/model.json').write_text('{"scale":5,"bias":3}')
                    with self.assertRaises(StepManagementError) as rejected:resources.import_package(source,request_id='import_weights_v1')
                    self.assertEqual(rejected.exception.response['code'],'REQUEST_ID_CONFLICT')
                    second=resources.import_package(source,request_id='import_weights_v2')
                    self.assertNotEqual(first['package_id'],second['package_id'])
                    device='usb:test-'+uuid.uuid4().hex
                    sid=launch(device)
                    client=StepClient(sid,'microphone',socket_path=str(root/'daemon.sock'),token=token)
                    initial=wait(lambda:(s if (s:=client.get())['state']=='READY' else None))
                    self.assertEqual(initial['applied_config']['sample_rate'],16000)
                    model=StepClient(sid,'model',socket_path=str(root/'daemon.sock'),token=token)
                    model_ready=wait(lambda:(s if (s:=model.get())['state']=='READY' else None))
                    bound=model.bind_resource('weights',first['package_id'],expected=model_ready,request_id='bind_v1')
                    self.assertEqual(bound,model.bind_resource('weights',first['package_id'],expected=model_ready,request_id='bind_v1'))
                    self.assertEqual(model.get()['applied_config']['weights'],'')
                    restart=model.restart(expected=bound['state'])
                    loaded=model.wait(restart['operation']['request_id'],timeout=10)
                    self.assertEqual(loaded['health']['details']['model'],dict(scale=2.,bias=1.))
                    self.assertEqual(loaded['applied_resource_bindings']['weights'],first['reference'])
                    self.assertEqual(loaded['config']['device'],'cpu')
                    bound=model.bind_resource('weights',second['package_id'],expected=loaded)
                    loaded=model.wait(model.restart(expected=bound['state'])['operation']['request_id'],timeout=10)
                    self.assertEqual(loaded['health']['details']['model']['scale'],5.)
                    # Accepted installation is distinct from successful primitive loading.
                    (source/'files/model.json').write_text('{"wrong_shape":true}')
                    invalid=resources.import_package(source)
                    bound=model.bind_resource('weights',invalid['package_id'],expected=loaded)
                    restart=model.restart(expected=bound['state'])
                    with self.assertRaises(StepManagementError):model.wait(restart['operation']['request_id'],timeout=10)
                    failed_model=model.get()
                    self.assertEqual(failed_model['applied_resource_bindings']['weights'],second['reference'])
                    fixed=model.bind_resource('weights',first['package_id'],expected=failed_model)
                    loaded=model.wait(model.restart(expected=fixed['state'])['operation']['request_id'],timeout=10)
                    self.assertEqual(loaded['health']['details']['model']['scale'],2.)
                    # Installed files are verified again by the loader, not just at import.
                    package_file=root/'resources'/second['package_id']/'files/model.json'
                    package_file.write_text('{"scale":999}')
                    fixed=model.bind_resource('weights',second['package_id'],expected=loaded)
                    restart=model.restart(expected=fixed['state'])
                    with self.assertRaises(StepManagementError):model.wait(restart['operation']['request_id'],timeout=10)

                    inventory=call('step_list',dict(session_id=sid))['steps']
                    self.assertTrue(any(row['step_id']=='microphone' and row.get('background') for row in inventory))
                    self.assertTrue(any(row['step_id']=='inspect' and row.get('service_id')=='microphone' for row in inventory))
                    wait(lambda:client.get()['health']['details'].get('segments',0)>1)
                    # A plain step shares the lifecycle status API, but cannot be replayed.
                    finite=StepClient(sid,'hold',socket_path=str(root/'daemon.sock'),token=token)
                    running=wait(lambda:(s if (s:=finite.get())['state']=='RUNNING' else None))
                    with self.assertRaises(StepManagementError) as rejected:finite.restart(expected=running)
                    self.assertEqual(rejected.exception.response['code'],'FINITE_STEP_REPLAY_FORBIDDEN')
                    with self.assertRaises(StepManagementError):client.configure(dict(sample_rate=True),expected=initial)
                    staged=client.configure(dict(device_name=device,sample_rate=48000),expected=initial,request_id='change_rate')
                    duplicate=client.configure(dict(device_name=device,sample_rate=48000),expected=initial,request_id='change_rate')
                    self.assertEqual(staged,duplicate)
                    self.assertEqual(client.get()['applied_config']['sample_rate'],16000)
                    accepted=client.restart(expected=staged['state'],request_id='restart_once')
                    ready=client.wait(accepted['operation']['request_id'],timeout=10)
                    self.assertEqual((ready['generation'],ready['applied_revision']),(2,2))
                    self.assertEqual(ready['applied_config']['sample_rate'],48000)
                    # Duplicate restart must preserve generation (and request history).
                    client.restart(expected=staged['state'],request_id='restart_once')
                    self.assertEqual(client.get()['generation'],2)
                    # Failed open releases a partial lease and remains available for repair.
                    bad=client.configure(dict(device_name='unavailable:'+device),expected=ready)
                    failed=client.restart(expected=bad['state'])
                    with self.assertRaises(StepManagementError):client.wait(failed['operation']['request_id'],timeout=10)
                    state=client.get();self.assertEqual(state['state'],'FAILED')
                    fixed=client.configure(dict(device_name=device),expected=state)
                    repaired=client.restart(expected=fixed['state'])
                    self.assertEqual(client.wait(repaired['operation']['request_id'],timeout=10)['state'],'READY')
                    call('cancel',dict(session_id=sid))
                    wait(lambda:call('session_report',dict(session_id=sid))['summary']['status']!='RUNNING')
                    historical=wait(lambda:(s if not (s:=client.get())['live'] and s['state']!='UNKNOWN' else None))
                    self.assertFalse(historical['live'])
                    self.assertFalse(historical['capabilities']['restart'])
                    # The same stable device can be opened after the owner has stopped.
                    sid2=launch(device)
                    replacement=StepClient(sid2,'microphone',socket_path=str(root/'daemon.sock'),token=token)
                    wait(lambda:replacement.get()['state']=='READY')
                    call('cancel',dict(session_id=sid2))
                    # A missing device at initial startup keeps its management API.
                    sid3=launch('unavailable:initial-'+uuid.uuid4().hex)
                    missing=StepClient(sid3,'microphone',socket_path=str(root/'daemon.sock'),token=token)
                    failed_initial=wait(lambda:(s if (s:=missing.get())['state']=='FAILED' and s.get('live') else None))
                    self.assertEqual(failed_initial['generation'],0)
                    configured=missing.configure(dict(device_name='usb:repaired-'+uuid.uuid4().hex),expected=failed_initial)
                    recovery=missing.restart(expected=configured['state'])
                    self.assertEqual(missing.wait(recovery['operation']['request_id'],timeout=10)['state'],'READY')
                    call('cancel',dict(session_id=sid3))
                except BaseException:
                    log.flush()
                    print((root/'daemon.log').read_text()[-14000:],file=sys.stderr)
                    raise
                finally:
                    daemon.terminate()
                    try:daemon.wait(timeout=8)
                    except subprocess.TimeoutExpired:daemon.kill();daemon.wait(timeout=5)


if __name__=='__main__':unittest.main()
