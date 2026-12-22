"""Interaction ingress, media confinement and provider stream regressions."""
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
sys.path.insert(0,str(Path(__file__).resolve().parents[2]/'python_sdk'))
from r2r.interaction import InteractionClient
from r2r.interaction_gateway import Gateway, HTTPServer, GatewayError
from r2r.model_stream import QuestionText, read_completion
from r2r.model_media import image_parts


class Backend:
    def __init__(self):self.calls=[];self.state='IDLE';self.lock=threading.Lock();self.sid=0;self.delay=0
    def run(self,task_id,run_request_id=None):
        self.sid+=1;self.state='RUNNING';return {'session_id':'s'+str(self.sid)}
    def conversation_reply(self,sid,source,text,event_id):
        time.sleep(self.delay);self.calls.append((sid,source,text,event_id))
    def get(self,sid):return {'summary':{'status':self.state}}
    def conversation_status(self,sid):return {'state':'WAITING_INPUT' if self.state=='RUNNING' else self.state}
    def conversation_events(self,sid,after=0,limit=256):return {'events':[],'next_cursor':0}
    def call(self,command,params):self.state='CANCELLED';return {}
    def conversation_output_receipt(self,*args):pass


class InteractionTests(unittest.TestCase):
    def setUp(self):
        self.backend=Backend();self.temp=tempfile.TemporaryDirectory()
        self.gw=Gateway({'robot':{'task_id':'reception','source':'speech'}},{'alice':'a'*32,'bob':'b'*32},
            tasks=self.backend,sessions=self.backend,state_path=str(Path(self.temp.name)/'state.db'))
        self.server=HTTPServer(('127.0.0.1',0),self.gw)
        self.thread=threading.Thread(target=self.server.serve_forever,daemon=True);self.thread.start()
        self.url=f'http://127.0.0.1:{self.server.server_port}/v1/agents/robot'
        self.client=InteractionClient(self.url,token='a'*32)
    def tearDown(self):
        self.server.shutdown();self.server.server_close();self.gw.close();self.temp.cleanup()
    def wait(self,fn):
        end=time.monotonic()+5
        while time.monotonic()<end:
            if fn():return
            time.sleep(.01)
        self.fail('backend condition timed out')
    def test_autostart_requires_no_fake_user_message_and_survives_gateway_restart(self):
        backend=Backend();state=str(Path(self.temp.name)/'autostart.db')
        agents={'robot':{'task_id':'reception','source':'speech','autostart_client':'app'}}
        gateway=Gateway(agents,{'app':'x'*32},tasks=backend,sessions=backend,state_path=state)
        try:
            self.wait(lambda:backend.sid==1)
            self.assertEqual(backend.calls,[])
            self.assertEqual(gateway.snapshot('app','robot')['generation'],1)
        finally:gateway.close()
        gateway=Gateway(agents,{'app':'x'*32},tasks=backend,sessions=backend,state_path=state)
        try:
            time.sleep(.25)
            self.assertEqual(backend.sid,1)
            self.assertEqual(backend.calls,[])
        finally:gateway.close()

    def test_simple_send_status_and_restart_generation(self):
        self.client.send('确认',message_id='m1');self.wait(lambda:len(self.backend.calls)==1)
        self.assertEqual(self.backend.calls[0][:3],('s1','speech','确认'))
        self.assertNotIn('session_id',self.client.status())
        self.assertEqual(self.client.status()['state'],'WAITING_INPUT')
        self.assertTrue(self.client.send('确认',message_id='m1')['duplicate'])
        with self.assertRaises(urllib.error.HTTPError) as e:self.client.send('改口',message_id='m1')
        self.assertEqual(e.exception.code,409)
        self.backend.state='COMPLETED';self.wait(lambda:self.client.status()['state']=='COMPLETED')
        self.client.send('新的任务',message_id='m2');self.wait(lambda:len(self.backend.calls)==2)
        self.assertEqual(self.backend.calls[-1][0],'s2')
    def test_nonblocking_status_and_principal_isolation(self):
        self.backend.delay=.6;self.client.send('开始',message_id='m1');time.sleep(.15)
        start=time.monotonic();self.client.status();self.assertLess(time.monotonic()-start,.2)
        other=InteractionClient(self.url,token='b'*32)
        self.assertEqual(other.status()['cursor'],0)
        with self.assertRaises(urllib.error.HTTPError) as e:InteractionClient(self.url,token='wrong').status()
        self.assertEqual(e.exception.code,401)
    def test_unknown_reply_does_not_retry(self):
        def fail(*args,**kwargs):self.backend.calls.append('uncertain');raise TimeoutError()
        self.backend.conversation_reply=fail
        self.client.send('开始',message_id='m1');self.wait(lambda:self.client.status()['state']=='UNKNOWN')
        time.sleep(.3);self.assertEqual(self.backend.calls,['uncertain'])
        with self.assertRaises(urllib.error.HTTPError):self.client.send('另一个',message_id='m2')
    def test_sse_and_ring_gap(self):
        with self.gw.lock:
            _,state=self.gw._get('alice','robot')
            for i in range(515):self.gw._event(state,'sample',value=i)
        self.assertTrue(self.client.poll()['truncated'])
        stream=self.client.events(after=514)
        self.assertEqual(next(stream)['type'],'sample');stream.close()
    def test_store_has_one_owner(self):
        with self.assertRaisesRegex(ValueError,'already owned'):
            Gateway({'robot':{'task_id':'reception','source':'speech'}},{'alice':'a'*32},
                tasks=self.backend,sessions=self.backend,state_path=str(Path(self.temp.name)/'state.db'))

    def test_restart_preserves_unknown_and_does_not_replay(self):
        self.gw.close()
        db=__import__('sqlite3').connect(str(Path(self.temp.name)/'state.db'))
        state={'agent':'robot','state':'STARTING','session_id':None,'run_id':'launch_pending','generation':0,
            'cursor':1,'backend_cursor':0,'journal_cursor':0,'events':[], 'messages':{'pending':'digest'},
            'pending':[{'kind':'send','text':'do not replay','message_id':'pending'}],'error':None,'updated_at_ms':0}
        db.execute('INSERT OR REPLACE INTO conversations VALUES (?,?)',('alice:robot',json.dumps(state)));db.commit();db.close()
        self.gw=Gateway({'robot':{'task_id':'reception','source':'speech'}},{'alice':'a'*32,'bob':'b'*32},
            tasks=self.backend,sessions=self.backend,state_path=str(Path(self.temp.name)/'state.db'))
        self.server.gateway=self.gw
        time.sleep(.3)
        self.assertEqual(self.client.status()['state'],'UNKNOWN');self.assertEqual(self.backend.calls,[])

    def test_durable_message_identity(self):
        self.client.send('开始',message_id='m1');self.wait(lambda:len(self.backend.calls)==1)
        with self.gw.lock:
            row=self.gw.db.execute('SELECT state FROM conversations').fetchone()[0]
        self.assertIn('m1',json.loads(row)['messages'])


