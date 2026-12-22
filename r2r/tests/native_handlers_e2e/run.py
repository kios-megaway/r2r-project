"""Exercise generated Native capabilities and the same Task/Step APIs as Python."""
import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'python_sdk'))
from r2r import CapabilityClient, DaemonClient, SessionClient, StepClient, TaskClient
from r2r.management import DaemonError


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def wait(fn, timeout=15):
    end = time.monotonic()+timeout
    while time.monotonic() < end:
        value = fn()
        if value:
            return value
        time.sleep(.02)
    raise TimeoutError('Native handler condition did not become true')


def main(options):
    build = Path(options.build).resolve()
    with tempfile.TemporaryDirectory(prefix='r2r-native-handlers-') as temp:
        root = Path(temp)
        cpp = root/'cpp'
        source = root/'source'
        source.mkdir()
        ident = 'R2R.Test.Handler'
        spec = dict(id=ident, lang='cpp', author='tests', version='1', summary='handler parity',
                    args=[], inputs=[], outputs=[], waits=[{'name':'trigger'}], emits=[{'name':'ready'}],
                    config_schema={'type':'object','properties':{'scale':{'type':'integer','default':2},'device':{'type':'string','default':''}},'additionalProperties':False},
                    request_schema={'type':'object','properties':{'value':{'type':'integer','default':1},'mode':{'type':'string','default':'echo'}},'additionalProperties':False},
                    result_channels=[dict(name=key,type=typ,required=key!='stop_receipt') for key,typ in
                        [('value','integer'),('pid','integer'),('calls','integer'),('setups','integer'),('teardowns','integer'),
                         ('invocation_id','string'),('parent_id','string'),('batch_id','string'),('request_id','string'),
                         ('activation','object'),('cancelled','boolean'),('stop_receipt','object')]],
                    resumption={'checkpoint_version':'1'})
        (source/'r2r_package.yaml').write_text('id: '+ident+'\n'+'\n'.join(key+': '+json.dumps(value) for key,value in spec.items() if key!='id')+'\n')
        (source/'CMakeLists.txt').write_text('cmake_minimum_required(VERSION 3.16)\nproject(Handler LANGUAGES CXX)\nfind_package(R2RPrimitiveSDK CONFIG REQUIRED)\nr2r_add_primitive(Handler SOURCES primitive.cpp MANIFEST r2r_package.yaml)\n')
        shutil.copyfile(Path(__file__).with_name('fixture.cpp'), source/'primitive.cpp')
        # Use the current headers, independently of an installed developer SDK.
        sdk = root/'sdk'
        shutil.copytree(ROOT/'cpp_sdk/include', sdk/'include')
        shutil.copytree(ROOT/'cpp_sdk/cmake', sdk/'lib/cmake/R2RPrimitiveSDK')
        shutil.copytree(build/'sdk/include/nlohmann', sdk/'include/nlohmann')
        env = dict(os.environ, PYTHONHOME=options.python_home or '/usr', R2R_CPP_SDK=str(sdk),
                   LD_LIBRARY_PATH=str(build/'lib')+':'+os.environ.get('LD_LIBRARY_PATH',''),
                   R2R_WORKER_ZENOH_MODE='client',R2R_STATE_FILE=str(root/'state.json'), XDG_STATE_HOME=str(root/'state'),
                   XDG_CONFIG_HOME=str(root/'config'), R2R_WEBSOCKET_HOST='127.0.0.1')
        for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):
            env.pop(key,None)
        with (root/'daemon.log').open('w') as log:
            def run(*args):
                result = subprocess.run([str(a) for a in args], env=env, stdout=log, stderr=subprocess.STDOUT)
                assert result.returncode == 0, (root/'daemon.log').read_text()[-10000:]
            run(os.environ.get('CXX','c++'),'-std=c++17','-pthread','-DR2R_PRIMITIVE_ID=\"R2R.Test.Local\"','-I'+str(sdk/'include'),Path(__file__).with_name('sdk_test.cpp'),'-ldl','-o',root/'sdk_test')
            run(root/'sdk_test')
            from r2r.device_lease import DeviceLease
            lease=DeviceLease('interop-'+root.name)
            try:
                locked=subprocess.run([str(root/'sdk_test'),lease.device_id],env=env,stdout=log,stderr=log)
                assert locked.returncode==2,locked.returncode
            finally:
                lease.close()
            run(root/'sdk_test',lease.device_id)
            run(build/'bin/r2r_cli','new','primitive','R2R.Test.Generated','--lang','cpp','--service','--author','tests','--dir',root/'generated')
            run(build/'bin/r2r_cli','build',root/'generated/R2R_Test_Generated__tests')
            run(build/'bin/r2r_cli','build',source)
            chat_source=root/'chat_source';chat_source.mkdir()
            chat_spec=dict(spec,id='R2R.Test.ChatHandler',arbitration_protocol='r2r.arbitration.v2')
            (chat_source/'r2r_package.yaml').write_text('\n'.join(key+': '+json.dumps(value) for key,value in chat_spec.items())+'\n')
            shutil.copyfile(source/'CMakeLists.txt',chat_source/'CMakeLists.txt')
            shutil.copyfile(source/'primitive.cpp',chat_source/'primitive.cpp')
            run(build/'bin/r2r_cli','build',chat_source)
            legacy=root/'legacy'
            (legacy/'lib').mkdir(parents=True)
            shutil.copyfile(source/'r2r_package.yaml',legacy/'r2r_package.yaml')
            run(os.environ.get('CXX','c++'),'-std=c++17','-shared','-fPIC','-I'+str(sdk/'include'),
                Path(__file__).with_name('legacy.cpp'),'-o',legacy/'lib/primitive.so')
            incoming,writer=os.pipe();reader,outgoing=os.pipe()
            old=subprocess.Popen([str(build/'bin/r2r_native_worker'),'--in-fd',str(incoming),'--out-fd',str(outgoing),
                '--worker-id','0','--script-dir',str(legacy)],pass_fds=(incoming,outgoing),env=env,stdout=log,stderr=log)
            os.close(incoming);os.close(outgoing)
            try:
                payload=json.dumps(dict(request='execute',primitive_id=ident,params_json='{}',session_id='legacy',step_id='call')).encode()
                os.write(writer,struct.pack('!III',0x52325250,len(payload),0)+payload)
                def exact(size):
                    result=b''
                    while len(result)<size:
                        chunk=os.read(reader,size-len(result))
                        assert chunk,'legacy Worker exited'
                        result+=chunk
                    return result
                magic,size,count=struct.unpack('!III',exact(12))
                assert magic==0x52325250 and count==0
                outcome=json.loads(exact(size))
                assert outcome['success'] and outcome['data']==dict(legacy=True),outcome
            finally:
                os.close(writer);os.close(reader)
                try:old.wait(timeout=5)
                except subprocess.TimeoutExpired:old.kill();old.wait()
            print('PASS: original ABI v1 binary descriptor without optional tail',flush=True)
            cpp.mkdir()
            shutil.copytree(source/'build/package',cpp/'R2R_Test_Handler')
            shutil.copytree(chat_source/'build/package',cpp/'R2R_Test_ChatHandler')
            (root/'python').mkdir()
            shutil.copyfile(Path(__file__).with_name('driver.py'),root/'python/R2R_Test_ProtocolDriver.py')
            manifest = dict(uuid='native_handlers_'+uuid.uuid4().hex,morphology={'type':'Generic'},capabilities=[
                dict(id=ident,implementations=[dict(name='default',profiles=[dict(name='default',quality=1,costs=dict(latency=.01,energy=0,compute=.01))])])])
            manifest['capabilities'].append(dict(manifest['capabilities'][0],id='R2R.Test.ChatHandler'))
            manifest['capabilities'].append(dict(id='R2R.Test.ProtocolDriver',implementations=[dict(name='python',driver='python',profiles=[dict(name='default',quality=1,costs=dict(latency=.01,energy=0,compute=.01))])]))
            (root/'manifest.json').write_text(json.dumps(manifest))
            (root/'tasks.json').write_text('{"tasks":[]}')
            config = dict(security=dict(local_auth=False), node=dict(manifest_path='manifest.json',log_level='info'),
                network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',connect=[],listen_port=port()),visualization=dict(port=port())),
                tasks=dict(config_path='tasks.json',journal_dir=str(root/'sessions')),
                extensions=dict(cpp_primitive_dir=str(cpp),python_primitive_dir=str(root/'python'),worker_pool_size=3,worker_pool_min=3,worker_pool_max=3,worker_cancel_kill_timeout_ms=1000),
                collaboration=dict(bidding_window_ms=50,silent_threshold=0,safety=dict(min_battery_soc=0)),
                time_sync=dict(enabled=False),daemon=dict(socket_path=str(root/'daemon.sock')))
            (root/'node.json').write_text(json.dumps(config))
            daemon = subprocess.Popen([str(build/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
            try:
                opts = dict(socket_path=str(root/'daemon.sock'),timeout=10)
                api, tasks, sessions, caps = DaemonClient(**opts), TaskClient(**opts), SessionClient(**opts), CapabilityClient(**opts)
                def ready():
                    assert daemon.poll() is None, (root/'daemon.log').read_text()[-10000:]
                    try:
                        return api.call('status').get('ready')
                    except (OSError,ConnectionError):
                        return False
                wait(ready)
                declaration = caps.describe(ident)
                assert declaration['supports_service'] and declaration['supports_arbitration'], declaration
                assert declaration['operation_protocol']=='r2r.operation.v1' and declaration['arbitration_protocol']=='r2r.arbitration.v1'
                def launch(plan):
                    name = 'native_'+uuid.uuid4().hex
                    checked=tasks.validate(dict(plan,id=name))
                    assert checked.get('valid',True),checked
                    tasks.register(dict(plan,id=name))
                    sid=tasks.run(name)['session_id']
                    def journal_ready():
                        try:
                            sessions.events(sid,limit=1)
                            return True
                        except DaemonError as error:
                            if error.code=='SESSION_NOT_FOUND':
                                return False
                            raise
                    wait(journal_ready)
                    return sid
                def finish(sid, expected='COMPLETED'):
                    report = sessions.wait(sid,timeout=15)
                    assert report['summary']['status']==expected, (report,(root/'daemon.log').read_text()[-6000:])
                    return {e['step_id']:e['result'] for e in sessions.events(sid,limit=1000)['events'] if e['status']=='COMPLETED'}
                # The very same handler runs once or under a shared owner.
                sid = launch(dict(steps=[dict(step_id='once',action=ident,params=dict(value=3))]))
                result = finish(sid)['once']
                assert result['value']==6 and result['setups']==1 and result['teardowns']==0, result
                assert result['invocation_id']==sid+'/once' and result['request_id']=='once', result
                sid = launch(dict(services=dict(model=dict(primitive=ident,params=dict(config=dict(scale=4)))),steps=[
                    dict(step_id='one',service='model',request=dict(value=2)),
                    dict(step_id='two',service='model',request=dict(value=3),depends_on=['one'])]))
                result = finish(sid)
                assert result['one']['value']==8 and result['two']['value']==12, result
                assert result['one']['pid']==result['two']['pid'] and result['one']['setups']==result['two']['setups']==result['two']['teardowns']+1, result
                assert result['one']['request_id']=='one' and result['two']['request_id']=='two', result
                print('PASS: Native finite/shared handler, automatic capabilities, request and result contracts',flush=True)
                sid=launch(dict(services=dict(model=dict(primitive=ident)),steps=[
                    dict(step_id='mem_one',service='model',request=dict(mode='memory')),
                    dict(step_id='mem_two',service='model',request=dict(mode='memory'),depends_on=['mem_one']),
                    dict(step_id='mem_python',action='R2R.Test.ProtocolDriver',params=dict(mode='memory'),depends_on=['mem_two'])]))
                result=finish(sid)
                assert result['mem_one']['value']==1 and result['mem_two']['value']==2 and result['mem_python']['checked'],result
                from r2r import MemoryClient
                history=MemoryClient(**opts).conversation('session/'+sid+'/shared/dialogue')
                assert len(history.snapshot()['turns'])==3
                print('PASS: Native and Python Workers share durable daemon-owned conversation history',flush=True)
                schema=dict(type='object',properties=dict(value=dict(type='integer',default=1)),additionalProperties=False)
                sid=launch(dict(graph_version=2,services=dict(wrapped=dict(request_schema=schema,
                    result_channels=[dict(name='value',type='integer')],steps=[
                        dict(step_id='work',action=ident,params=dict(value={'from':'request.value'}))],
                    result=dict(value={'from':'steps.work.result.value'}))),steps=[
                        dict(step_id='wrapped_call',service='wrapped',request=dict(value=5))]))
                assert finish(sid)['wrapped_call']['value']==10
                print('PASS: Native handler promoted to an internal resident instance inside a composed service',flush=True)
                for mode in ('fail','bad_result','throw'):
                    sid = launch(dict(steps=[dict(step_id='bad',action=ident,params=dict(mode=mode))]))
                    finish(sid,'FAILED')
                # Declared signal ports resolve task aliases in both SDKs.
                sid = launch(dict(steps=[dict(step_id='mapped',action=ident,params=dict(mode='signal'),waits=dict(trigger='mapped.ready'))]))
                finish(sid)
                print('PASS: explicit failure, invalid results, exceptions and signal port mapping',flush=True)
                sid=launch(dict(services=dict(model=dict(primitive=ident)),steps=[dict(step_id='warm',service='model',request={}),dict(step_id='protocol',action='R2R.Test.ProtocolDriver',depends_on=['warm'])]))
                assert finish(sid)['protocol']['checked']
                print('PASS: Python-to-Native cancellation, stop receipts, checkpoints, replay, stale epochs and arbitration recovery',flush=True)
                # An idle owner can apply staged config without replaying business work.
                gate=root/'continue'
                sid=launch(dict(services=dict(model=dict(primitive=ident)),steps=[
                    dict(step_id='gate',action='R2R.Test.ProtocolDriver',params=dict(mode='gate',gate=str(gate))),
                    dict(step_id='after',service='model',request=dict(value=3),depends_on=['gate'])]))
                step=StepClient(sid,'model',**opts)
                state=wait(lambda: (v if (v:=step.get()).get('state')=='READY' else None))
                old_instance=state['instance_id']
                staged=step.configure(dict(scale=9),expected=state,request_id='config_once')
                assert staged['accepted'],staged
                assert step.configure(dict(scale=9),expected=state,request_id='config_once')==staged
                queued=step.restart(expected=step.get())
                applied=step.wait(queued['operation']['request_id'],timeout=10,interval=.02)
                assert applied['generation']==state['generation']+1 and applied['applied_config']['scale']==9,applied
                assert applied['instance_id']==old_instance,applied
                gate.touch()
                assert finish(sid)['after']['value']==27
                print('PASS: staged configuration, duplicate management requests and restart at idle boundary',flush=True)
                sid=launch(dict(steps=[dict(step_id='callback',action=ident,params=dict(mode='topic_callback'))]))
                finish(sid)
                print('PASS: scoped callback subscription and automatic typed Topic decoding',flush=True)
                sid=launch(dict(graph_version=2,event_sources=dict(input=dict(kind='event',binding='native.input',type='native.intent')),
                    arbitration=dict(primitive=ident,event_sources=['input']),finish_when=dict(intent='done'),
                    services=dict(model=dict(primitive=ident)),steps=[
                        dict(step_id='answer',on_intent=['answer'],steps=[dict(step_id='call',service='model',request=dict(value=4))]),
                        dict(step_id='done',on_intent=['done'],steps=[dict(step_id='call',service='model',request=dict(value=5))])]))
                sessions.send_event(sid,'input',dict(intent='answer'),event_id='answer',event_type='native.intent')
                wait(lambda: any(e['status']=='ACTIVITY_COMPLETED' for e in sessions.events(sid,limit=1000)['events']))
                sessions.send_event(sid,'input',dict(intent='done'),event_id='done',event_type='native.intent')
                finish(sid)
                from r2r import MemoryClient
                arbiter_memory=MemoryClient(**opts).conversation('session/'+sid+'/shared/arbiter').snapshot()
                assert arbiter_memory['turns'][0]['messages'][0]['content']=='arbiter initialized',arbiter_memory
                print('PASS: Native arbiter and service through dynamic task orchestration',flush=True)
                chat_decl=caps.describe('R2R.Test.ChatHandler')
                assert chat_decl['arbitration_protocol']=='r2r.arbitration.v2',chat_decl
                sid=launch(dict(event_sources=dict(input=dict(kind='event',binding='native.conversation')),
                    arbitration=dict(primitive='R2R.Test.ChatHandler',event_sources=['input']),
                    services=dict(model=dict(primitive=ident)),steps=[dict(step_id='answer',on_intent=['answer'],
                        slots=dict(beverage=dict(type='string',required=True,enum=['water','coffee'])),
                        steps=[dict(step_id='call',service='model',request=dict(value=7))])]))
                sessions.send_event(sid,'input',dict(text='a drink'),event_id='ask')
                wait(lambda:sessions.conversation_snapshot(sid)['pending'])
                sessions.send_event(sid,'input',dict(slots=dict(beverage='coffee')),event_id='answer')
                wait(lambda:any(e['status']=='ACTIVITY_COMPLETED' for e in sessions.events(sid,limit=1000)['events']))
                snapshot=sessions.conversation_snapshot(sid)
                assert snapshot['pending'] is None,snapshot
                assert len(snapshot['outputs'])==1,snapshot
                sessions.cancel(sid);finish(sid,'CANCELLED')
                print('PASS: Native v2 frozen response, clarification, follow-up and version-pinned execution',flush=True)
                # While a handler runs, management stays responsive and cancellation is cooperative.
                sid = launch(dict(services=dict(model=dict(primitive=ident)),steps=[dict(step_id='hold',service='model',request=dict(mode='block'))]))
                rows = wait(lambda: [row for row in api.call('step_list',dict(session_id=sid))['steps'] if row['step_id']!='hold' and row.get('kind')=='primitive'])
                owner = rows[0]['step_id']
                step = StepClient(sid,owner,**opts)
                state = wait(lambda: (v if (v:=step.get()).get('state')=='RUNNING' else None))
                assert state['capabilities']['configure'] and state['capabilities']['restart'], state
                staged = step.configure(dict(scale=7),expected=state)
                assert staged['accepted'], staged
                queued = step.restart(expected=step.get())
                assert queued['accepted'], queued
                # Task cancellation returns through the request's context; it must not become success.
                sessions.cancel(sid)
                finish(sid,'CANCELLED')
                print('PASS: live management during a Native handler and cooperative request cancellation',flush=True)
                # Failed teardown must poison the existing owner instead of reopening hardware.
                gate=root/'cleanup_gate'
                sid=launch(dict(services=dict(model=dict(primitive=ident,params=dict(config=dict(scale=-1,device='cleanup-'+root.name)))),steps=[
                    dict(step_id='gate',action='R2R.Test.ProtocolDriver',params=dict(mode='gate',gate=str(gate))),
                    dict(step_id='unused',service='model',request={},depends_on=['gate'])]))
                step=StepClient(sid,'model',**opts)
                state=wait(lambda: (v if (v:=step.get()).get('state')=='READY' else None))
                step.configure(dict(scale=2),expected=state)
                queued=step.restart(expected=step.get())
                failed=wait(lambda: (v if (v:=step.get()).get('state')=='FAILED' else None))
                assert failed['operation']['status']=='FAILED' and not failed['capabilities']['restart'],failed
                assert failed['generation']==state['generation'],failed
                try:
                    unexpected=DeviceLease('cleanup-'+root.name)
                except RuntimeError:
                    pass
                else:
                    unexpected.close();raise AssertionError('failed cleanup released its device lease')
                sessions.cancel(sid);finish(sid,'CANCELLED')
                print('PASS: cleanup failure prevents reopening the resident Native owner',flush=True)
            except BaseException:
                print((root/'daemon.log').read_text()[-14000:],file=sys.stderr)
                raise
            finally:
                os.killpg(daemon.pid,signal.SIGTERM)
                try:
                    daemon.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    os.killpg(daemon.pid,signal.SIGKILL)
                    daemon.wait(timeout=3)


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--build',required=True)
    parser.add_argument('--python-home')
    main(parser.parse_args())
