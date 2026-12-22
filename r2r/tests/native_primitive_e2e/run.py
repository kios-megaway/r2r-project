#!/usr/bin/env python3
"""Build/install a standalone SDK package and exercise real Native Workers and daemon."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import socket
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import uuid

HERE = Path(__file__).resolve().parent
ID = 'R2R.Test.Native__acme'


def wait(check, seconds=25):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        value = check()
        if value:
            return value
        time.sleep(.03)
    raise TimeoutError('condition did not become true')


def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def main(args):
    build = Path(args.build).resolve()
    env = dict(os.environ, LD_LIBRARY_PATH=str(build/'lib')+':'+os.environ.get('LD_LIBRARY_PATH', ''))
    for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):
        env.pop(key, None)
    if args.python_home:
        env['PYTHONHOME'] = args.python_home
    with tempfile.TemporaryDirectory(prefix='r2r-native-e2e-') as temp:
        root = Path(temp)
        log = (root/'test.log').open('w+')
        def run(*cmd, ok=True):
            proc = subprocess.run([str(x) for x in cmd], env=env, stdout=log, stderr=log, timeout=90)
            if ok:
                if proc.returncode:
                    log.flush();log.seek(0);print(log.read()[-12000:])
                assert proc.returncode == 0, cmd
            else:
                assert proc.returncode != 0, cmd
        cli = build/'bin/r2r_cli'
        # Copy only the SDK to a detached prefix: plugins cannot see r2r_core headers.
        sdk = root/'detached-sdk'
        shutil.copytree(build/'sdk', sdk)
        run(cli, 'new', 'primitive', ID.split('__')[0], '--lang', 'cpp', '--author', 'acme', '--dir', root/'source')
        source = root/'source/R2R_Test_Native__acme'
        run(cli, 'build', source, '--sdk', sdk)
        generated = (source/'primitive.cpp').read_text()
        assert 'IPrimitive' not in generated and 'serve(' in generated and 'implement request handler' in generated
        shutil.copyfile(HERE/'fixture.cpp', source/'primitive.cpp')
        manifest = {'id':ID,'lang':'cpp','version':'1.0.0','author':'tests','waits':[{'name':'ready'}],'emits':[{'name':'ready'}],'summary':'native integration fixture',
            'args':[{'name':'mode','type':'string'},{'name':'marker','type':'string'}],
            'inputs':[{'name':'data','type':'std_msgs/msg/String','required':False}],
            'outputs':[{'name':'data','type':'std_msgs/msg/String','required':False}]}
        # JSON is a YAML subset; keep a leading id line for the CMake manifest parser.
        def write_manifest(path, data):
            import copy
            data=copy.deepcopy(data)
            ident=data.pop('id')
            lines=['id: '+ident]
            for key,value in data.items(): lines.append(key+': '+json.dumps(value))
            path.write_text('\n'.join(lines)+'\n')
        write_manifest(source/'r2r_package.yaml', manifest)
        (source/'assets').mkdir()
        (source/'assets/obsolete.bin').write_bytes(b'obsolete weights')
        run(cli,'build',source,'--sdk',sdk)
        assert (source/'build/package/assets/obsolete.bin').exists()
        (source/'assets/obsolete.bin').unlink()
        (source/'assets/current.bin').write_bytes(b'current weights')
        run(cli,'build',source,'--sdk',sdk)
        assert not (source/'build/package/assets/obsolete.bin').exists()
        assert (source/'build/package/assets/current.bin').read_bytes()==b'current weights'
        shutil.rmtree(source/'assets')
        run(cli,'build',source,'--sdk',sdk)
        assert not (source/'build/package/assets').exists()
        archive=root/'native.tar.gz'
        run(cli,'pack',source,'--out',archive)
        with tarfile.open(archive) as packed:
            assert not any('/assets/' in item.name for item in packed)
        assert archive.with_name(archive.name+'.sha256').read_text().split()[0] == hashlib.sha256(archive.read_bytes()).hexdigest()
        installed=root/'installed'
        run(cli,'install',archive,'--dir',installed)
        package=installed/'R2R_Test_Native__acme'
        assert not (package/'__init__.py').exists()
        run(cli,'install',archive,'--dir',installed,ok=False)
        run(cli,'install',archive,'--dir',installed,'--force')
        # Reject incompatible packages before replacing a valid installation.
        for field,bad_value in [('sdk_abi',999),('architecture','wrong-architecture'),('id','R2R.Wrong.Id')]:
            invalid=root/('invalid-'+field);shutil.copytree(package,invalid)
            metadata=json.loads((invalid/'native-build.json').read_text());metadata[field]=bad_value
            (invalid/'native-build.json').write_text(json.dumps(metadata))
            bad_archive=root/('invalid-'+field+'.tar.gz')
            with tarfile.open(bad_archive,'w:gz') as tar:tar.add(invalid,arcname='R2R_Test_Native__acme')
            before=(package/'lib/primitive.so').read_bytes()
            run(cli,'install',bad_archive,'--dir',installed,'--force',ok=False)
            assert (package/'lib/primitive.so').read_bytes()==before
        # Declaration errors must not overwrite an already valid installation.
        invalid=root/'invalid-spec';shutil.copytree(package,invalid)
        before_manifest=(package/'r2r_package.yaml').read_bytes()
        for field,value in [('author',None),('version',' \t\n'),('waits',None),('emits',{}),
                            ('id','R2R.Test.Native__a_b'),('args',[{'name':'arg','type':'unknown'}])]:
            bad_manifest=dict(manifest)
            if value is None: bad_manifest.pop(field)
            else: bad_manifest[field]=value
            write_manifest(invalid/'r2r_package.yaml',bad_manifest)
            bad_archive=root/'invalid-spec.tar.gz'
            with tarfile.open(bad_archive,'w:gz') as tar:tar.add(invalid,arcname='R2R_Test_Native__acme')
            run(cli,'install',bad_archive,'--dir',installed,'--force',ok=False)
            assert (package/'r2r_package.yaml').read_bytes()==before_manifest
        # Reject actual plugin/manifest ID mismatch, not just build metadata.
        mismatch=root/'mismatch';shutil.copytree(package,mismatch)
        mismatched_manifest=dict(manifest,id='R2R.Test.Other')
        write_manifest(mismatch/'r2r_package.yaml',mismatched_manifest)
        metadata=json.loads((mismatch/'native-build.json').read_text());metadata['id']='R2R.Test.Other'
        (mismatch/'native-build.json').write_text(json.dumps(metadata))
        bad_archive=root/'mismatch.tar.gz'
        with tarfile.open(bad_archive,'w:gz') as tar:tar.add(mismatch,arcname='R2R_Test_Other')
        run(cli,'install',bad_archive,'--dir',installed,ok=False)
        # Archive traversal is rejected without touching paths outside staging.
        import io
        bad_archive=root/'traversal.tar.gz'
        with tarfile.open(bad_archive,'w:gz') as tar:
            tar.add(package/'r2r_package.yaml',arcname='R2R_Test_Native__acme/r2r_package.yaml')
            member=tarfile.TarInfo('../escape');member.size=1;tar.addfile(member,io.BytesIO(b'x'))
        run(cli,'install',bad_archive,'--dir',installed,ok=False)
        assert not (root/'escape').exists()
        # Real pipe protocol: preload reuse/config replacement, exceptions, blobs and CPU reset.
        native=build/'bin/r2r_native_worker'
        r,w=os.pipe();rr,ww=os.pipe()
        worker=subprocess.Popen([str(native),'--in-fd',str(r),'--out-fd',str(ww),'--worker-id','0','--script-dir',str(package)],
            pass_fds=(r,ww),env=env,stdout=log,stderr=log)
        os.close(r);os.close(ww)
        def exact(size):
            data=b''
            while len(data)<size:
                assert select.select([rr],[],[],10)[0], 'native response timeout'
                chunk=os.read(rr,size-len(data));assert chunk,'native EOF';data+=chunk
            return data
        def request(kind='execute', params=None, config=None, cpus=None, blobs=()):
            header={'request':kind,'primitive_id':ID,'params_json':json.dumps(params or {}),'session_id':'native_runtime_'+root.name,'step_id':'runtime'}
            if config is not None: header['init_config']=config
            if cpus is not None: header['cpu_cores']=cpus
            body=json.dumps(header).encode();frame=struct.pack('!III',0x52325250,len(body),len(blobs))+body
            for data in blobs:
                meta=b'{}';frame+=struct.pack('!IQ',len(meta),len(data))+meta+data
            pos=0
            while pos<len(frame):pos+=os.write(w,frame[pos:])
            magic,length,count=struct.unpack('!III',exact(12));assert magic==0x52325250
            result=json.loads(exact(length));out=[]
            for _ in range(count):
                ml,dl=struct.unpack('!IQ',exact(12));exact(ml);out.append(exact(dl))
            return result,out
        allowed=sorted(os.sched_getaffinity(0))
        try:
            description,_=request('describe')
            assert description['success'] and description['data']['id']==ID,description
            for field in ('author','version','waits','emits'):
                assert description['data'][field]==manifest[field],description
            result,_=request('preload',config={'weights':'warm'},cpus=[allowed[0]])
            assert result['success'],result
            result,_=request(cpus=[allowed[-1]])
            assert result['success'],result
            report=result['data'];assert report['weights']=='warm' and report['count']==1, result
            assert report['init_mask']==[allowed[0]] and report['mask']==report['background']==[allowed[-1]],result
            for thread in Path('/proc/%d/task'%worker.pid).iterdir():
                try: assert sorted(os.sched_getaffinity(int(thread.name)))==allowed
                except ProcessLookupError:pass
            result,_=request(config={});assert result['data']['weights']=='default' and result['data']['count']==1,result
            result,_=request(params={'mode':'throw'});assert not result['success'] and 'fixture execute failure' in result['message'],result
            result,_=request(config={'fail':True});assert not result['success'],result
            result,out=request(params={'mode':'blob'},config={},blobs=(b'\x00\xffnative-binary',))
            assert result['success'] and out==[b'\x00\xffnative-binary'],(result,out)
            result,_=request(params={'mode':'signal','__port_mappings__':{'signals':{'ready':'ready'}}});assert result['success'],result
            result,_=request(params={'mode':'signal','__port_mappings__':{'signals':{'ready':'ready'}}});assert result['success'],result
            for mode in ('topic', 'topic_clean', 'topic_large', 'topic_clean', 'topic_json', 'topic_clean'):
                result,_=request(params={'mode':mode});assert result['success'],result
        finally:
            os.close(w);os.close(rr)
            try: worker.wait(timeout=5)
            except subprocess.TimeoutExpired:worker.kill();worker.wait()
        print('PASS: detached SDK, minimal template, build/pack/install, lifecycle, binary blobs and all-thread affinity',flush=True)
        # Start an isolated daemon. Python/Native hand off a single total slot.
        python_dir=root/'python';python_dir.mkdir()
        (python_dir/'R2R_Test_Python.py').write_text('''
import os, time
import r2r
from r2r import R2RPrimitiveBase
@r2r.primitive(name="R2R.Test.Python", version="1.0.0", author="tests", spec={
 "waits":[],"emits":[],"summary":"mixed backend test", "args":[{"name":"mode","type":"string"}],
 "inputs":[{"name":"data","type":"std_msgs/msg/String","required":False}],
 "outputs":[{"name":"data","type":"std_msgs/msg/String","required":False}]})
class UserPrimitive(R2RPrimitiveBase):
 def execute(self):
  mode=self.params.get("mode","echo")
  if mode=="consume":
   value=self.get_input_stream("data").read(5000)
   if value is None: raise RuntimeError("Python received no stream data")
   return {"success":True,"data":{"message":value.data}}
  if mode=="produce":
   for i in range(30):
    self.get_output_stream("data").write({"data":"python-message"})
    time.sleep(.03)
  return {"success":True,"data":{"pid":os.getpid()}}
''')
        manifest_node={'uuid':'native_e2e_'+uuid.uuid4().hex,'morphology':{'type':'Generic'},'capabilities':[
            {'id':ident,'implementations':[{'name':'default','profiles':[{'name':'default','quality':1,'costs':{'latency':.01,'energy':0,'compute':.01}}]}]}
            for ident in (ID,'R2R.Test.Python')]}
        (root/'manifest.json').write_text(json.dumps(manifest_node))
        (root/'tasks.json').write_text(json.dumps({'tasks':[{'id':'native','type':'graph','steps':[{'step_id':'echo','action':ID,'preload':{'weights':'warm'}}]}]}))
        sock_path=root/'daemon.sock'
        config={'security': {'local_auth': False}, 'node':{'manifest_path':'manifest.json','log_level':'info'},
            'network':{'interface_ip':'127.0.0.1','zenoh':{'mode':'peer','connect':[],'listen_port':free_port()},'visualization':{'port':free_port()}},
            'tasks':{'config_path':'tasks.json','journal_dir':str(root/'sessions')},
            'extensions':{'python_primitive_dir':str(python_dir),'cpp_primitive_dir':str(installed),
                'worker_pool_size':1,'worker_pool_min':1,'worker_pool_max':1,'worker_cancel_kill_timeout_ms':200},
            'collaboration':{'bidding_window_ms':100,'silent_threshold':0,'safety':{'min_battery_soc':0}},
            'time_sync':{'enabled':False},'daemon':{'socket_path':str(sock_path)}}
        conf=root/'node.json';conf.write_text(json.dumps(config))
        daemon_env=dict(env,R2R_STATE_FILE=str(root/'state.json'),XDG_STATE_HOME=str(root/'state'),XDG_CONFIG_HOME=str(root/'config'),R2R_WEBSOCKET_HOST='127.0.0.1')
        daemon=subprocess.Popen([str(build/'bin/r2r_daemon'),str(conf)],env=daemon_env,stdout=log,stderr=log)
        def call(command,params=None):
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(15);sock.connect(str(sock_path))
                payload=json.dumps({'command':command,'params':params or {}}).encode();sock.sendall(struct.pack('!I',len(payload))+payload)
                def read(size):
                    data=b''
                    while len(data)<size:
                        chunk=sock.recv(size-len(data));assert chunk;data+=chunk
                    return data
                return json.loads(read(struct.unpack('!I',read(4))[0]))
        def success(command,params=None):
            result=call(command,params);assert result['success'],result;return result.get('data',{})
        def sessions():return success('list_sessions',{'limit':100})['sessions']
        def execute(steps,expected='COMPLETED',connections=None):
            before={s['session_id'] for s in sessions()}
            plan={'type':'graph','steps':steps}
            if connections:plan['connections']=connections
            response=success('inject_plan',{'plan':plan})
            def done():
                values=[s for s in sessions() if s['session_id'] not in before and s['status'] not in ('RUNNING','PENDING','ACCEPTED','BIDDING')]
                return values[0] if values else None
            summary=wait(done)
            assert summary['status']==expected,summary
            report=success('session_report',{'session_id':summary['session_id']})
            return {e['step_id']:e['result'] for e in report['events'] if e['status']=='COMPLETED' and e['step_id']}
        def step(name,action=ID,mode='echo',**extra):return dict(step_id=name,action=action,params={'mode':mode},**extra)
        def reload():success('load_project',{'config_path':str(conf)})
        try:
            wait(lambda:sock_path.exists())
            wait(lambda:any(p['id']==ID for p in success('list_primitives')['primitives']))
            success('warmup_task',{'task_name':'native'})
            result=execute([step('one')]);assert result['one']['weights']=='warm',result
            native_pid=result['one']['pid'];assert native_pid!=daemon.pid
            result=execute([step('two')]);assert result['two']['pid']==native_pid and result['two']['count']==2,result
            execute([step('python','R2R.Test.Python')])
            result=execute([step('three')]);assert result['three']['pid']!=native_pid,result
            children=set()
            for thread in Path('/proc/%d/task'%daemon.pid).iterdir():
                try:children.update((thread/'children').read_text().split())
                except FileNotFoundError:pass
            assert len(children)<=1,children
            execute([step('crash',mode='crash')],expected='FAILED')
            assert execute([step('recover')])['recover']['revision']==1
            print('PASS: daemon warmup, cached model reuse, shared single-slot capacity and crash recovery',flush=True)
            # A real update of the package at the same path.
            src=source/'primitive.cpp';src.write_text(src.read_text().replace('#define FIXTURE_REVISION 1','#define FIXTURE_REVISION 2'))
            run(cli,'build',source,'--sdk',sdk);run(cli,'pack',source,'--out',archive)
            run(cli,'install',archive,'--dir',installed,'--force');reload()
            assert execute([step('updated')])['updated']['revision']==2
            manifest['version']='2.0.0'
            write_manifest(source/'r2r_package.yaml',manifest)
            src.write_text(src.read_text().replace('#define FIXTURE_REVISION 2','#define FIXTURE_REVISION 3'))
            run(cli,'build',source,'--sdk',sdk);run(cli,'pack',source,'--out',archive)
            run(cli,'install',archive,'--dir',installed)
            assert (installed/'R2R_Test_Native__acme@2.0.0/lib/primitive.so').is_file()
            run(cli,'install',archive,'--dir',installed,ok=False)
            reload()
            assert success('describe_primitive',{'primitive_id':ID+'@2.0.0'})['version']=='2.0.0'
            result=execute([step('legacy'),step('release',ID+'@2.0.0'),step('pinned',requires={'version':'2.0.0'})])
            assert result['legacy']['revision']==2 and result['release']['revision']==3 and result['pinned']['revision']==3,result
            print('PASS: coinstalled native releases, exact references and version locks',flush=True)
            # Empty plugin directory must not inherit previous code.
            empty=root/'empty';empty.mkdir();config['extensions']['cpp_primitive_dir']=str(empty);conf.write_text(json.dumps(config));reload()
            assert all(p['id']!=ID for p in success('list_primitives')['primitives'])
            config['extensions']['cpp_primitive_dir']=str(installed);conf.write_text(json.dumps(config));reload()
            bad=root/'bad';shutil.copytree(installed,bad);(bad/'R2R_Test_Native__acme/lib/primitive.so').write_bytes(b'not an ELF')
            config['extensions']['cpp_primitive_dir']=str(bad);conf.write_text(json.dumps(config))
            assert not call('load_project',{'config_path':str(conf)})['success']
            config['extensions']['cpp_primitive_dir']=str(installed);conf.write_text(json.dumps(config));reload()
            # Topic waits must release cooperatively; a stuck plugin still requires killing.
            for mode in ('topic_block', 'stuck'):
                previous_pid=execute([step('before_cancel')])['before_cancel']['pid']
                marker=root/('running_'+mode)
                before={s['session_id'] for s in sessions()}
                success('inject_plan',{'plan':{'steps':[{'step_id':mode,'action':ID,'params':{'mode':mode,'marker':str(marker)}}]}})
                wait(lambda:marker.exists())
                active=wait(lambda:next((s for s in sessions() if s['session_id'] not in before),None))
                success('cancel',{'session_id':active['session_id']})
                wait(lambda:all(s['status'] not in ('RUNNING','PENDING') for s in sessions() if s['session_id']==active['session_id']))
                after=execute([step('after_cancel')])['after_cancel']
                if mode=='topic_block':
                    assert after['pid']==previous_pid, 'topic cancellation killed the Worker'
            print('PASS: same-path update, project isolation, corrupt-library rejection and cooperative/forced cancellation',flush=True)
            # Concurrent streaming needs two shared slots.
            config['extensions'].update(worker_pool_size=2,worker_pool_min=1,worker_pool_max=2)
            conf.write_text(json.dumps(config));reload()
            for producer,consumer,expected in [(ID,ID,'native-message'),(ID,'R2R.Test.Python','native-message'),('R2R.Test.Python',ID,'python-message')]:
                producer_step=step('producer',producer,'produce');producer_step['outputs']={'data':'stream'}
                consumer_step=step('consumer',consumer,'consume');consumer_step['inputs']={'data':'stream'}
                result=execute([producer_step,consumer_step])
                got=result['consumer']['message'];assert got==expected or got=={'data':expected},result
            print('PASS: Native→Native and Native↔Python typed streams (JSON/CDR)',flush=True)
            # Debug admission must park Native work; SHM inspection mirrors its
            # output without consuming frames from the actual consumer.
            sys.path.insert(0,str(HERE.parents[1]/'python_sdk'))
            from concurrent.futures import ThreadPoolExecutor
            from r2r import TaskClient, SessionClient
            tasks=TaskClient(socket_path=str(sock_path))
            client=SessionClient(socket_path=str(sock_path))
            producer=step('producer',ID,'produce');producer['outputs']={'data':'stream'}
            consumer=step('consumer',ID,'consume');consumer['inputs']={'data':'stream'}
            tasks.register({'id':'native_debug','type':'graph','steps':[producer,consumer]})
            sid=tasks.run('native_debug',debug={'start_paused':True})['session_id']
            state=wait(lambda:(v if len((v:=client.debug(sid))['ready'])==2 else None))
            assert state['state']=='PAUSED',state
            assert not any(e['status']=='RUNNING' for e in client.events(sid)['events'])
            # The sampler subscribes first and then waits for the next live frame.
            with ThreadPoolExecutor(max_workers=1) as pool:
                pending=pool.submit(client.stream_sample,sid,'producer','data',timeout_ms=2000)
                time.sleep(.1)
                client.resume(sid)
                sample=pending.result(timeout=5)
            assert sample.get('artifact_id'),sample
            content=client.artifact(sample['artifact_id'])
            assert b'native-message' in bytes.fromhex(content['data']),content
            assert client.wait(sid,timeout=10)['summary']['status']=='COMPLETED'
            print('PASS: Native debug admission and independent SHM stream sampling',flush=True)
            sid=tasks.run('native_debug',debug={'start_paused':True})['session_id']
            wait(lambda:len(client.debug(sid)['ready'])==2)
            capture=client.capture_start(sid,[{'step_id':'producer','port':'data'}],duration_ms=1000,max_hz=1000)
            client.resume(sid)
            record=wait(lambda:(v if (v:=client.capture_status(capture['capture_id']))['state']=='STOPPED' else None))
            assert record['frames']>=1,record
            frames=client.capture_read(capture['capture_id'])['records']
            assert frames[0]['original_size_bytes']>=frames[0]['size_bytes'],frames
            assert client.wait(sid,timeout=10)['summary']['status']=='COMPLETED'
            print('PASS: Native bounded continuous SHM recording',flush=True)
        finally:
            daemon.terminate()
            try:daemon.wait(timeout=8)
            except subprocess.TimeoutExpired:daemon.kill();daemon.wait(timeout=3)
            log.flush();log.seek(0)
            text=log.read()
            if sys.exc_info()[0]:print(text[-18000:])
            log.close()


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build',required=True)
    parser.add_argument('--python-home')
    main(parser.parse_args())