class PublicBackend(Backend):
    def __init__(self):
        super().__init__()
        self.definition={'sensor':{'type':'std_msgs/msg/String','kind':'stream','external':'input'},
            'telemetry':{'type':'std_msgs/msg/String','kind':'stream','external':'output','capacity':2}}
        self.page={'messages':[],'next_cursor':0,'truncated':False}
    def get(self,identifier):
        if identifier=='task':return {'task':{'plan':{'data_sources':json.loads(json.dumps(self.definition))}}}
        return super().get(identifier)
    def call(self,command,params):
        if command!='session_io':return super().call(command,params)
        action=params.get('action','describe')
        if action=='describe':return {d:{n:dict(v,source=n) for n,v in self.definition.items() if v['external']==a} for d,a in [('inputs','input'),('outputs','output')]}
        if action=='write':
            self.calls.append(params);return {'accepted':True,'delivery':'published'}
        return dict(self.page,messages=[m for m in self.page['messages'] if m['sequence']>params['after']])


class PublicIOTests(unittest.TestCase):
    def setUp(self):
        self.backend=PublicBackend();self.gw=Gateway({'robot':{'task_id':'task'}},{'app':'a'*32,'reader':'b'*32},
            tasks=self.backend,sessions=self.backend,permissions={'app':{'robot':{'inputs':['sensor'],'outputs':['telemetry'],'control':True}},'reader':{'robot':{'outputs':['telemetry']}}})
        self.addCleanup(self.gw.close)
    def wait(self,fn):
        end=time.monotonic()+4
        while time.monotonic()<end:
            if fn():return
            time.sleep(.01)
        self.fail('condition timed out')
    def message(self,**changes):
        return dict({'port':'sensor','message_id':'one','type':'std_msgs/msg/String','data':{'data':'hello'}},**changes)
    def test_grants_validation_and_identity_conflict(self):
        self.assertEqual(self.gw.ports('reader','robot')['inputs'],{})
        for call in (lambda:self.gw.write('reader','robot',self.message()),lambda:self.gw.read('app','robot','sensor'),lambda:self.gw.command('reader','robot','cancel',{})):
            with self.assertRaises(GatewayError) as error:call()
            self.assertEqual(error.exception.status,403)
        for body in (self.message(type='std_msgs/msg/Int32'),self.message(data=None),self.message(timestamp_ms='now')):
            with self.assertRaises(GatewayError) as error:self.gw.write('app','robot',body)
            self.assertEqual(error.exception.status,400)
        self.assertTrue(self.gw.write('app','robot',self.message())['accepted'])
        self.assertTrue(self.gw.write('app','robot',self.message())['duplicate'])
        with self.assertRaises(GatewayError) as error:self.gw.write('app','robot',self.message(data={'data':'changed'}))
        self.assertEqual(error.exception.status,409)
        self.wait(lambda:len(self.backend.calls)==1)
    def test_nonblocking_cursors_gap_and_terminal_state(self):
        self.gw.write('app','robot',self.message());self.wait(lambda:self.backend.calls)
        self.backend.page={'messages':[{'sequence':3,'timestamp_ms':100,'type':'std_msgs/msg/String','data':{'data':'sample'}}],'next_cursor':3,'truncated':True}
        self.wait(lambda:self.gw.read('app','robot','telemetry')['messages'])
        first=self.gw.read('app','robot','telemetry');self.assertTrue(first['truncated'])
        self.assertEqual(first,self.gw.read('app','robot','telemetry'))
        self.assertEqual(self.gw.read('app','robot','telemetry',after=3)['messages'],[])
        self.gw.command('app','robot','cancel',{});self.wait(lambda:self.gw.snapshot('app','robot')['state']=='CANCELLED')
        time.sleep(.15);self.assertEqual(self.gw.snapshot('app','robot')['state'],'CANCELLED')
    def test_session_keeps_its_contract_and_reduced_grants_filter_events(self):
        self.gw.write('app','robot',self.message());self.wait(lambda:self.backend.calls)
        self.backend.definition['sensor']['type']='std_msgs/msg/Int32'
        self.assertEqual(self.gw.ports('app','robot')['inputs']['sensor']['type'],'std_msgs/msg/String')
        with self.gw.lock:
            _,state=self.gw._get('app','robot');self.gw._event(state,'port.data',port='telemetry',message={'data':'private'})
        self.gw.permissions['app']['robot']['outputs']=[]
        self.assertFalse(any(e['type']=='port.data' for e in self.gw.events('app','robot',0)['events']))
    def test_invalid_permissions_do_not_acquire_state_lock(self):
        with tempfile.TemporaryDirectory() as root:
            path=str(Path(root)/'state.db')
            with self.assertRaises(ValueError):Gateway({'robot':{'task_id':'task'}},{'app':'a'*32},state_path=path,permissions={'other':{}})
            other=Gateway({'robot':{'task_id':'task'}},{'app':'a'*32},state_path=path,tasks=self.backend,sessions=self.backend)
            other.close()


