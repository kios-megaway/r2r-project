"""Memory API against authenticated Daemons, durable SQLite and real workers."""
import concurrent.futures
import json
import os
from pathlib import Path
import signal
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest
import uuid
from unittest.mock import patch

ROOT=Path(__file__).resolve().parents[2]
if '--standalone' in sys.argv:
    sys.argv.remove('--standalone')
    sys.path.insert(0,str(ROOT/'python_sdk'))
else:
    sys.path.insert(0,str(ROOT/'r2r_core/python_runtime'))
from r2r import MemoryClient, MemoryConflict, MemoryCommitUnknown, DaemonClient, TaskClient, SessionClient, R2RPrimitiveBase
from r2r.management import DaemonError
from test_task_control_e2e import BUILD, port, wait


class Node:
    def __init__(self, root, name, connect=None, example=False):
        self.root=root/name;self.root.mkdir()
        (self.root/'primitives').mkdir()
        capabilities=[]
        if example:
            shutil.copyfile(ROOT/'examples/shared_llm_memory/primitives/R2R_Example_MemoryChat.py',
                            self.root/'primitives/R2R_Example_MemoryChat.py')
            capabilities=[dict(id='R2R.Example.MemoryChat',implementations=[dict(name='python',driver='python',
                profiles=[dict(name='default',quality=1,costs=dict(latency=.01,energy=0,compute=.01))])])]
        (self.root/'manifest.json').write_text(json.dumps(dict(uuid=name,morphology=dict(type='Generic'),capabilities=capabilities)))
        (self.root/'tasks.json').write_text('{"tasks":[]}')
        self.listen=port()
        self.socket=str(self.root/'daemon.sock')
        self.config=dict(node=dict(manifest_path='manifest.json'),
            network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',listen_port=self.listen,connect=[connect] if connect else []),visualization=dict(port=port())),
            tasks=dict(config_path='tasks.json',journal_dir='sessions'),
            extensions=dict(python_primitive_dir=str(self.root/'primitives'),worker_pool_size=1,worker_pool_min=1,worker_pool_max=1),
            security=dict(local_auth=True,require_auth=True,cluster_secret='memory-test-cluster-secret'),
            collaboration=dict(bidding_window_ms=20,silent_threshold=0,safety=dict(min_battery_soc=0)),
            time_sync=dict(enabled=False),daemon=dict(socket_path=self.socket))
        (self.root/'node.json').write_text(json.dumps(self.config))
        self.env={k:v for k,v in os.environ.items() if not k.startswith('R2R_')}
        self.env.update(R2R_STATE_FILE=str(self.root/'state.json'),XDG_STATE_HOME=str(self.root/'state'),
            XDG_CONFIG_HOME=str(self.root/'config'),PYTHONHOME=os.environ.get('R2R_TEST_PYTHON_HOME','/usr/local'),R2R_WEBSOCKET_HOST='127.0.0.1')
        self.start()

    def start(self):
        self.log=(self.root/'daemon.log').open('a')
        self.proc=subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(self.root/'node.json')],cwd=self.root,env=self.env,
            stdout=self.log,stderr=subprocess.STDOUT,start_new_session=True)
        def ready():
            if self.proc.poll() is not None:raise RuntimeError((self.root/'daemon.log').read_text()[-6000:])
            try:return DaemonClient(socket_path=self.socket).call('status').get('ready')
            except OSError:return False
        wait(ready)
        token_file=next((self.root/'config/r2r').glob('token_*'))
        self.token=token_file.read_text().strip()
        self.client=MemoryClient(socket_path=self.socket,token=self.token)

    def stop(self, crash=False):
        if self.proc.poll() is None:
            os.killpg(self.proc.pid,signal.SIGKILL if crash else signal.SIGTERM)
            try:self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid,signal.SIGKILL);self.proc.wait(timeout=5)
        self.log.close()


