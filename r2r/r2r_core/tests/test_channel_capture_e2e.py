"""Daemon/worker multi-channel captures, archive integrity and non-consuming taps."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
import uuid
from test_step_management_e2e import BUILD, ROOT, port, wait
from r2r import DaemonClient, DaemonError, SessionClient, TaskClient

MOCK = '''import time
import r2r
@r2r.primitive(name='R2R.Test.Capture', version='1.0.0', author='R2R', spec=dict(summary='capture probe', args=[],
    inputs=[dict(name='in',type='string',method='stream')], outputs=[dict(name='out',type='string',method='stream')], waits=[], emits=[]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        writer = self.get_output_stream('out')
        until = time.monotonic() + 3
        count = 0
        while time.monotonic() < until and not context.cancelled():
            writer.write('capture-' + str(count)); count += 1; time.sleep(.01)
        return dict(count=count)
'''

class CaptureE2E(unittest.TestCase):
    def test_multichannel_storage_export_and_restart(self):
        with tempfile.TemporaryDirectory(prefix='r2r-channel-capture-') as tmp:
            root = Path(tmp); primitives = root/'primitives'; primitives.mkdir()
            (primitives/'R2R_Test_Capture.py').write_text(MOCK)
            manifest = dict(uuid='capture_'+uuid.uuid4().hex, morphology=dict(type='Generic'), capabilities=[dict(
                id='R2R.Test.Capture', implementations=[dict(name='python', driver='python', profiles=[dict(name='default', quality=1., costs=dict(latency=.01,energy=0,compute=.01))])])])
            (root/'manifest.json').write_text(json.dumps(manifest)); (root/'tasks.json').write_text('{"tasks":[]}')
            config=dict(node=dict(manifest_path='manifest.json',log_level='warn'),
                network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',connect=[],listen_port=port()),visualization=dict(port=port())),
                tasks=dict(config_paths=['tasks.json'],journal_dir=str(root/'sessions')),
                extensions=dict(python_primitive_dir=str(primitives),worker_pool_size=3,worker_pool_min=3,worker_pool_max=3),
                collaboration=dict(bidding_window_ms=20,silent_threshold=0,safety=dict(min_battery_soc=0)),
                security=dict(local_auth=True),time_sync=dict(enabled=False),daemon=dict(socket_path=str(root/'daemon.sock')))
            (root/'node.json').write_text(json.dumps(config))
            env=dict(os.environ,R2R_STATE_FILE=str(root/'state.json'),XDG_STATE_HOME=str(root/'state'),XDG_CONFIG_HOME=str(root/'config'),R2R_WEBSOCKET_HOST='127.0.0.1')
            env['PYTHONHOME']=os.environ.get('R2R_TEST_PYTHON_HOME','/usr/local')
            for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):env.pop(key,None)
            with (root/'daemon.log').open('w') as log:
                daemon = None
                def launch(): return subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
                try:
                    daemon=launch(); wait(lambda:(root/'daemon.sock').exists())
                    token_path=wait(lambda:next((root/'config/r2r').glob('token_*'),None) if (root/'config/r2r').exists() else None)
                    token=token_path.read_text().strip()
                    client=DaemonClient(socket_path=str(root/'daemon.sock'),token=token); tasks=TaskClient(socket_path=str(root/'daemon.sock'),token=token); sessions=SessionClient(socket_path=str(root/'daemon.sock'),token=token,timeout=20)
                    with self.assertRaises(DaemonError): DaemonClient(socket_path=str(root/'daemon.sock')).call('channel_capture',dict(action='list'))
                    wait(lambda:client.call('list_primitives',dict(warm=True)))
                    plan=dict(id='capture_test',steps=[dict(step_id='a',action='R2R.Test.Capture',inputs={'in':'b_stream'},outputs=dict(out='a_stream')),dict(step_id='b',action='R2R.Test.Capture',inputs={'in':'a_stream'},outputs=dict(out='b_stream'))])
                    tasks.register(plan)
                    sid=tasks.run('capture_test',debug={'start_paused':True})['session_id']
                    wait(lambda:len(sessions.debug(sid)['ready'])==2)
                    self.assertEqual(len(sessions.capture_channels(sid)['channels']),2)
                    selection=[dict(step_id=step,port='out') for step in ('a','b')]
                    with self.assertRaises(DaemonError): sessions.capture_start(sid,selection+[selection[0]])
                    started=sessions.capture_start(sid,selection,duration_ms=1800,max_hz=50)
                    self.assertNotIn('__token',json.dumps(started))
                    cid=started['capture_id']; sessions.resume(sid)
                    done=wait(lambda:(v if (v:=sessions.capture_status(cid))['state'] in ('STOPPED','FAILED') else None))
                    self.assertEqual(done['state'],'STOPPED',done)
                    probe = "import asyncio,sys;sys.path.insert(0,sys.argv[1]);from daemon_client import DaemonClient;" + "\nasync def main():\n async with DaemonClient(sys.argv[2],token=sys.argv[3]) as client:\n  print((await client.channel_capture('status',capture_id=sys.argv[4]))['capture_id'])\nasyncio.run(main())"
                    websocket=subprocess.run([sys.executable,'-c',probe,str(ROOT/'llm_agent'),f"ws://127.0.0.1:{config['network']['visualization']['port']}",token,cid],capture_output=True,text=True,timeout=15)
                    self.assertEqual(websocket.returncode,0,websocket.stderr)
                    self.assertEqual(websocket.stdout.strip(),cid)
                    self.assertGreater(done['frames'],2,done)
                    self.assertTrue(all(c['recorded']>0 for c in done['channel_stats']),done)
                    rows=sessions.capture_read(cid,limit=1000)['records']; self.assertEqual(len(rows),done['frames'])
                    self.assertEqual({row['channel'] for row in rows},{0,1})
                    self.assertTrue(all(row['received_offset_ns']>=0 for row in rows))
                    archive=root/'capture.tar'; metadata=sessions.capture_export(cid,archive)
                    self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(),metadata['sha256'])
                    with tarfile.open(archive) as bundle:
                        manifest=json.load(bundle.extractfile('manifest.json'))
                        raw=bundle.extractfile('data.bin').read(); index=[json.loads(line) for line in bundle.extractfile('index.jsonl')]
                        self.assertEqual(manifest['frames'],len(index))
                        for row in index:
                            data=raw[row['offset']:row['offset']+row['size_bytes']]
                            self.assertEqual(hashlib.sha256(data).hexdigest(),row['payload_sha256'])
                            self.assertIn(b'capture-',data)
                    cli=subprocess.run([str(BUILD/'bin/r2r_cli'),'--socket',str(root/'daemon.sock'),'capture','status',cid],capture_output=True,text=True,timeout=10,env=env)
                    self.assertEqual(cli.returncode,0,cli.stderr+cli.stdout)
                    self.assertIn('STOPPED',cli.stdout)
                    exported=subprocess.run([str(BUILD/'bin/r2r_cli'),'--socket',str(root/'daemon.sock'),'capture','export',cid,'--out',str(root/'cli.tar')],capture_output=True,text=True,timeout=20,env=env)
                    self.assertEqual(exported.returncode,0,exported.stderr+exported.stdout)
                    self.assertEqual(hashlib.sha256((root/'cli.tar').read_bytes()).hexdigest(),metadata['sha256'])
                    duplicate=subprocess.run([str(BUILD/'bin/r2r_cli'),'--socket',str(root/'daemon.sock'),'capture','export',cid,'--out',str(root/'cli.tar')],capture_output=True,text=True,timeout=20,env=env)
                    self.assertNotEqual(duplicate.returncode,0)
                    self.assertEqual(hashlib.sha256((root/'cli.tar').read_bytes()).hexdigest(),metadata['sha256'])
                    self.assertEqual(sessions.wait(sid,timeout=10)['summary']['status'],'COMPLETED')
                    paused=tasks.run('capture_test',debug={'start_paused':True})['session_id']
                    wait(lambda:len(sessions.debug(paused)['ready'])==2)
                    unfinished=sessions.capture_start(paused,selection,duration_ms=10000)['capture_id']
                    wait(lambda:(root/'sessions/captures'/unfinished/'data.bin').exists())
                    daemon.kill();daemon.wait(timeout=10);daemon=launch()
                    wait(lambda:client.call('status')['ready'])
                    token=token_path.read_text().strip(); client.token=token; sessions.token=token; tasks.token=token
                    self.assertEqual(sessions.capture_status(unfinished)['state'],'INTERRUPTED')
                    self.assertTrue(sessions.capture_export(unfinished)['size_bytes']>0)
                    self.assertEqual(sessions.capture_status(cid)['frames'],done['frames'])
                    self.assertEqual(sessions.capture_export(cid)['sha256'],metadata['sha256'])
                    self.assertTrue(sessions.capture_delete(cid)['deleted'])
                finally:
                    if daemon is not None:
                        daemon.terminate()
                        try:daemon.wait(timeout=10)
                        except subprocess.TimeoutExpired:daemon.kill();daemon.wait()
                    if os.environ.get('R2R_CAPTURE_VERBOSE'): print((root/'daemon.log').read_text()[-20000:])
if __name__=='__main__':unittest.main()