class StreamTests(unittest.TestCase):
    def test_incremental_unicode_only_public_question(self):
        payload=json.dumps({'decision':{'kind':'wait','reason':'clarification'},
            'interaction':{'kind':'question','text':'水还是咖啡？🤖','slot_targets':[],'evidence_ids':['e']}},ensure_ascii=True)
        decoder=QuestionText();parts=[]
        for c in payload:parts.append(decoder.feed(c))
        self.assertEqual(''.join(parts),'水还是咖啡？🤖')
        self.assertEqual(QuestionText().feed('{"reasoning":"secret text", "decision":{"kind":"intent"}}'),'')
        self.assertEqual(QuestionText().feed('{"interaction":{"kind":"answer","text":"两瓶水"}}'),'两瓶水')
    def test_sse_rejects_reasoning_as_text_and_tool_calls(self):
        def wire(delta):
            return io.BufferedReader(io.BytesIO(('data: '+json.dumps({'choices':[{'index':0,'delta':delta,'finish_reason':'stop'}]})+'\n\ndata: [DONE]\n\n').encode()))
        out=[]
        content=read_completion(wire({'reasoning_content':'secret','content':'{"decision":{"kind":"wait","reason":"no_change"}}'}),time.monotonic()+2,time.monotonic,20000,out.append)
        self.assertEqual(out,[]);self.assertIn('decision',content)
        with self.assertRaises(ValueError):
            read_completion(wire({'tool_calls':[{'name':'shell'}]}),time.monotonic()+2,time.monotonic,20000)

    def test_sse_progress_and_incomplete_fail_closed(self):
        draft={'decision':{'kind':'wait','reason':'clarification'},'interaction':{
            'kind':'question','text':'喝水吗？','slot_targets':[],'evidence_ids':['e']}}
        text=json.dumps(draft,ensure_ascii=False);lines=[]
        for part in [text[:100],text[100:]]:
            lines.append('data: '+json.dumps({'choices':[{'index':0,'delta':{'content':part}}]})+'\n\n')
        lines.append('data: '+json.dumps({'choices':[{'index':0,'delta':{},'finish_reason':'stop'}]})+'\n\n')
        raw=(''.join(lines)+'data: [DONE]\n\n').encode();out=[]
        self.assertEqual(json.loads(read_completion(io.BufferedReader(io.BytesIO(raw)),time.monotonic()+2,time.monotonic,20000,out.append)),draft)
        self.assertEqual(''.join(out),'喝水吗？')
        with self.assertRaises(ValueError):read_completion(io.BufferedReader(io.BytesIO(raw[:-14])),time.monotonic()+2,time.monotonic,20000)
    def test_media_scope_time_and_magic(self):
        with tempfile.TemporaryDirectory() as root:
            path=Path(root);(path/'ok.png').write_bytes(b'\x89PNG\r\n\x1a\n'+b'fake')
            profile={'image_root':root};stamp=int(time.time()*1000)
            ctx={'inputs':{'image_ref':'ok.png','observed_at_ms':stamp}}
            self.assertIn('data:image/png;base64,',image_parts(ctx,profile)[0]['image_url']['url'])
            for ref in ['../secret','/etc/passwd']:
                with self.assertRaises((ValueError,FileNotFoundError)):image_parts({'inputs':{'image_ref':ref,'observed_at_ms':stamp}},profile)
            with self.assertRaises(ValueError):image_parts({'inputs':{'image_ref':'ok.png','observed_at_ms':0}},profile)
            (path/'link.png').symlink_to(path/'ok.png')
            with self.assertRaises(OSError):image_parts({'inputs':{'image_ref':'link.png','observed_at_ms':stamp}},profile)


if __name__=='__main__':unittest.main()