class MemoryE2E(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp=tempfile.TemporaryDirectory(prefix='r2r-memory-e2e-')
        cls.node=Node(Path(cls.temp.name),'memory')

    @classmethod
    def tearDownClass(cls):
        cls.node.stop();cls.temp.cleanup()

    def memory(self, **limits):
        return self.node.client.conversation('test/'+uuid.uuid4().hex, **limits)

    def test_no_database_until_first_use_and_auth(self):
        other=Node(Path(self.temp.name),'lazy_'+uuid.uuid4().hex[:6])
        try:
            database=other.root/'state.json.memory.sqlite3'
            self.assertFalse(database.exists())
            with self.assertRaises(DaemonError) as rejected:
                MemoryClient(socket_path=other.socket).stats()
            self.assertEqual(rejected.exception.code,'UNAUTHORIZED')
            self.assertFalse(database.exists())
            self.assertEqual(other.client.stats()['conversations'],0)
            self.assertEqual(database.stat().st_mode & 0o777,0o600)
        finally:other.stop()

    def test_run_reuses_context_and_replays_retained_request_without_calling_model(self):
        memory=self.memory();calls=[]
        def complete(messages):
            calls.append(messages)
            return 'reply '+str(len(messages))
        first=memory.run('hello',complete,request_id='first',system='help')
        second=memory.run('again',complete,request_id='second',system='help')
        self.assertEqual(second['content'],'reply 4')
        self.assertEqual(memory.run('hello',complete,request_id='first',system='help'),first)
        self.assertEqual(len(calls),2)
        self.assertEqual(len(memory.snapshot()['turns']),2)
        with self.assertRaises(ValueError):memory.run('different',complete,request_id='first',system='help')

    def test_model_error_cancellation_and_concurrent_change_do_not_commit_partial_turns(self):
        memory=self.memory()
        def failing(messages):raise RuntimeError('stream interrupted')
        with self.assertRaises(RuntimeError):memory.run('hello',failing)
        self.assertEqual(memory.snapshot()['revision'],0)
        with self.assertRaises(InterruptedError):memory.run('hello',lambda messages:'x',cancelled=lambda:True)
        def stale(messages):
            memory.append([dict(role='user',content='concurrent')],expected=memory.snapshot(),request_id='other')
            return 'obsolete'
        with self.assertRaises(MemoryConflict):memory.run('hello',stale)
        self.assertEqual(len(memory.snapshot()['turns']),1)
        self.assertEqual(memory.snapshot()['turns'][0]['messages'][0]['content'],'concurrent')
        flags=iter([False,True])
        with self.assertRaises(InterruptedError):memory.run('bye',lambda messages:'x',cancelled=lambda:next(flags))
        self.assertEqual(memory.snapshot()['revision'],1)

    def test_lost_commit_receipt_retries_only_the_retained_write(self):
        memory=self.memory();original=memory.client.request;calls=[]
        def lost(action,**params):
            result=original(action,**params)
            if action=='append':raise TimeoutError('injected receipt loss')
            return result
        with patch.object(memory.client,'request',side_effect=lost):
            with self.assertRaises(MemoryCommitUnknown) as unknown:
                memory.run('hello',lambda messages:calls.append(messages) or 'answer',request_id='lost')
        self.assertTrue(unknown.exception.retry()['duplicate'])
        self.assertEqual(len(calls),1)
        self.assertEqual(len(memory.snapshot()['turns']),1)

    def test_capacity_compaction_and_whole_multimodal_tool_turns(self):
        memory=self.memory(max_turns=1,max_bytes=4096)
        before=memory.snapshot()
        messages=[dict(role='user',content=[dict(type='text',text='water?'),dict(type='image_url',image_url=dict(url='https://example.invalid/frame.png'))]),
            dict(role='assistant',content=None,tool_calls=[dict(id='t1',type='function',function=dict(name='count',arguments='{}'))]),
            dict(role='tool',tool_call_id='t1',content='2'),dict(role='assistant',content='two bottles')]
        memory.append(messages,expected=before,request_id='tools')
        self.assertEqual(memory.messages(memory.snapshot()),messages)
        with self.assertRaises(ValueError):memory.messages(memory.snapshot(),max_bytes=20)
        with self.assertRaises(DaemonError) as full:
            memory.append([dict(role='user',content='overflow')],expected=memory.snapshot(),request_id='full')
        self.assertEqual(full.exception.code,'MEMORY_LIMIT')
        memory.replace([dict(role='assistant',content='summary')],expected=memory.snapshot(),request_id='compact')
        self.assertEqual(len(memory.snapshot()['turns']),1)
        memory.clear(expected=memory.snapshot(),request_id='clear')
        self.assertEqual(memory.snapshot()['turns'],[])

    def test_concurrent_writers_have_one_winner_and_explicit_conflicts(self):
        memory=self.memory();before=memory.snapshot()
        def append(index):
            try:
                memory.append([dict(role='user',content=str(index))],expected=before,request_id='writer-'+str(index))
                return 'ok'
            except DaemonError as error:return error.code
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            results=list(pool.map(append,range(8)))
        self.assertEqual(results.count('ok'),1)
        self.assertEqual(results.count('MEMORY_CONFLICT'),7)

    def test_expiry_gc_and_delete_recreate_prevent_aba(self):
        memory=self.memory(ttl_seconds=1);before=memory.snapshot()
        time.sleep(1.05)
        with self.assertRaises(DaemonError) as expired:memory.snapshot()
        self.assertEqual(expired.exception.code,'MEMORY_EXPIRED')
        self.assertGreaterEqual(self.node.client.gc()['removed'],1)
        reopened=memory.open()
        self.assertNotEqual(before['memory_id'],reopened['memory_id'])
        with self.assertRaises(DaemonError):memory.clear(expected=before,request_id='stale')
        memory.delete(expected=reopened)
        self.assertNotEqual(reopened['memory_id'],memory.open()['memory_id'])

    def test_cli_list_stats_and_invalid_target(self):
        memory=self.memory();cli=BUILD/'bin/r2r_cli'
        result=subprocess.run([str(cli),'--socket',self.node.socket,'--token',self.node.token,'--json','memory','read',
            json.dumps(dict(namespace=memory.namespace,key=memory.key))],capture_output=True,text=True,env=self.node.env,timeout=15)
        self.assertEqual(result.returncode,0,result.stderr+result.stdout)
        self.assertEqual(json.loads(result.stdout)['data']['memory_id'],memory.snapshot()['memory_id'])
        self.assertEqual(len(self.node.client.list(memory.namespace)['entries']),1)
        with self.assertRaises(DaemonError) as bad: self.node.client.request('stats',node='*')
        self.assertEqual(bad.exception.code,'INVALID_ARGUMENT')

    def test_private_defaults_and_explicit_sharing(self):
        first,second=R2RPrimitiveBase(),R2RPrimitiveBase()
        first._session_id=second._session_id='scope-'+uuid.uuid4().hex
        first._step_id='first';second._step_id='second'
        import r2r.memory
        with patch.object(r2r.memory,'MemoryClient',return_value=self.node.client):
            self.assertNotEqual(first.memory().namespace,second.memory().namespace)
            self.assertEqual(first.memory(shared='dialogue').namespace,second.memory(shared='dialogue').namespace)
            for invalid in ('','a/b',False):
                with self.assertRaises(ValueError):first.memory(shared=invalid)

    def test_database_wait_does_not_block_websocket_or_status(self):
        from test_task_management_e2e import WebSocket
        memory=self.memory();before=memory.snapshot()
        ws=WebSocket(self.node.config['network']['visualization']['port'])
        try:
            reply=ws.call('memory',dict(action='read',namespace=memory.namespace,key=memory.key,__token=self.node.token))
            self.assertTrue(reply['success'],reply)
            with sqlite3.connect(str(self.node.root/'state.json.memory.sqlite3')) as lock:
                lock.execute('BEGIN IMMEDIATE')
                with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                    blocked=pool.submit(ws.call,'memory',dict(action='clear',namespace=memory.namespace,key=memory.key,
                        memory_id=before['memory_id'],expected_revision=before['revision'],request_id='blocked',__token=self.node.token))
                    time.sleep(.15)
                    other=WebSocket(self.node.config['network']['visualization']['port'])
                    try:
                        start=time.monotonic()
                        self.assertTrue(other.call('status',{})['success'])
                        self.assertLess(time.monotonic()-start,.8)
                    finally:other.socket.close()
                    rejected=blocked.result(timeout=5)
                    self.assertFalse(rejected['success'])
                    self.assertEqual(rejected['error']['code'],'MEMORY_STORAGE')
                lock.rollback()
        finally:ws.socket.close()

    def test_python_example_reuses_context_in_real_service(self):
        import yaml
        other=Node(Path(self.temp.name),'chat_'+uuid.uuid4().hex[:6],example=True)
        try:
            tasks=TaskClient(socket_path=other.socket,token=other.token)
            sessions=SessionClient(socket_path=other.socket,token=other.token)
            plan=yaml.safe_load((ROOT/'examples/shared_llm_memory/tasks.yaml').read_text())['tasks'][0]
            self.assertTrue(tasks.validate(plan)['valid'])
            tasks.register(plan);sid=tasks.run(plan['id'])['session_id']
            report=sessions.wait(sid,timeout=20)
            self.assertEqual(report['summary']['status'],'COMPLETED',(report,(other.root/'daemon.log').read_text()[-6000:]))
            stored=other.client.conversation('session/'+sid+'/shared/dialogue').snapshot()
            self.assertEqual(len(stored['turns']),2)
            self.assertTrue(stored['turns'][1]['messages'][1]['content'].startswith('turn=2:'))
        finally:other.stop()

    def test_authenticated_cluster_routes_all_access_to_one_authority(self):
        other=Node(Path(self.temp.name),'remote_'+uuid.uuid4().hex[:6],connect='tcp/127.0.0.1:'+str(self.node.listen))
        try:
            local=DaemonClient(socket_path=self.node.socket,token=self.node.token)
            other_api=DaemonClient(socket_path=other.socket,token=other.token)
            authority=other_api.call('status')['node_id']
            wait(lambda:any(p['uuid']==authority and p['ready'] for p in local.call('list_nodes').get('nodes',[])))
            remote=MemoryClient(socket_path=self.node.socket,token=self.node.token,node=authority)
            memory=remote.conversation('cluster/'+uuid.uuid4().hex)
            memory.run('from first node',lambda messages:'remote reply',request_id='cross-node')
            same=other.client.conversation(memory.namespace)
            self.assertEqual(same.snapshot()['memory_id'],memory.snapshot()['memory_id'])
            self.assertEqual(len(same.snapshot()['turns']),1)
            self.assertFalse(self.node.client.list(memory.namespace)['entries'])
        finally:other.stop()
        with self.assertRaises(DaemonError):
            memory.snapshot()
        self.assertFalse(self.node.client.list(memory.namespace)['entries'])

    def test_z_crash_recovery_keeps_committed_turn_and_dedup_receipt(self):
        memory=self.memory();before=memory.snapshot();messages=[dict(role='assistant',content='durable')]
        committed=memory.append(messages,expected=before,request_id='durable')
        self.node.stop(crash=True);self.node.start()
        restored=self.node.client.conversation(memory.namespace)
        self.assertEqual(restored.snapshot()['revision'],committed['revision'])
        self.assertEqual(restored.snapshot()['turns'][0]['messages'],messages)
        self.assertTrue(restored.append(messages,expected=before,request_id='durable')['duplicate'])


if __name__=='__main__':unittest.main()
