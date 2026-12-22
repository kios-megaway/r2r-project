"""Real Daemon/Workers: dynamic reception without mock scheduler shortcuts."""
import copy
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest
import uuid
import yaml
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'python_runtime'))
from r2r import SessionClient
from test_task_control_e2e import BUILD, port, wait

EXAMPLE=Path(__file__).resolve().parents[2]/'examples/reception_arbitration'

class ArbitrationE2E(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory(prefix='r2r-arbitration-')
        self.root=Path(self.temp.name);root=self.root
        (root/'primitives').mkdir()
        names=[]
        for p in (EXAMPLE/'primitives').glob('*.py'):
            (root/'primitives'/p.name).write_bytes(p.read_bytes());names.append(p.stem.replace('_','.'))
        arbiter=EXAMPLE.parents[1]/'primitives/python/R2R_Core_ConversationalArbiter.py'
        (root/'primitives'/arbiter.name).write_bytes(arbiter.read_bytes())
        names.append('R2R.Core.ConversationalArbiter')
        output=Path(__file__).with_name('fixtures')/'R2R_Test_ConversationOutput.py'
        (root/'primitives'/output.name).write_bytes(output.read_bytes())
        names.append('R2R.Test.ConversationOutput')
        observation=Path(__file__).with_name('fixtures')/'R2R_Test_Observation.py'
        (root/'primitives'/observation.name).write_bytes(observation.read_bytes())
        names.append('R2R.Test.Observation')
        for source in (Path(__file__).with_name('fixtures')/'R2R_Test_CameraBroadcast.py',
                       EXAMPLE.parents[1]/'primitives/python/R2R_Perception_CameraObservation.py'):
            (root/'primitives'/source.name).write_bytes(source.read_bytes())
            names.append(source.stem.replace('_','.'))
        for source in (Path(__file__).with_name('fixtures')/'R2R_Test_PresenceFeed.py',
                       EXAMPLE.parents[1]/'primitives/python/R2R_Perception_PresenceEvents.py'):
            (root/'primitives'/source.name).write_bytes(source.read_bytes())
            names.append(source.stem.replace('_','.'))
        for name in ('R2R_Test_MonitorCamera.py','R2R_Test_IntegratedArbiter.py',
                     'R2R_Test_PortSensor.py','R2R_Test_PortArbiter.py','R2R_Test_PortSink.py'):
            source=Path(__file__).with_name('fixtures')/name
            (root/'primitives'/name).write_bytes(source.read_bytes())
            names.append(source.stem.replace('_','.'))
        manifest={'uuid':'arb_'+uuid.uuid4().hex,'morphology':{'type':'Generic'},
            'capabilities':[{'id':name,'implementations':[{'name':'python','driver':'python','profiles':[
                {'name':'default','quality':1.,'costs':{'latency':.01,'energy':0,'compute':.01}}]}]} for name in names]}
        (root/'manifest.json').write_text(json.dumps(manifest))
        config={'security': {'local_auth': False}, 'node':{'manifest_path':'manifest.json','log_level':'info'},
            'network':{'interface_ip':'127.0.0.1','zenoh':{'mode':'peer','connect':[],'listen_port':port()},'visualization':{'port':port()}},
            'tasks':{'config_path':'tasks.json','journal_dir':str(root/'sessions')},
            'extensions':{'python_primitive_dir':str(root/'primitives'),'worker_pool_size':getattr(self,'worker_count',6),'worker_pool_min':getattr(self,'worker_count',6),'worker_pool_max':getattr(self,'worker_count',6)},
            'collaboration':{'bidding_window_ms':20,'silent_threshold':0,'safety':{'min_battery_soc':0}},
            'time_sync':{'enabled':False},'daemon':{'socket_path':str(root/'daemon.sock')}}
        (root/'node.json').write_text(json.dumps(config));(root/'tasks.json').write_text('{"tasks":[]}')
        env=dict(os.environ,R2R_STATE_FILE=str(root/'state.json'),XDG_STATE_HOME=str(root/'state'),XDG_CONFIG_HOME=str(root/'config'),R2R_WEBSOCKET_HOST='127.0.0.1')
        env['R2R_ARBITRATION_PROFILES']=str(root/'profiles.json')
        env['R2R_TEST_MODEL_KEY']='test-deployment-key'
        env['PYTHONHOME']=os.environ.get('R2R_TEST_PYTHON_HOME','/usr/local')
        for k in ['R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN']:env.pop(k,None)
        self.log=open(root/'daemon.log','a')
        self.proc=subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=self.log,stderr=subprocess.STDOUT,start_new_session=True)
        def ready():
            if self.proc.poll() is not None:raise RuntimeError((root/'daemon.log').read_text()[-10000:])
            try:return self.call('status').get('ready')
            except OSError:return False
        wait(ready)
        self.plan=yaml.safe_load((EXAMPLE/'tasks.yaml').read_text())['tasks'][0]
        self.plan['input']={'activity_report':str(root/'activity.jsonl'),'arbiter_report':str(root/'arbiter.jsonl')}

    def tearDown(self):
        if hasattr(self,'proc'):
            try:os.killpg(self.proc.pid,signal.SIGTERM);self.proc.wait(timeout=10)
            except (ProcessLookupError,subprocess.TimeoutExpired):
                try:os.killpg(self.proc.pid,signal.SIGKILL);self.proc.wait()
                except ProcessLookupError:pass
        if hasattr(self,'log'):self.log.close()
        # Retain failing run evidence outside the workspace.
        failed=any(test is self for test,_ in self._outcome.result.failures+self._outcome.result.errors)
        if failed or os.environ.get("R2R_KEEP_ARBITRATION_TESTS"):
            import shutil
            target=Path('/tmp/r2r-arbitration-last-run-'+self._testMethodName);shutil.rmtree(target,ignore_errors=True);shutil.copytree(self.root,target)
        self.temp.cleanup()

    def call(self,command,params=None,success=True):
        body=json.dumps({'command':command,'params':params or {}}).encode()
        with socket.socket(socket.AF_UNIX) as client:
            client.settimeout(15);client.connect(str(self.root/'daemon.sock'));client.sendall(struct.pack('!I',len(body))+body)
            def read(n):
                data=b''
                while len(data)<n:
                    part=client.recv(n-len(data))
                    if not part:raise EOFError(command)
                    data+=part
                return data
            result=json.loads(read(struct.unpack('!I',read(4))[0]))
        if success is None:
            # Admission queries may reject an event (identity/backpressure). A
            # refusal now uses the same failure envelope as every other command.
            self.assertEqual(result['success'],result['data']['accepted'],result)
            if not result['success']:
                self.assertEqual(result['error']['details'],result['data'])
                self.assertTrue(result['error']['code'])
            return result['data']
        self.assertEqual(result['success'],success,result)
        return result.get('data',{}) if success else result

    def conversational_plan(self):
        return {'id':'conversation_test','name':'conversation test',
            'event_sources':{'speech':{'kind':'event','binding':'test.text'}},
            'arbitration':{'primitive':'R2R.Core.ConversationalArbiter','params':{'profile':'test'},
                'event_sources':['speech'],'timeout_ms':3000},
            'services':{'robot':self.plan['services']['robot']},
            'input':self.plan['input'],
            'steps':[{'step_id':'drink','name':'饮品服务','description':'递送已选择的饮品',
                'on_intent':['drink'],'slots':{'beverage':{'type':'string','enum':['water','coffee'],'required':True,
                    'description':'用户选择的饮品'}},
                'steps':[{'step_id':'deliver','service':'robot','devices':['robot01.arm'],
                    'request':{'operation':'device','command':{'from':'context.intent.slots'},'duration_ms':30}}]}]}

    def peer_plan(self):
        plan=self.conversational_plan();plan['graph_version']=2
        model=json.loads((self.root/'profiles.json').read_text())['profiles']['test']
        plan.pop('arbitration')
        plan['event_sources']={'speech':{},'operator':{}}
        plan['arbitrators']={'reception':{'model':model,'event_sources':['speech']},
                            'operator':{'model':model,'event_sources':['operator']}}
        plan['steps'][0]['arbiter']='reception'
        other=copy.deepcopy(plan['steps'][0]);other.update(step_id='inspect',on_intent=True,arbiter='operator')
        plan['steps'].append(other)
        return plan

    def test_start_receipt_makes_session_immediately_queryable(self):
        from r2r import TaskClient
        tasks = TaskClient(socket_path=str(self.root / 'daemon.sock'))
        sessions = SessionClient(socket_path=str(self.root / 'daemon.sock'))
        plan = copy.deepcopy(self.plan)
        tasks.register(plan)
        for first_query in ('inspect', 'events', 'get'):
            for attempt in range(2):
                with self.subTest(first_query=first_query, attempt=attempt):
                    receipt = tasks.run(plan['id'])
                    self.assertEqual(receipt['launch_state'], 'STARTED')
                    sid = receipt['session_id']
                    try:
                        # Query immediately: a successful receipt must already have a journal entry.
                        getattr(sessions, first_query)(sid)
                        snapshot = sessions.inspect(sid)
                        self.assertEqual(snapshot['session_id'], sid)
                        self.assertTrue(snapshot['live'])
                        page = sessions.events(sid, limit=100)
                        first = page['events'][0]
                        self.assertEqual(first['status'], 'SESSION_STARTED')
                        self.assertEqual(first['session_id'], sid)
                        self.assertEqual(first['task_name'], plan['id'])
                        self.assertEqual(first['step_id'], '')
                        self.assertEqual(first['journal_cursor'], 1)
                        report = sessions.get(sid)
                        self.assertEqual(report['summary']['status'], 'RUNNING')
                        self.assertEqual(report['summary']['session_id'], sid)
                        self.assertGreater(report['summary']['started_us'], 0)
                        self.assertIn(sid, {row['session_id'] for row in sessions.list()['sessions']})
                    finally:
                        sessions.cancel(sid)
                        self.assertEqual(sessions.wait(sid, timeout=10)['summary']['status'], 'CANCELLED')
                    self.assertFalse(sessions.inspect(sid)['live'])
                    self.assertEqual(sum(event['status'] == 'SESSION_STARTED'
                                         for event in self.events(sid)), 1)
        for command in ('session_inspect', 'session_events', 'session_report'):
            response = self.call(command, {'session_id': 'missing_session'}, success=False)
            self.assertEqual(response['error']['code'], 'SESSION_NOT_FOUND')

    def test_public_data_sources_route_peer_intent_leaf_without_event_sources(self):
        def responder(event,context):
            if event['source']=='__lifecycle':return {'decision':{'kind':'wait','reason':'no_change'}}
            return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'coffee'}}}
        calls,_,_=self.model_server(responder=responder)
        plan=self.peer_plan();plan.pop('event_sources')
        for binding in plan['arbitrators'].values():binding.pop('event_sources')
        plan['data_sources']={
            'dialogue':{'type':'r2r_msgs/msg/Prompt','external':'input','target':'arbitrators.reception'},
            'reply':{'type':'r2r_msgs/msg/Json','external':'output','target':'arbitration'}}
        first=plan['steps'][0];leaf=first.pop('steps')[0];leaf.pop('step_id');first.update(leaf);first.pop('on_intent')
        sid=self.launch(plan)
        message={'type':'r2r_msgs/msg/Prompt','message_id':'unified_1','data':{'text':'coffee','images':[],'image_urls':[]}}
        admission=self.call('session_io',{'session_id':sid,'action':'write','port':'dialogue','message':message})
        self.assertTrue(admission['accepted'])
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.assertTrue(self.call('session_io',{'session_id':sid,'action':'write','port':'dialogue','message':message})['duplicate'])
        self.assertTrue(all(c['context']['contract']['arbiter']=='reception' for c in calls))
        self.assertEqual(calls[0]['event']['data']['text'],'coffee')
        self.assertEqual(self.report(sid)['summary']['status'],'RUNNING')
        self.assertFalse(self.call('session_debug',{'session_id':sid}).get('enabled',False))
        self.call('cancel',{'session_id':sid});self.terminal(sid)
        self.assertFalse(self.call('session_io',{'session_id':sid,'action':'write','port':'dialogue','message':dict(message,message_id='after_close')},success=None)['accepted'])

    def test_external_event_and_internal_calls_share_service_with_compact_requests(self):
        plan=copy.deepcopy(self.plan)
        plan['graph_version']=2
        plan['input']['command']={'data':'coffee'}
        plan['data_sources']={'commands':{'type':'std_msgs/msg/String','external':'input'}}
        dialogue=plan['services']['dialogue']
        dialogue['params']['report_path']='${input.activity_report}'
        plan['services']={'dialogue':dialogue,
            'incoming':{'on_event':{"trigger":'commands'},
                'steps':[{'step_id':'answer','service':'dialogue',
                    'request':{'operation':'ask_drink','slots':{'beverage':'${request.data}'}}}],
                'result':{'ready':'${steps.answer.result.ready}'}},
            'prepare':{'steps':[{'step_id':'prepare','service':'dialogue','request':{'operation':'greet'}}],
                'result':{'data':'${request.beverage}'}}}
        plan['steps']=[
            {'step_id':'prepare','service':'prepare','request':{'beverage':'water'}},
            {'step_id':'internal','service':'incoming','request':'${steps.prepare.result}'},
            {'step_id':'configured','service':'incoming','depends_on':'internal','request':'${input.command}'},
            copy.deepcopy(self.plan['steps'][-1])]
        sid=self.launch(plan)
        def starts():
            return [r for r in self.lines('activity.jsonl') if r.get('phase')=='start' and r.get('op')=='ask_drink']
        wait(lambda:len(starts())==2)
        self.assertEqual([r['slots']['beverage'] for r in starts()],['water','coffee'])
        for index,beverage in enumerate(('water','coffee')):
            message={'message_id':'command_'+str(index),'type':'std_msgs/msg/String','data':{'data':beverage}}
            response=self.call('session_io',{'session_id':sid,'action':'write','port':'commands','message':message})
            self.assertTrue(response['accepted'])
            wait(lambda:len(starts())==3+index)
            self.assertTrue(self.call('session_io',{'session_id':sid,'action':'write','port':'commands','message':message})['duplicate'])
        time.sleep(.1)
        rows=starts()
        self.assertEqual([r['slots']['beverage'] for r in rows],['water','coffee','water','coffee'])
        self.assertEqual(len({r['load_id'] for r in rows}),1)
        self.assertFalse(any(e['status']=='COMPOSITION_EVENT_FAILED' for e in self.events(sid)))
        self.assertEqual(self.report(sid)['summary']['status'],'RUNNING')
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_public_stream_data_sources_bridge_ordinary_primitive_without_debug(self):
        plan=self.port_plan(arbitration=False)
        plan['services'].pop('sensor')
        plan['steps']=[]
        plan['data_sources']={
            'sensor_bus':{'kind':'stream','type':'std_msgs/msg/String','external':'input'},
            'telemetry_bus':{'kind':'stream','type':'std_msgs/msg/String','external':'output','capacity':2}}
        sid=self.launch(plan)
        wait(lambda:any(v['kind']=='setup' for v in self.lines('ports.jsonl')))
        def write(mid,text):
            return self.call('session_io',{'session_id':sid,'action':'write','port':'sensor_bus',
                'message':{'message_id':mid,'type':'std_msgs/msg/String','data':{'data':text}}},success=None)
        time.sleep(.2)
        self.assertTrue(write('s1','one')['accepted'])
        def output():
            page=self.call('session_io',{'session_id':sid,'action':'read','port':'telemetry_bus'})
            return page if page['messages'] else None
        first=wait(output)
        self.assertEqual(first['messages'][0]['data'],{'data':'configured:one'})
        self.assertTrue(write('s1','one')['duplicate'])
        self.assertFalse(write('s1','changed')['accepted'])
        cursor=first['next_cursor']
        for i in range(2,6):write('s'+str(i),str(i));time.sleep(.09)
        page=wait(lambda:(p if (p:=output()) and p['next_cursor']>=5 else None))
        self.assertTrue(page['truncated']);self.assertEqual(len(page['messages']),2)
        self.assertEqual(self.call('session_io',{'session_id':sid,'action':'read','port':'telemetry_bus'})['messages'],page['messages'])
        self.assertTrue(self.call('session_io',{'session_id':sid,'action':'read','port':'telemetry_bus','after':cursor})['truncated'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)
        self.assertTrue(self.call('session_io',{'session_id':sid,'action':'read','port':'telemetry_bus'})['closed'])
        self.assertFalse(write('closed','no')['accepted'])

    def test_public_stream_keeps_internal_consumers_and_source_references(self):
        plan=self.port_plan(arbitration=True)
        plan['data_sources']={'telemetry_bus':{'kind':'stream','type':'std_msgs/msg/String',
            'external':'output','delivery':'latest','max_age_ms':3000}}
        plan['steps'][0]['steps'][1]['request']['text']='${data_sources.telemetry_bus.data}'
        sid=self.launch(plan)
        def output():
            page=self.call('session_io',{'session_id':sid,'action':'read','port':'telemetry_bus'})
            return page if page['messages'] else None
        wait(output)
        for turn in ('first','second'):
            self.send(sid,turn,source='speech')
            count=1 if turn=='first' else 2
            wait(lambda:len([r for r in self.lines('ports.jsonl') if r['kind']=='serve'])>=count)
            self.assertTrue(output()['messages'])
        rows=self.lines('ports.jsonl')
        self.assertEqual(len([r for r in rows if r['kind']=='sink']),2)
        self.assertTrue(all(r['echo'].startswith(('first:','second:')) for r in rows if r['kind']=='serve'))
        self.assertTrue(all(r['sources']['telemetry_bus']['data']['data'] for r in rows if r['kind']=='arbitrate'))
        self.assertFalse(self.call('session_debug',{'session_id':sid}).get('enabled',False))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_public_stream_latest_preserves_source_time_with_out_of_order_input(self):
        plan=self.port_plan(arbitration=True)
        plan['services'].pop('sensor')
        plan['data_sources']={'sensor_bus':{'kind':'stream','type':'std_msgs/msg/String',
            'external':'input','delivery':'latest','max_age_ms':5000}}
        sid=self.launch(plan)
        wait(lambda:any(r['kind']=='setup' for r in self.lines('ports.jsonl')))
        time.sleep(.15)
        stamp=int(time.time()*1000)-100
        for mid,text,when in [('new','newest',stamp),('old','older',stamp-1000)]:
            result=self.call('session_io',{'session_id':sid,'action':'write','port':'sensor_bus',
                'message':{'message_id':mid,'type':'std_msgs/msg/String','timestamp_ms':when,'data':{'data':text}}})
            self.assertTrue(result['accepted']);time.sleep(.1)
        self.send(sid,'inspect',source='speech')
        wait(lambda:any(r['kind']=='arbitrate' for r in self.lines('ports.jsonl')))
        sample=next(r for r in self.lines('ports.jsonl') if r['kind']=='arbitrate')['sources']['sensor_bus']
        self.assertEqual(sample['timestamp_ms'],stamp)
        self.assertEqual(sample['data'],{'data':'newest'})
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_unified_http_input_and_async_model_output(self):
        from r2r.interaction_gateway import Gateway,HTTPServer
        from r2r.interaction import InteractionClient
        from r2r import TaskClient
        import threading
        _,entered,release=self.model_server(stream=True)
        plan=self.conversational_plan();plan['graph_version']=2;plan.pop('event_sources');plan['arbitration'].pop('event_sources');plan['arbitration']['timeout_ms']=12000
        plan['data_sources']={'dialogue':{'type':'r2r_msgs/msg/Prompt','external':'input','target':'arbitration'},
            'reply':{'type':'r2r_msgs/msg/Json','external':'output','target':'arbitration'}}
        leaf=plan['steps'][0].pop('steps')[0];leaf.pop('step_id');plan['steps'][0].update(leaf);plan['steps'][0].pop('on_intent');plan['arbitrators']={'reception':plan.pop('arbitration')};plan['data_sources']['dialogue']['target']='arbitrators.reception';plan['steps'][0]['arbiter']='reception'
        tasks=TaskClient(socket_path=str(self.root/'daemon.sock'));tasks.register(plan)
        gateway=Gateway({'robot':{'task_id':plan['id']}},{'app':'a'*32,'reader':'b'*32},
            socket_path=str(self.root/'daemon.sock'),state_path=str(self.root/'unified.db'),
            permissions={'app':{'robot':{'inputs':['dialogue'],'outputs':['reply'],'control':True}},'reader':{'robot':{'outputs':['reply']}}})
        server=HTTPServer(('127.0.0.1',0),gateway);thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
        def cleanup():
            release.set();server.shutdown();server.server_close();gateway.close();thread.join(3)
        self.addCleanup(cleanup)
        client=InteractionClient(f'http://127.0.0.1:{server.server_port}/v1/agents/robot',token='a'*32)
        self.assertEqual(set(client.ports()['inputs']),{'dialogue'})
        start=time.monotonic();self.assertTrue(client.send('来点喝的',message_id='http_1')['accepted']);self.assertLess(time.monotonic()-start,.6)
        self.assertTrue(entered.wait(8))
        def received(kind):
            return any(json.loads(m['data']['json'])['kind']==kind for m in client.read('reply')['messages'])
        wait(lambda:received('text.delta'));self.assertEqual(client.status()['state'],'THINKING')
        release.set();wait(lambda:received('text.commit'))
        self.assertTrue(any(e['type']=='port.data' for e in client.poll()['events']))
        client.cancel();wait(lambda:client.status()['state']=='CANCELLED')
        sid=gateway.threads['app:robot']['session_id']
        def archived():
            page=self.call('session_io',{'session_id':sid,'action':'read','port':'reply'})
            return page if page.get('closed') and page['messages'] else None
        page=wait(archived)
        self.assertTrue(any(json.loads(m['data']['json'])['kind']=='text.commit' for m in page['messages']))

    def test_peer_arbitrators_route_and_isolate_contracts_without_wrapping(self):
        def responder(event,context):
            if event['source']=='__lifecycle':return {'decision':{'kind':'wait','reason':'no_change'}}
            name=next(iter(context['contract']['intents']))
            return {'decision':{'kind':'intent','intent':name,'slots':{'beverage':'water'}}}
        calls,_,_=self.model_server(responder=responder)
        sid=self.launch(self.peer_plan())
        self.send(sid,'water',source='speech');self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.send(sid,'check',source='operator');self.expect(sid,'ACTIVITY_COMPLETED','inspect')
        for request in calls:
            ctx=request['context'];arbiter=ctx['contract']['arbiter']
            self.assertEqual(set(ctx['contract']['intents']),{'drink'} if arbiter=='reception' else {'inspect'})
            self.assertEqual(ctx['allowed_intents'],['drink'] if arbiter=='reception' else ['inspect'])
            if request['event']['source']=='__lifecycle':
                self.assertEqual(request['event']['data']['intent'],'drink' if arbiter=='reception' else 'inspect')
        completed=[e['result'].get('activity',e['result']) for e in self.events(sid) if e['status']=='ACTIVITY_COMPLETED']
        self.assertEqual([e['intent'] for e in completed],['drink','inspect'])
        self.assertFalse(any(e['status']=='COMPOSITION_STARTED' for e in self.events(sid)))
        contract=self.call('arbitration_describe',{'session_id':sid,'scope_path':'/task/arbitrators/operator'})
        self.assertEqual(set(contract['intents']),{'inspect'})
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_peer_arbitrators_overlap_uses_explicit_priority_and_single_admission(self):
        def responder(event,context):
            if event['source']=='__lifecycle':return {'decision':{'kind':'wait','reason':'no_change'}}
            if context['contract']['arbiter']=='operator':return {'decision':{'kind':'unhandled'}}
            return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
        calls,_,_=self.model_server(responder=responder)
        plan=self.peer_plan();plan['arbitrators']['operator'].update(event_sources=['speech'],priority=10)
        sid=self.launch(plan)
        self.send(sid,'water',source='speech');self.expect(sid,'ACTIVITY_COMPLETED','drink')
        incoming=[c['context']['contract']['arbiter'] for c in calls if c['event']['source']=='speech']
        self.assertEqual(incoming[-1],'reception')
        self.assertTrue(all(name=='operator' for name in incoming[:-1]))
        self.assertEqual(sum(e['status']=='ACTIVITY_COMPLETED' for e in self.events(sid)),1)
        self.assertFalse(self.seen(sid,'ACTIVITY_COMPLETED','inspect'))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_peer_arbitrators_cannot_invoke_another_owners_intent(self):
        calls,_,_=self.model_server(responder=lambda event,context:
            {'decision':{'kind':'intent','intent':'inspect','slots':{'beverage':'water'}}})
        sid=self.launch(self.peer_plan())
        self.send(sid,'water',source='speech');self.expect(sid,'ARBITRATION_ERROR')
        self.assertFalse(self.seen(sid,'DEVICE_GRANTED'))
        self.assertFalse(self.seen(sid,'ACTIVITY_COMPLETED'))
        self.assertEqual(calls[0]['context']['allowed_intents'],['drink'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_peer_arbitrator_cannot_cancel_sibling_activity(self):
        target={'id':None}
        def responder(event,context):
            if event['source']=='__lifecycle':return {'decision':{'kind':'wait','reason':'no_change'}}
            if context['contract']['arbiter']=='reception':
                return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
            return {'decision':{'kind':'cancel','target':target['id'],'reason':'forged peer target'}}
        calls,_,_=self.model_server(responder=responder)
        plan=self.peer_plan();plan['steps'][0]['steps'][0]['request']['duration_ms']=3000
        sid=self.launch(plan)
        self.send(sid,'water',source='speech')
        target['id']=wait(lambda:(self.call('session_inspect',{'session_id':sid}).get('arbitration') or {}).get('context',{}).get('current'))['instance_id']
        self.send(sid,'cancel sibling',source='operator');self.expect(sid,'ARBITRATION_ERROR')
        self.assertFalse(self.seen(sid,'ACTIVITY_CANCELLED','drink'))
        supplied=[c['context'] for c in calls if c['event']['source']=='operator']
        self.assertTrue(supplied)
        self.assertTrue(all(c['current'] is None for c in supplied))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_peer_arbitrators_high_priority_consumer_stops_dispatch(self):
        def responder(event,context):
            if event['source']=='__lifecycle':return {'decision':{'kind':'wait','reason':'no_change'}}
            return {'decision':{'kind':'intent','intent':'inspect','slots':{'beverage':'water'}}}
        calls,_,_=self.model_server(responder=responder)
        plan=self.peer_plan();plan['arbitrators']['operator'].update(event_sources=['speech'],priority=10)
        sid=self.launch(plan)
        self.send(sid,'inspect',source='speech');self.expect(sid,'ACTIVITY_COMPLETED','inspect')
        incoming=[c['context']['contract']['arbiter'] for c in calls if c['event']['source']=='speech']
        self.assertTrue(incoming)
        self.assertEqual(set(incoming),{'operator'})
        self.assertFalse(self.seen(sid,'ACTIVITY_COMPLETED','drink'))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_peer_arbitrators_nested_scope_keeps_original_workflow_paths(self):
        def responder(event,context):
            if event['source']=='__lifecycle':return {'decision':{'kind':'wait','reason':'no_change'}}
            name=next(iter(context['contract']['intents']))
            return {'decision':{'kind':'intent','intent':name,'slots':{'beverage':'water'}}}
        calls,_,_=self.model_server(responder=responder)
        plan=self.peer_plan()
        plan['steps']=[{'step_id':'reception_floor','arbitrators':plan.pop('arbitrators'),'steps':plan.pop('steps')}]
        sid=self.launch(plan)
        self.send(sid,'drink',source='speech');self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.send(sid,'inspect',source='operator');self.expect(sid,'ACTIVITY_COMPLETED','inspect')
        business=[c for c in calls if c['event']['source']!='__lifecycle']
        self.assertEqual({c['context']['contract']['scope_path'] for c in business},
            {'/task/steps/reception_floor/arbitrators/reception','/task/steps/reception_floor/arbitrators/operator'})
        self.assertEqual({v['scope_path'] for c in business for v in c['context']['contract']['intents'].values()},
            {'/task/steps/reception_floor/steps/drink','/task/steps/reception_floor/steps/inspect'})
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_peer_arbitrator_cannot_update_sibling_activity(self):
        target={'id':None}
        def responder(event,context):
            if event['source']=='__lifecycle':return {'decision':{'kind':'wait','reason':'no_change'}}
            if context['contract']['arbiter']=='reception':
                return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
            return {'decision':{'kind':'update','target':target['id'],'slots':{'beverage':'coffee'}}}
        calls,_,_=self.model_server(responder=responder)
        plan=self.peer_plan();plan['steps'][0]['steps'][0]['request']['duration_ms']=3000
        sid=self.launch(plan)
        self.send(sid,'water',source='speech')
        target['id']=wait(lambda:(self.call('session_inspect',{'session_id':sid}).get('arbitration') or {}).get('context',{}).get('current'))['instance_id']
        self.send(sid,'update sibling',source='operator')
        error=self.expect(sid,'ARBITRATION_ERROR')['result']
        self.assertEqual(error['arbiter'],'operator')
        self.assertEqual(error['scope_path'],'/task/arbitrators/operator')
        state=self.call('session_inspect',{'session_id':sid})['arbitration']['context']
        self.assertEqual(state['current']['slots']['beverage'],'water')
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_compact_task_matches_explicit_task_without_preparation(self):
        calls,_,_=self.model_server(responder=lambda event,context:
            {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
            if event.get('source')=='speech' else {'decision':{'kind':'wait','reason':'no_change'}})
        compact=yaml.safe_load((EXAMPLE/'compact.yaml').read_text())['tasks'][0]
        compact['arbitrators']['reception']['params']['model']=json.loads((self.root/'profiles.json').read_text())['profiles']['test']
        compact['services']['receptionist']['params']={'report_path':str(self.root/'activity.jsonl')}
        explicit=copy.deepcopy(compact)
        explicit['arbitration']=explicit.pop('arbitrators')['reception']
        explicit.pop('data_sources')
        explicit['event_sources']={'speech':{'kind':'event','binding':'speech'}}
        entry=explicit['steps'][0];entry.pop('arbiter')
        child={key:entry.pop(key) for key in ('service','request')}
        child['step_id']='run';entry['steps']=[child]
        explicit['arbitration'].update(event_sources=['speech'],timeout_ms=5000,on_error='hold')
        explicit['steps'][0].update(on_intent=['drink'],resume={'mode':'after_step'},
            transition={'mode':'insert','after_success':'resume','after_failure':'hold'})
        for mode,plan in [('compact',compact),('explicit',explicit)]:
            with self.subTest(mode=mode):
                validation=self.call('validate_plan',{'plan':plan})
                self.assertTrue(validation['valid'],validation)
                self.assertFalse([i for i in validation['issues'] if i['code']=='legacy-arbitration-preparation'])
                before=len(calls)
                sid=self.launch(plan)
                self.send(sid,'water',source='speech')
                self.expect(sid,'ACTIVITY_COMPLETED','drink')
                self.assertGreater(len(calls),before)
                self.assertTrue(all('inputs' not in c['context'] for c in calls[before:]))
                self.assertFalse([e for e in self.events(sid) if e['status']=='COMPOSITION_STARTED'])
                self.call('cancel',{'session_id':sid});self.terminal(sid)
        starts=[row for row in self.lines('activity.jsonl') if row.get('phase')=='start']
        self.assertEqual(len(starts),2)
        self.assertEqual([row['op'] for row in starts],['ask_drink','ask_drink'])
        self.assertEqual([row['slots'] for row in starts],[{'beverage':'water'}]*2)

    def test_model_config_stays_in_arbitration_for_custom_service(self):
        calls,_,_=self.model_server(responder=lambda event,context:
            {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
            if event.get('source')=='speech' else {'decision':{'kind':'wait','reason':'no_change'}})
        plan=self.conversational_plan()
        plan['services']['brain']={'primitive':'R2R.Test.IntegratedArbiter'}
        plan['arbitration']={'service':'brain',
            'model':json.loads((self.root/'profiles.json').read_text())['profiles']['test']}
        sid=self.launch(plan)
        self.send(sid,'water',source='speech')
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.assertTrue(calls)
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_legacy_preparation_warns_but_keeps_its_behavior(self):
        self.model_server()
        plan=self.conversational_plan()
        plan['arbitration']['inputs']={'text':{'from':'event.data.text','default':''}}
        result=self.call('validate_plan',{'plan':plan})
        self.assertTrue(result['valid'],result)
        issues=[i for i in result['issues'] if i['code']=='legacy-arbitration-preparation']
        self.assertEqual(len(issues),1)
        self.assertEqual(issues[0]['severity'],'warning')
        sid=self.launch(plan)
        self.send(sid,'coffee',source='speech')
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.assertTrue(any(e['status']=='COMPOSITION_STARTED' for e in self.events(sid)))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def model_server(self, slow=False, forward=False, responder=None, stream=False):
        from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
        import threading
        calls=[];first=threading.Event();release=threading.Event()
        self.model_requests=[]
        class Model(BaseHTTPRequestHandler):
            def log_message(self,*args):pass
            def do_POST(handler):
                request=json.loads(handler.rfile.read(int(handler.headers['Content-Length'])))
                self.model_requests.append(request)
                content=request['messages'][1]['content']
                supplied=json.loads(content[0]['text'] if isinstance(content,list) else content);calls.append(supplied)
                with (self.root/'model-contexts.jsonl').open('a') as log:log.write(json.dumps(supplied)+'\n')
                event,context=supplied['event'],supplied['context']
                if slow and len(calls)==1:
                    first.set();release.wait(timeout=5)
                if responder is not None:
                    value=responder(event,context)
                elif forward:
                    value={'decision':{'kind':'unhandled'}}
                elif event['source']=='__lifecycle' or context.get('current'):
                    value={'decision':{'kind':'wait','reason':'no_change'}}
                elif 'coffee' in json.dumps(context['input_events']):
                    value={'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'coffee'}}}
                elif event['data'].get('text')=='malformed':
                    value={'decision':{'kind':'intent','intent':'forged_action'}}
                else:
                    value={'decision':{'kind':'wait','reason':'clarification'},
                        'draft':{'intent':'drink','partial_slots':{},'evidence_ids':[event['event_id']]},
                        'interaction':{'kind':'question','text':'喝水还是咖啡？','slot_targets':['beverage'],
                            'evidence_ids':[event['event_id']]}}
                content=json.dumps(value)
                if stream:
                    handler.send_response(200);handler.send_header('Content-Type','text/event-stream');handler.end_headers()
                    def chunk(text,finish=None):
                        data={'choices':[{'index':0,'delta':{'content':text},'finish_reason':finish}]}
                        handler.wfile.write(('data: '+json.dumps(data)+'\n\n').encode());handler.wfile.flush()
                    chunk(content[:-4]);first.set();release.wait(5)
                    chunk(content[-4:],'stop');handler.wfile.write(b'data: [DONE]\n\n');handler.wfile.flush()
                else:
                    response=json.dumps({'choices':[{'finish_reason':'stop','message':{'content':content}}]}).encode()
                    handler.send_response(200);handler.send_header('Content-Length',str(len(response)));handler.end_headers()
                    handler.wfile.write(response)
        server=ThreadingHTTPServer(('127.0.0.1',0),Model)
        thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
        def close():
            release.set();server.shutdown();server.server_close();thread.join(timeout=3)
        self.addCleanup(close)
        (self.root/'profiles.json').write_text(json.dumps({'profiles':{'test':{
            'endpoint':'http://127.0.0.1:'+str(server.server_port)+'/chat','model':'test-model',
            'api_key_env':'R2R_TEST_MODEL_KEY','timeout_ms':10000 if stream else 2000,'stream':stream}}}))
        return calls,first,release

    def test_http_gateway_hides_runtime_session_and_streams(self):
        from r2r.interaction_gateway import Gateway, HTTPServer
        from r2r.interaction import InteractionClient
        from r2r import TaskClient
        import threading
        def responder(event,context):
            if 'coffee' in event.get('data',{}).get('text',''):
                return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'coffee'}}}
            return {'decision':{'kind':'wait','reason':'clarification'},
                'draft':{'intent':'drink','partial_slots':{},'evidence_ids':[event['event_id']]},
                'interaction':{'kind':'question','text':'水还是咖啡？','slot_targets':['beverage'],'evidence_ids':[event['event_id']]}}
        _,entered,release=self.model_server(responder=responder,stream=True)
        plan=self.conversational_plan();plan['arbitration']['timeout_ms']=12000
        tasks=TaskClient(socket_path=str(self.root/'daemon.sock'));tasks.register(plan)
        gateway=Gateway({'reception':{'task_id':plan['id'],'source':'speech'}},{'app':'a'*32},
            socket_path=str(self.root/'daemon.sock'),state_path=str(self.root/'gateway.db'))
        server=HTTPServer(('127.0.0.1',0),gateway)
        thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
        def cleanup():
            release.set();server.shutdown();server.server_close();gateway.close();thread.join(3)
        self.addCleanup(cleanup)
        client=InteractionClient(f'http://127.0.0.1:{server.server_port}/v1/agents/reception',token='a'*32)
        start=time.monotonic();receipt=client.send('来点喝的',message_id='input_1')
        self.assertLess(time.monotonic()-start,.5);self.assertTrue(receipt['accepted'])
        self.assertNotIn('session_id',receipt)
        self.assertTrue(entered.wait(8))
        wait(lambda:any(e['type']=='text.delta' for e in client.poll()['events']))
        self.assertEqual(client.status()['state'],'THINKING')
        release.set();wait(lambda:client.status()['state']=='WAITING_INPUT')
        self.assertTrue(any(e['type']=='text.commit' for e in client.poll()['events']))
        client.send('coffee',message_id='input_2')
        wait(lambda:bool(self.lines('activity.jsonl')) and any(x.get('op')=='device' for x in self.lines('activity.jsonl')))
        self.assertTrue(client.send('coffee',message_id='input_2')['duplicate'])
        client.cancel();wait(lambda:client.status()['state']=='CANCELLED')

    def test_inline_task_vlm_observes_camera_without_profile_file(self):
        def responder(event,context):
            if not context.get('evidence'):
                return {'decision':{'kind':'observe','observation':'scene'}}
            return {'decision':{'kind':'wait','reason':'no_change'},'interaction':{
                'kind':'answer','text':'已取得相机画面。','evidence_ids':[context['evidence'][0]['evidence_id']]}}
        self.model_server(responder=responder)
        model=json.loads((self.root/'profiles.json').read_text())['profiles']['test']
        model.update(image_root=str(self.root/'frames'),max_image_age_ms=10000)
        (self.root/'profiles.json').unlink()
        plan=self.conversational_plan()
        plan['arbitration'].pop('params');plan['arbitration'].pop('primitive')
        plan['arbitration']['model']=model
        plan['services']['camera']={'primitive':'R2R.Test.Observation','params':{'image_root':model['image_root']}}
        plan['arbitration']['observations']={'scene':{'service':'camera','request':{'operation':'count'},'max_age_ms':10000}}
        sid=self.launch(plan);self.send(sid,'看一下相机',source='speech');self.expect(sid,'ARBITRATION_ADMITTED')
        images=[request['messages'][1]['content'] for request in self.model_requests
                if isinstance(request['messages'][1]['content'],list)]
        self.assertTrue(images)
        self.assertTrue(images[0][1]['image_url']['url'].startswith('data:image/jpeg;base64,'))
        self.assertNotIn('test-deployment-key',json.dumps(self.model_requests))
        self.assertNotIn('api_key_env',json.dumps(self.model_requests))
        snapshot=SessionClient(socket_path=str(self.root/'daemon.sock')).conversation_snapshot(sid)
        self.assertEqual(snapshot['outputs'][0]['text'],'已取得相机画面。')
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_camera_stream_delivers_fresh_frames_without_shared_camera_files(self):
        captured=[]
        def responder(event,context):
            if not context.get('evidence'):
                return {'decision':{'kind':'observe','observation':'scene'}}
            captured.append((event['data']['text'],context['evidence'][-1]['data']))
            return {'decision':{'kind':'wait','reason':'no_change'},'interaction':{
                'kind':'answer','text':'已经查看实时画面。',
                'evidence_ids':[context['evidence'][-1]['evidence_id']]}}
        self.model_server(responder=responder)
        model=json.loads((self.root/'profiles.json').read_text())['profiles']['test']
        model.update(image_root=str(self.root/'consumer-frames'),max_image_age_ms=10000)
        (self.root/'profiles.json').unlink()
        plan=self.conversational_plan()
        plan['arbitration'].pop('params');plan['arbitration'].pop('primitive')
        plan['arbitration']['model']=model
        plan['arbitration']['timeout_ms']=6000
        plan['services']['camera']={'primitive':'R2R.Test.CameraBroadcast','params':{'camera_id':'front'}}
        plan['services']['view']={'primitive':'R2R.Perception.CameraObservation',
            'params':{'camera_id':'front','image_root':model['image_root']}}
        plan['arbitration']['observations']={'scene':{'service':'view',
            'request':{'operation':'snapshot'},'max_age_ms':10000}}
        sid=self.launch(plan)
        self.assertEqual(list((self.root/'consumer-frames').rglob('*.jpg')),[])
        # Repeated snapshots may share a frame until the producer publishes again.
        sessions = SessionClient(socket_path=str(self.root/'daemon.sock'))
        first = second = None
        for number in range(8):
            text = '查看画面' + str(number)
            self.send(sid, text, source='speech')
            wait(lambda: len(sessions.conversation_snapshot(sid)['outputs']) > number)
            current = dict(captured)[text]
            if first is None:
                first = current
            elif current['source_stamp_ns'] > first['source_stamp_ns']:
                second = current
                break
            time.sleep(.05)  # Test fixture produces frames every 20 ms.
        self.assertIsNotNone(second, 'continuous stream did not produce newer evidence')
        self.assertEqual(first['message_type'],'sensor_msgs/msg/CompressedImage')
        self.assertNotEqual(first['sample_id'],second['sample_id'])
        self.assertGreater(second['source_stamp_ns'],first['source_stamp_ns'])
        self.assertEqual(first['source_id'],'front')
        # A changed availability revision can require a fresh, authorized observation.
        evidence=[e['result']['data'] for e in self.events(sid) if e['status']=='ARBITRATION_EVIDENCE']
        files={str(p.relative_to(self.root/'consumer-frames')) for p in (self.root/'consumer-frames').rglob('*.jpg')}
        self.assertEqual(files,{e['image_ref'] for e in evidence})
        self.assertGreaterEqual(len(files),2)
        time.sleep(.2)
        self.assertEqual(len(list((self.root/'consumer-frames').rglob('*.jpg'))),len(files))
        images=[request['messages'][1]['content'] for request in self.model_requests
                if isinstance(request['messages'][1]['content'],list)]
        self.assertGreaterEqual(len(images),2)
        self.assertTrue(images[0][1]['image_url']['url'].startswith('data:image/jpeg;base64,'))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_autonomous_presence_starts_work_without_user_input(self):
        def responder(event,context):
            if event['source']=='visitor_arrived':
                return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
            return {'decision':{'kind':'wait','reason':'no_change'}}
        calls,_,_=self.model_server(responder=responder)
        plan=self.conversational_plan()
        plan['event_sources']['visitor_arrived']={'kind':'event','binding':'perception.arrival','max_age_ms':2000}
        plan['arbitration']['event_sources']=['speech','visitor_arrived']
        plan['services']['detector']={'primitive':'R2R.Test.PresenceFeed'}
        plan['services']['presence']={'primitive':'R2R.Perception.PresenceEvents','params':{
            'topic':'presence/{session}','message_type':'std_msgs/msg/Bool',
            'arrival_source':'visitor_arrived','stable_ms':80,'release_ms':80,'cooldown_ms':100}}
        sid=self.launch(plan)
        # No send()/conversation_reply(): the detector alone causes arbitration.
        wait(lambda:len([v for v in calls if v['event']['source']=='visitor_arrived'])>=2,timeout=12)
        time.sleep(.4)
        arrivals=[v for v in calls if v['event']['source']=='visitor_arrived']
        self.assertEqual(len(arrivals),2)
        self.assertEqual(arrivals[0]['event']['data']['kind'],'arrived')
        self.assertNotEqual(arrivals[0]['event']['event_id'],arrivals[1]['event']['event_id'])
        self.assertTrue(self.lines('activity.jsonl'))
        self.assertFalse([v for v in calls if v['event']['source']=='speech'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_gateway_autostart_streams_autonomous_greeting_without_user_input(self):
        from r2r.interaction_gateway import Gateway, HTTPServer
        from r2r.interaction import InteractionClient
        from r2r import TaskClient
        import threading
        def responder(event,context):
            result={'decision':{'kind':'wait','reason':'no_change'}}
            if event['source']=='visitor_arrived':
                result['interaction']={'kind':'answer','text':'您好，欢迎光临！',
                    'evidence_ids':[event['event_id']]}
            return result
        calls,entered,release=self.model_server(responder=responder,stream=True)
        plan=self.conversational_plan();plan['arbitration']['timeout_ms']=12000
        plan['event_sources']['visitor_arrived']={'kind':'event','binding':'perception.arrival','max_age_ms':10000}
        plan['arbitration']['event_sources'].append('visitor_arrived')
        plan['services']['detector']={'primitive':'R2R.Test.PresenceFeed'}
        plan['services']['presence']={'primitive':'R2R.Perception.PresenceEvents','params':{
            'topic':'presence/{session}','message_type':'std_msgs/msg/Bool',
            'stable_ms':80,'release_ms':80,'cooldown_ms':100}}
        TaskClient(socket_path=str(self.root/'daemon.sock')).register(plan)
        gateway=Gateway({'reception':{'task_id':plan['id'],'source':'speech','autostart_client':'app'}},
            {'app':'a'*32},socket_path=str(self.root/'daemon.sock'),state_path=str(self.root/'gateway.db'))
        server=HTTPServer(('127.0.0.1',0),gateway)
        thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
        def cleanup():
            release.set();server.shutdown();server.server_close();gateway.close();thread.join(3)
        self.addCleanup(cleanup)
        client=InteractionClient(f'http://127.0.0.1:{server.server_port}/v1/agents/reception',token='a'*32)
        stream=client.events();self.addCleanup(stream.close)
        self.assertEqual(next(stream)['type'],'session.start_requested')
        self.assertTrue(entered.wait(8))
        wait(lambda:any(e['type']=='text.delta' for e in client.poll()['events']))
        self.assertNotIn('session_id',client.status())
        self.assertEqual(client.status()['state'],'THINKING')
        release.set()
        wait(lambda:any(e['type']=='text.commit' for e in client.poll()['events']))
        events=client.poll()['events']
        self.assertTrue(any('欢迎光临' in e.get('text','') for e in events if e['type']=='text.delta'))
        self.assertTrue(any(v['event']['source']=='visitor_arrived' for v in calls))
        self.assertFalse(any(v['event']['source']=='speech' for v in calls))
        stream.close();client.cancel();wait(lambda:client.status()['state']=='CANCELLED')

    def port_plan(self, *, arbitration, array_ports=False):
        def ports(name, variable):
            return [{'port':name,'var':variable}] if array_ports else {name:variable}
        services={
            'sensor':{'primitive':'R2R.Test.PortSensor','outputs':ports('samples','sensor_bus')},
            'brain':{'primitive':'R2R.Test.PortArbiter',
                'params':{'trace':str(self.root/'ports.jsonl'),'config':{'prefix':'configured'}},
                'inputs':ports('sensor','sensor_bus'),'outputs':ports('telemetry','telemetry_bus'),
                'emits':{'observed':'brain.sample'}}}
        steps=[{'step_id':'consume','action':'R2R.Test.PortSink',
                'params':{'trace':str(self.root/'ports.jsonl')},
                'inputs':ports('sample','telemetry_bus'),'waits':{'start':'brain.sample'}},
               {'step_id':'echo','service':'brain','depends_on':'consume','request':{'text':'business request'}}]
        plan={'id':'port_capabilities','name':'ordinary ports on resident arbitrator','services':services,'steps':steps}
        if arbitration:
            plan.update(event_sources={'speech':{'kind':'event','binding':'text'}},
                arbitration={'service':'brain','event_sources':['speech']})
            plan['steps']=[{'step_id':'inspection','on_intent':['inspect'],'steps':steps}]
        return plan

    def test_arbitrator_ports_and_custom_service_survive_repeated_activations(self):
        from r2r import StepClient
        plan=self.port_plan(arbitration=True)
        sid=self.launch(plan)
        state=StepClient(sid,'brain',socket_path=str(self.root/'daemon.sock'))
        wait(lambda:state.get().get('health',{}).get('details',{}).get('sample'))
        for turn in ('first','second'):
            self.send(sid,turn,source='speech')
            count=1 if turn=='first' else 2
            wait(lambda:len([e for e in self.events(sid) if e['status']=='ACTIVITY_COMPLETED' and e['result'].get('activity',{}).get('intent')=='inspect'])>=count)
        rows=self.lines('ports.jsonl')
        self.assertEqual(len([v for v in rows if v['kind']=='setup']),1)
        self.assertEqual([v['text'] for v in rows if v['kind']=='arbitrate'],['first','second'])
        self.assertEqual(len([v for v in rows if v['kind']=='serve']),2)
        self.assertTrue(all(v['sample'] for v in rows if v['kind']=='serve'))
        self.assertEqual(len([v for v in rows if v['kind']=='sink']),2)
        self.assertTrue(all(v['value'].startswith(('first:','second:')) for v in rows if v['kind']=='sink'))
        self.assertEqual(state.get()['config']['prefix'],'configured')
        self.assertNotIn('monitor',state.get()['health']['details'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_arbitrator_keeps_ordinary_ports_in_non_arbitrated_task(self):
        plan=self.port_plan(arbitration=False,array_ports=True)
        sid=self.launch(plan)
        wait(lambda:len([v for v in self.lines('ports.jsonl') if v['kind']=='serve'])==1)
        rows=self.lines('ports.jsonl')
        self.assertEqual(len([v for v in rows if v['kind']=='setup']),1)
        self.assertTrue(next(v for v in rows if v['kind']=='sink')['value'].startswith('configured:'))
        self.assertFalse([v for v in rows if v['kind']=='arbitrate'])
        self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')

    def test_integrated_monitor_runs_without_external_detection_events(self):
        def responder(event,context):
            if event.get('type')=='arbitration.monitor':
                self.assertEqual(event['data']['key'],'visitor')
                return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
            return {'decision':{'kind':'wait','reason':'no_change'}}
        calls,_,_=self.model_server(responder=responder)
        plan=self.conversational_plan()
        model=json.loads((self.root/'profiles.json').read_text())['profiles']['test']
        plan['arbitration'].pop('params')
        plan['arbitration'].update(primitive='R2R.Test.IntegratedArbiter',model=model,monitor={
            'inputs':{'front':{'topic':'monitor_camera/{session}','type':'sensor_msgs/msg/CompressedImage'}},
            'conditions':{'visitor':'A visitor is present'},'interval_ms':40,'timeout_ms':500,
            'stable_ms':80,'release_ms':80,'cooldown_ms':100})
        plan['services']['camera']={'primitive':'R2R.Test.MonitorCamera'}
        sid=self.launch(plan)
        self.call('task_event',{'session_id':sid,'source':'monitor_task',
            'event':{'event_id':'external-monitor-forgery','data':{'key':'visitor','present':True}}},success=False)
        wait(lambda:len([v for v in calls if v['event'].get('type')=='arbitration.monitor'])>=2,timeout=12)
        time.sleep(.3)
        triggered=[v for v in calls if v['event'].get('type')=='arbitration.monitor']
        self.assertEqual(len(triggered),2)
        self.assertNotEqual(triggered[0]['event']['event_id'],triggered[1]['event']['event_id'])
        self.assertTrue(self.lines('activity.jsonl'))
        self.assertFalse([v for v in calls if v['event']['source']=='speech'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_builtin_arbiter_keeps_monitor_model_separate(self):
        from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
        import base64
        import threading
        requests=[]
        class Detector(BaseHTTPRequestHandler):
            def log_message(self,*args):pass
            def do_POST(handler):
                body=json.loads(handler.rfile.read(int(handler.headers['Content-Length'])))
                requests.append(body)
                image=body['messages'][1]['content'][1]['image_url']['url']
                present=base64.b64decode(image.split(',',1)[1]).endswith(b'visitor')
                payload=json.dumps({'choices':[{'finish_reason':'stop',
                    'message':{'content':json.dumps({'visitor':present})}}]}).encode()
                handler.send_response(200);handler.send_header('Content-Length',str(len(payload)))
                handler.end_headers();handler.wfile.write(payload)
        server=ThreadingHTTPServer(('127.0.0.1',0),Detector)
        thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
        def close():server.shutdown();server.server_close();thread.join(timeout=3)
        self.addCleanup(close)
        calls,_,_=self.model_server(responder=lambda event,context:{'decision':
            {'kind':'intent','intent':'drink','slots':{'beverage':'water'}}
            if event.get('type')=='arbitration.monitor' else {'kind':'wait','reason':'no_change'}})
        plan=self.conversational_plan()
        plan['services']['camera']={'primitive':'R2R.Test.MonitorCamera'}
        plan['arbitration']['monitor']={
            'inputs':{'front':{'topic':'monitor_camera/{session}','type':'sensor_msgs/msg/CompressedImage'}},
            'conditions':{'visitor':'A visitor is present'},'interval_ms':40,'timeout_ms':500,
            'stable_ms':80,'release_ms':80,'cooldown_ms':100,
            'model':{'endpoint':f'http://127.0.0.1:{server.server_port}/chat','model':'detector-model'}}
        sid=self.launch(plan)
        wait(lambda:len([c for c in calls if c['event'].get('type')=='arbitration.monitor'])>=2,timeout=12)
        self.assertTrue(requests)
        self.assertTrue(all(r['model']=='detector-model' for r in requests))
        self.assertTrue(all('context' not in json.loads(r['messages'][1]['content'][0]['text']) for r in requests))
        self.assertTrue(self.lines('activity.jsonl'))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_active_observation_is_runtime_controlled(self):
        def responder(event,context):
            if context.get('evidence'):
                evidence=context['evidence'][0]
                self.assertTrue(evidence['fresh']);self.assertEqual(evidence['data']['count'],2)
                return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
            return {'decision':{'kind':'observe','observation':'stock'}}
        self.model_server(responder=responder)
        plan=self.conversational_plan();plan['services']['vision']={'primitive':'R2R.Test.Observation'}
        plan['arbitration']['observations']={'stock':{'service':'vision','request':{'operation':'count'},'description':'查看水瓶数量'}}
        sid=self.launch(plan);self.send(sid,'给我水',source='speech')
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.assertTrue(self.seen(sid,'ARBITRATION_OBSERVING'))
        self.assertEqual(self.seen(sid,'ARBITRATION_EVIDENCE')['result']['data']['count'],2)
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_observed_answer_carries_verifiable_evidence(self):
        def responder(event,context):
            if not context.get('evidence'):return {'decision':{'kind':'observe','observation':'stock'}}
            return {'decision':{'kind':'wait','reason':'no_change'},'interaction':{
                'kind':'answer','text':'供水架上可见两瓶水。','evidence_ids':[context['evidence'][0]['evidence_id']]}}
        self.model_server(responder=responder)
        plan=self.conversational_plan();plan['services']['vision']={'primitive':'R2R.Test.Observation'}
        plan['arbitration']['observations']={'stock':{'service':'vision','request':{'operation':'count'}}}
        sid=self.launch(plan);self.send(sid,'有几瓶水？',source='speech');self.expect(sid,'ARBITRATION_ADMITTED')
        snapshot=SessionClient(socket_path=str(self.root/'daemon.sock')).conversation_snapshot(sid)
        self.assertEqual(snapshot['outputs'][0]['kind'],'answer')
        self.assertEqual(snapshot['outputs'][0]['text'],'供水架上可见两瓶水。')
        self.assertFalse([x for x in self.lines('activity.jsonl') if x.get('phase')=='start'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_evidence_expiring_during_model_thinking_rejects_action(self):
        def responder(event,context):
            if not context.get('evidence'):return {'decision':{'kind':'observe','observation':'stock'}}
            time.sleep(.15)
            return {'decision':{'kind':'intent','intent':'drink','slots':{'beverage':'water'}}}
        self.model_server(responder=responder)
        plan=self.conversational_plan();plan['services']['vision']={'primitive':'R2R.Test.Observation'}
        plan['arbitration']['observations']={'stock':{'service':'vision','request':{'operation':'count'},'max_age_ms':100}}
        sid=self.launch(plan);self.send(sid,'有水再送过来',source='speech');self.expect(sid,'ARBITRATION_ERROR')
        self.assertFalse([x for x in self.lines('activity.jsonl') if x.get('phase')=='start'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_unlisted_observation_cannot_call_service(self):
        self.model_server(responder=lambda event,context:{'decision':{'kind':'observe','observation':'shell'}})
        sid=self.launch(self.conversational_plan());self.send(sid,'观察',source='speech')
        self.expect(sid,'ARBITRATION_ERROR')
        self.assertFalse(self.seen(sid,'ARBITRATION_OBSERVING'))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_new_input_revokes_partial_model_text(self):
        def responder(event,context):
            return {'decision':{'kind':'wait','reason':'clarification'},
                'draft':{'intent':'drink','partial_slots':{},'evidence_ids':[event['event_id']]},
                'interaction':{'kind':'question','text':'水还是咖啡？','slot_targets':['beverage'],'evidence_ids':[event['event_id']]}}
        _,entered,release=self.model_server(responder=responder,stream=True)
        plan=self.conversational_plan();plan['arbitration']['timeout_ms']=12000
        sid=self.launch(plan);client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        self.send(sid,'想喝东西',source='speech');self.assertTrue(entered.wait(5))
        wait(lambda:any(e['kind']=='text.delta' for e in client.conversation_events(sid)['events']))
        self.send(sid,'改口',source='speech')
        self.assertTrue(any(e['kind']=='text.revoke' for e in client.conversation_events(sid)['events']))
        release.set();self.expect(sid,'ARBITRATION_STALE_DECISION')
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_observation_budget_and_stale_evidence(self):
        self.model_server(responder=lambda event,context:{'decision':{'kind':'observe','observation':'stock'}})
        plan=self.conversational_plan();plan['services']['vision']={'primitive':'R2R.Test.Observation','params':{'stale':True}}
        plan['arbitration'].update(max_observations=1,observations={'stock':{'service':'vision','request':{'operation':'count'}}})
        sid=self.launch(plan);self.send(sid,'看库存',source='speech');self.expect(sid,'ARBITRATION_ERROR')
        evidence=self.seen(sid,'ARBITRATION_EVIDENCE')['result']
        self.assertFalse(evidence['success']);self.assertFalse(evidence['fresh'])
        self.assertFalse([item for item in self.lines('activity.jsonl') if item.get('phase')=='start'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_stream_arrives_before_model_finishes_then_commits(self):
        def responder(event,context):
            return {'decision':{'kind':'wait','reason':'clarification'},
                'draft':{'intent':'drink','partial_slots':{},'evidence_ids':[event['event_id']]},
                'interaction':{'kind':'question','text':'您想喝水还是咖啡？','slot_targets':['beverage'],'evidence_ids':[event['event_id']]}}
        _,entered,release=self.model_server(responder=responder,stream=True)
        plan=self.conversational_plan();plan['arbitration']['timeout_ms']=12000
        sid=self.launch(plan);client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        self.send(sid,'喝点东西',source='speech');self.assertTrue(entered.wait(5))
        wait(lambda:any(e['kind']=='text.delta' for e in client.conversation_events(sid)['events']))
        self.assertFalse(self.seen(sid,'ARBITRATION_ADMITTED'))
        release.set();self.expect(sid,'ARBITRATION_ADMITTED')
        self.assertTrue(any(e['kind']=='text.commit' for e in client.conversation_events(sid)['events']))
        self.assertEqual(client.conversation_status(sid)['state'],'WAITING_INPUT')
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_conversational_model_clarifies_then_executes_with_runtime_context(self):
        calls,_,_=self.model_server();sid=self.launch(self.conversational_plan())
        client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        described=client.arbitration_describe(sid)
        self.assertTrue(described['complete'])
        from r2r.arbitration import contract_digest
        self.assertEqual(contract_digest(described),described['contract_sha256'],described)
        binding=described['intents']['drink']['bindings'][0]
        self.assertEqual(binding['primitive_reference'],'R2R.Example.ReceptionActivity@0.1.0')
        self.assertTrue(client.conversation_reply(sid,'speech','来点喝的',event_id='e1')['accepted'])
        snap=wait(lambda:(v if (v:=client.conversation_snapshot(sid))['pending'] else None))
        self.assertEqual(snap['pending']['missing_fields'],['beverage'])
        self.assertFalse([x for x in self.lines('activity.jsonl') if x.get('phase')=='start'])
        output=snap['outputs'][0]
        client.conversation_output_receipt(sid,output['output_id'],'COMPLETED')
        client.conversation_reply(sid,'speech','coffee',event_id='e2',clarification_id=snap['pending']['clarification_id'])
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        deliveries=[x for x in self.lines('activity.jsonl') if x.get('phase')=='start']
        self.assertEqual(len(deliveries),1)
        self.assertTrue(any(v['context']['conversation']['pending'] for v in calls[1:]))
        self.assertNotIn('test-deployment-key',json.dumps(calls))
        events=client.conversation_events(sid)['events']
        self.assertTrue(any(e['kind']=='output_receipt' for e in events))
        after=client.conversation_snapshot(sid)
        self.assertIsNone(after['pending'])
        client.conversation_reset(sid,request_id='reset1',expected_input_revision=after['input_revision'])
        self.assertTrue(client.inspect(sid)['live'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_v2_new_input_precedes_stale_lifecycle_recheck(self):
        import threading
        entered=threading.Event();release=threading.Event();seen=[]
        self.addCleanup(release.set)
        def responder(event,context):
            seen.append((event['source'],event['event_id']))
            if event['source']=='__lifecycle':
                if not entered.is_set():entered.set();release.wait(5)
                if any(e.get('data',{}).get('text')=='charge' for e in context['input_events']):
                    return {'decision':{'kind':'intent','intent':'charge','slots':{}}}
                return {'decision':{'kind':'wait','reason':'no_change'}}
            return {'decision':{'kind':'intent','intent':'drink' if event['data']['text']=='coffee' else 'charge',
                                'slots':{'beverage':'coffee'} if event['data']['text']=='coffee' else {}}}
        self.model_server(responder=responder)
        plan=self.conversational_plan();second=copy.deepcopy(plan['steps'][0])
        second.update(step_id='charge',on_intent=['charge'],slots={});plan['steps'].append(second)
        sid=self.launch(plan);self.send(sid,'coffee',event_id='first',source='speech')
        self.expect(sid,'ACTIVITY_COMPLETED','drink');self.assertTrue(entered.wait(5))
        self.send(sid,'charge',event_id='new-input',source='speech');release.set()
        self.expect(sid,'ACTIVITY_COMPLETED','charge')
        client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        wait(lambda:client.conversation_snapshot(sid)['unresolved_inputs']==0)
        first_lifecycle=next(i for i,item in enumerate(seen) if item[0]=='__lifecycle')
        self.assertEqual(seen[first_lifecycle+1],('speech','new-input'))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_v2_busy_resources_allow_queue_and_stop_before_switch(self):
        def responder(event,context):
            if event['source']=='__lifecycle':
                return {'decision':{'kind':'wait','reason':'no_change'}}
            return {'decision':{'kind':'intent','intent':'drink' if event['data'].get('text')=='coffee' else 'charge',
                                'slots':{'beverage':'coffee'} if event['data'].get('text')=='coffee' else {}}}
        self.model_server(responder=responder)
        for mode in ('enqueue','replace','insert'):
            with self.subTest(mode=mode):
                plan=self.conversational_plan();plan['id']='busy_'+mode
                first=plan['steps'][0];first['steps'][0]['request']['duration_ms']=1500
                second=copy.deepcopy(first);second.update(step_id='charge',on_intent=['charge'],slots={},
                    transition={'mode':mode,'after_success':'resume','after_failure':'hold'})
                second['steps'][0]['request']['duration_ms']=30
                plan['steps'].append(second)
                before=len([x for x in self.lines('activity.jsonl') if x.get('phase')=='start'])
                sid=self.launch(plan)
                self.send(sid,'coffee',source='speech')
                wait(lambda:len([x for x in self.lines('activity.jsonl') if x.get('phase')=='start'])>before)
                self.send(sid,'charge',source='speech')
                if mode=='enqueue':
                    self.expect(sid,'ACTIVITY_QUEUED','charge')
                else:
                    self.expect(sid,'ACTIVITY_COMPLETED','charge')
                    self.assertTrue(any(x.get('phase')=='controller_stopped' for x in self.lines('activity.jsonl')))
                self.assertFalse(self.seen(sid,'ARBITRATION_REJECTED'),self.events(sid))
                self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_conversational_contract_paging_and_invalid_decision_have_no_execution(self):
        self.model_server();plan=self.conversational_plan()
        second=copy.deepcopy(plan['steps'][0]);second['step_id']='water';second['on_intent']=['water']
        plan['steps'].append(second);sid=self.launch(plan)
        client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        page=client.arbitration_describe(sid,limit=1)
        self.assertEqual(page['total'],2);self.assertFalse(page['complete'])
        next_page=client.arbitration_describe(sid,after=page['next_after'],limit=1)
        self.assertEqual(page['contract_sha256'],next_page['contract_sha256'])
        self.assertEqual(set(page['intents'])|set(next_page['intents']),{'drink','water'})
        client.conversation_reply(sid,'speech','malformed',event_id='bad')
        self.expect(sid,'ARBITRATION_ERROR')
        self.assertFalse([x for x in self.lines('activity.jsonl') if x.get('phase')=='start'])
        self.assertEqual(client.conversation_snapshot(sid)['unresolved_inputs'],1)
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_conversational_reset_rejects_a_late_correlated_answer(self):
        self.model_server();sid=self.launch(self.conversational_plan())
        client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        client.conversation_reply(sid,'speech','来点喝的',event_id='ask')
        snap=wait(lambda:(value if (value:=client.conversation_snapshot(sid))['pending'] else None))
        client.conversation_reset(sid,request_id='reset1',expected_input_revision=snap['input_revision'])
        rejected=self.call('task_event',{'session_id':sid,'source':'speech','event':{
            'event_id':'late','data':{'text':'coffee'},'correlation':{'clarification_id':snap['pending']['clarification_id']}}},success=None)
        self.assertFalse(rejected['accepted']);self.assertEqual(rejected['reason'],'stale_clarification')
        self.assertFalse([x for x in self.lines('activity.jsonl') if x.get('phase')=='start'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_conversational_speech_barge_in_preserves_business_execution(self):
        self.model_server();plan=self.conversational_plan()
        plan['services']['speech_output']={'primitive':'R2R.Test.ConversationOutput'}
        plan['arbitration']['interaction']={'service':'speech_output','timeout_ms':2000}
        sid=self.launch(plan);client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        client.conversation_reply(sid,'speech','来点喝的',event_id='question')
        wait(lambda:any(e['kind']=='output_submitted' for e in client.conversation_events(sid)['events']))
        client.conversation_reply(sid,'speech','coffee',event_id='answer')
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        def cancelled():
            snapshot=client.conversation_snapshot(sid)
            return snapshot if any(x['status']=='CANCELLED' for x in snapshot['outputs']) else None
        snap=wait(cancelled)
        self.assertEqual(len(snap['outputs']),1)
        self.assertTrue(client.inspect(sid)['live'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_conversational_new_input_invalidates_inflight_decision(self):
        calls,first,release=self.model_server(slow=True);plan=self.conversational_plan()
        plan['services']['prepare']={'primitive':'R2R.Example.ReceptionData','params':{'report_path':str(self.root/'prepare.jsonl')}}
        plan['arbitration']['steps']=[{'step_id':'normalize','service':'prepare','request':{'operation':'filter','text':{'from':'event.data.text','default':''}}}]
        plan['arbitration']['inputs']={'text':{'from':'steps.normalize.result.text'}}
        sid=self.launch(plan)
        self.send(sid,'来点喝的',event_id='first',source='speech',typ='text.final')
        self.assertTrue(first.wait(timeout=5))
        self.send(sid,'coffee',event_id='second',source='speech',typ='text.final')
        release.set()
        self.expect(sid,'ARBITRATION_STALE_DECISION')
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.assertEqual(len([x for x in self.lines('activity.jsonl') if x.get('phase')=='start']),1)
        self.assertEqual(calls[0]['context']['base']['input_revision'],1)
        self.assertTrue(any(v['context']['base']['input_revision']==2 for v in calls[1:]))
        client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        self.assertFalse(client.conversation_snapshot(sid)['outputs'])
        prepared=[v for v in self.lines('prepare.jsonl') if v.get('phase')=='request']
        self.assertEqual(len([v for v in prepared if v['request']['text']=='来点喝的']),1)
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_conversational_unhandled_bubbles_to_v1_without_retaining_input(self):
        self.model_server(forward=True);plan=copy.deepcopy(self.plan)
        company=plan['steps'][2]
        company['arbitration']={'primitive':'R2R.Core.ConversationalArbiter','params':{'profile':'test'},
            'event_sources':['visitor_speech'],'timeout_ms':3000}
        company['steps'].append({'step_id':'local_tour','on_intent':['tour'],
            'steps':[{'step_id':'explain','service':'vla','request':{'operation':'tour'}}]})
        company['steps'][0]['request']['section_ms']=400
        sid=self.launch(plan)
        self.send(sid,'介绍公司')
        wait(lambda:any(x.get('op')=='introduce' and x.get('phase')=='start' for x in self.lines('activity.jsonl')))
        event_id='v2_forwarded'
        self.send(sid,'没有对应的意图',event_id=event_id)
        wait(lambda:any(x.get('event',{}).get('event_id')==event_id for x in self.lines('arbiter.jsonl')))
        client=SessionClient(socket_path=str(self.root/'daemon.sock'))
        self.assertEqual(client.conversation_snapshot(sid,scope_path='/task/steps/company_intro')['unresolved_inputs'],0)
        self.assertTrue(any(e['status']=='ARBITRATION_ADMITTED' and e['result']['decision']['kind']=='unhandled'
            for e in self.events(sid)))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_debug_pauses_arbitration_decision_before_business_call(self):
        from r2r import TaskClient
        tasks=TaskClient(socket_path=str(self.root/'daemon.sock'))
        plan=copy.deepcopy(self.plan);plan['id']='debug_arbitration'
        tasks.register(plan)
        sid=tasks.run(plan['id'],debug=dict(start_paused=True,capture_inputs=True))['session_id']
        sessions=SessionClient(socket_path=str(self.root/'daemon.sock'))
        self.send(sid,'你好，我想喝咖啡')
        state=wait(lambda:(v if (v:=sessions.debug(sid))['ready'] else None))
        self.assertEqual(state['state'],'PAUSED')
        def decisions():
            path=self.root/'arbiter.jsonl'
            return [row for line in path.read_text().splitlines()
                    if (row:=json.loads(line)).get('phase')=='decision'] if path.exists() else []
        self.assertEqual(decisions(),[])
        decision=next(row['step_id'] for row in state['ready'] if row['step_id'].startswith('decision_'))
        self.assertEqual(next(row['definition_id'] for row in state['ready'] if row['step_id']==decision),'arbitration:task')
        sessions.step(sid,step_id=decision)
        wait(decisions)
        wait(lambda:sessions.debug(sid)['state']=='PAUSED')
        trace=sessions.events(sid,limit=1000)['events']
        self.assertTrue(any(e['step_id']==decision and e['status']=='INPUT_RESOLVED' for e in trace))
        self.assertTrue(any(e['step_id']==decision and e['status']=='COMPLETED' for e in trace))
        sessions.cancel(sid)
        self.assertEqual(sessions.wait(sid,timeout=10)['summary']['status'],'CANCELLED')

    def launch(self,plan=None):
        plan=copy.deepcopy(plan or self.plan)
        valid=self.call('validate_plan',{'plan':plan})
        self.assertTrue(valid['valid'],valid)
        before={s['session_id'] for s in self.call('list_sessions',{'limit':100})['sessions']}
        self.call('inject_plan',{'plan':plan})
        return wait(lambda:next((s['session_id'] for s in self.call('list_sessions',{'limit':100})['sessions'] if s['session_id'] not in before),None))

    def report(self,sid):return self.call('session_report',{'session_id':sid})
    def events(self,sid):return self.report(sid)['events']
    def seen(self,sid,status,intent=None):
        for e in self.events(sid):
            if e['status']!=status:continue
            data=e.get('result',{});activity=data.get('activity',data)
            if intent is None or activity.get('intent')==intent:return e
    def expect(self,sid,status,intent=None):
        return wait(lambda:self.seen(sid,status,intent))
    def send(self,sid,text='',event_id=None,source='visitor_speech',typ='speech.final',data=None):
        event={'event_id':event_id or uuid.uuid4().hex,'type':typ,'data':data if data is not None else {'text':text}}
        return self.call('task_event',{'session_id':sid,'source':source,'event':event},success=None)
    def lines(self,name):
        p=self.root/name
        return [json.loads(line) for line in p.read_text().splitlines()] if p.exists() else []
    def terminal(self,sid):
        return wait(lambda:(r if (r:=self.report(sid))['summary']['status'] in ['COMPLETED','FAILED','CANCELLED'] else None))

    def test_reception_clarification_interruption_resume_and_mixed_steps(self):
        sid=self.launch()
        self.send(sid,source='visitor_presence',typ='visitor.arrived',data={})
        self.expect(sid,'ACTIVITY_WAITING','welcome')
        sessions=SessionClient(socket_path=str(self.root/'daemon.sock'))
        snapshot=sessions.inspect(sid)
        self.assertTrue(snapshot['live'])
        self.assertIn('visitor_speech',snapshot['data_sources'])
        self.assertTrue(snapshot['services'])
        self.assertIn('schema',snapshot['data_sources']['visitor_speech'])
        self.assertIn('context',snapshot['arbitration'])
        admitted=sessions.send_event(sid,'visitor_speech',{'text':'我来拜访同事'},event_id='developer-sdk-speech')
        self.assertTrue(admitted['accepted'])
        self.assertTrue(sessions.send_event(sid,'visitor_speech',{'text':'我来拜访同事'},event_id='developer-sdk-speech')['duplicate'])
        self.expect(sid,'ACTIVITY_COMPLETED','welcome')
        self.expect(sid,'ACTIVITY_WAITING','drink')
        for round_no in [2,3,4]:
            self.send(sid,'还没想好')
            wait(lambda:any(e['status']=='ACTIVITY_WAITING' and e.get('result',{}).get('round')==round_no for e in self.events(sid)))
        # Insert company while the original drink question is waiting.
        self.send(sid,'先介绍公司')
        wait(lambda:any(x.get('op')=='introduce' and x.get('phase')=='start' for x in self.lines('activity.jsonl')))
        self.send(sid,'来一杯水',event_id='water-request')
        duplicate=self.send(sid,'来一杯水',event_id='water-request');self.assertTrue(duplicate['duplicate'])
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.expect(sid,'ACTIVITY_RESUMED','company_intro')
        self.expect(sid,'ACTIVITY_COMPLETED','company_intro')
        sections=[x['section'] for x in self.lines('activity.jsonl') if x.get('phase')=='section']
        self.assertEqual(sections,[0,1,2,3])
        delivery=[x for x in self.lines('activity.jsonl') if x.get('phase')=='controller_stopped' and isinstance(x.get('command'),dict) and x['command'].get('beverage')=='water']
        self.assertEqual(len(delivery),1)
        self.assertTrue(any(x.get('phase')=='controller_stopped' and isinstance(x.get('command'),dict) and x['command'].get('action')=='press_door_button' for x in self.lines('activity.jsonl')))
        self.send(sid,'带我参观展厅');self.expect(sid,'ACTIVITY_COMPLETED','tour')
        self.send(sid,'再见');self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')
        setups=[x for x in self.lines('activity.jsonl') if x.get('phase')=='setup']
        for owner in ['dialogue','robot','vla']:self.assertEqual(sum(x['owner']==owner for x in setups),1)
        self.assertEqual(sum(x.get('phase')=='setup' for x in self.lines('arbiter.jsonl')),1)
        self.assertFalse(self.call('task_devices')['actions'])
        self.assertTrue(any(e['status']=='COMPLETED' and e['action']=='R2R.Example.ReceptionActivity' for e in self.events(sid)))

    def test_unknown_device_holds_occupancy_and_does_not_switch(self):
        plan=copy.deepcopy(self.plan)
        welcome=plan['steps'][0]
        welcome['steps'][0]['request'].update(confirm_stop=False,duration_ms=200)
        sid=self.launch(plan)
        self.send(sid,source='visitor_presence',typ='visitor.arrived',data={})
        self.expect(sid,'ACTIVITY_FAILED','welcome')
        self.send(sid,'来一杯水')
        time.sleep(.1)
        self.assertFalse(self.seen(sid,'ACTIVITY_COMPLETED','drink'))
        actions=self.call('task_devices')['actions']
        self.assertTrue(actions);self.assertEqual(actions[0]['state'],'UNKNOWN')
        self.call('cancel',{'session_id':sid})
        self.assertEqual(self.terminal(sid)['summary']['status'],'CANCELLED')
        self.assertTrue(self.call('task_devices')['actions'])

    def test_unknown_intent_and_model_exception_hold_then_cancel(self):
        sid=self.launch()
        self.send(sid,typ='test.invalid',data={})
        error=self.expect(sid,'ARBITRATION_ERROR')
        self.assertIn('no entry',error['result']['detail'])
        self.assertFalse(self.call('task_devices')['actions'])
        self.call('cancel',{'session_id':sid});self.terminal(sid)
        sid=self.launch()
        self.send(sid,typ='test.error',data={})
        self.expect(sid,'ARBITRATION_ERROR')
        self.assertFalse(any(e['status']=='ARBITRATION_FAILED' for e in self.events(sid)))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_slow_decision_is_rejudged_when_active_step_completes(self):
        plan=copy.deepcopy(self.plan)
        plan['arbitration']['params']['delay_ms']=650
        plan['steps'][3]['steps'][0]['request']['duration_ms']=60
        sid=self.launch(plan)
        self.send(sid,'参观展厅')
        wait(lambda:any(x.get('phase')=='start' and x.get('op')=='device' for x in self.lines('activity.jsonl')))
        self.send(sid,'介绍公司')
        self.expect(sid,'ARBITRATION_STALE_DECISION')
        self.expect(sid,'ACTIVITY_COMPLETED','company_intro')
        self.send(sid,'再见');self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')

    def test_enqueue_and_replacement_keep_declared_order(self):
        plan=copy.deepcopy(self.plan)
        plan['steps'][3]['transition']={'mode':'enqueue'}
        plan['steps'][2]['steps'][0]['request']['section_ms']=150
        sid=self.launch(plan)
        self.send(sid,'介绍公司')
        wait(lambda:any(x.get('op')=='introduce' and x.get('phase')=='start' for x in self.lines('activity.jsonl')))
        self.send(sid,'参观展厅')
        self.expect(sid,'ACTIVITY_QUEUED')
        self.send(sid,'参观展厅')
        self.expect(sid,'ACTIVITY_COMPLETED','tour')
        completed=[e['result']['activity']['intent'] for e in self.events(sid) if e['status']=='ACTIVITY_COMPLETED']
        self.assertLess(completed.index('company_intro'),completed.index('tour'))
        self.assertEqual(completed.count('tour'),1)
        self.send(sid,'介绍公司')
        wait(lambda:sum(x.get('op')=='introduce' and x.get('phase')=='start' for x in self.lines('activity.jsonl'))>=2)
        self.send(sid,'再见');self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')
        self.assertTrue(self.seen(sid,'ACTIVITY_CANCELLED','company_intro'))

    def test_event_backpressure_identity_conflict_and_cancel_during_model_call(self):
        plan=copy.deepcopy(self.plan)
        plan['arbitration']['params']['delay_ms']=600
        plan['arbitration_limits']['pending_events']=2
        sid=self.launch(plan)
        self.send(sid,'你好',event_id='first')
        self.expect(sid,'ARBITRATION_DECIDING')
        self.assertTrue(self.send(sid,'你好',event_id='first')['duplicate'])
        conflict=self.send(sid,'咖啡',event_id='first')
        self.assertEqual(conflict['reason'],'event_identity_conflict')
        admissions=[self.send(sid,'你好') for _ in range(6)]
        self.assertTrue(any(x.get('reason')=='event_backpressure' for x in admissions))
        before=time.monotonic();self.call('cancel',{'session_id':sid});self.terminal(sid)
        self.assertLess(time.monotonic()-before,1)

    def test_nested_arbitrator_handles_locally_then_bubbles_unhandled(self):
        plan=copy.deepcopy(self.plan)
        company=plan['steps'][2]
        company['arbitration']={'primitive':'R2R.Example.ReceptionArbiter','event_sources':['visitor_speech']}
        # Local arbiter has one valid Intent; requesting drink is unhandled locally
        # by a configurable mock rule and is then delivered once to the parent.
        company['arbitration']['params']={'report_path':str(self.root/'local.jsonl')}
        company['steps'].append({'step_id':'local_tour','on_intent':['tour'],
            'steps':[{'step_id':'explain','service':'vla','request':{'operation':'tour'}}]})
        company['steps'][0]['request']['section_ms']=400
        sid=self.launch(plan)
        self.send(sid,'介绍公司')
        wait(lambda:any(x.get('op')=='introduce' and x.get('phase')=='start' for x in self.lines('activity.jsonl')))
        self.send(sid,'没有对应的意图')
        wait(lambda:any(x.get('phase')=='decision' for x in self.lines('local.jsonl')))
        event_ids=[x['event']['event_id'] for x in self.lines('local.jsonl') if x.get('phase')=='decision']
        wait(lambda:any(x.get('event',{}).get('event_id') in event_ids for x in self.lines('arbiter.jsonl')))
        self.send(sid,'参观展厅')
        wait(lambda:any(e['status']=='ACTIVITY_COMPLETED' and e['result']['activity']['intent']=='tour'
            and set(e['result']['results'])=={'explain'} for e in self.events(sid)))
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_ordinary_primitive_checkpoint_uses_same_implementation(self):
        plan=copy.deepcopy(self.plan)
        speak=plan['steps'][2]['steps'][0]
        speak['action']='R2R.Example.ReceptionActivity';speak.pop('service')
        speak['params']=speak.pop('request');speak['params']['report_path']=str(self.root/'ordinary.jsonl')
        speak['params']['section_ms']=200
        sid=self.launch(plan);self.send(sid,'介绍公司')
        wait(lambda:any(x.get('op')=='introduce' and x.get('phase')=='start' for x in self.lines('ordinary.jsonl')))
        self.send(sid,'来一杯水')
        self.expect(sid,'ACTIVITY_COMPLETED','drink');self.expect(sid,'ACTIVITY_RESUMED','company_intro')
        self.expect(sid,'ACTIVITY_COMPLETED','company_intro')
        sections=[x['section'] for x in self.lines('ordinary.jsonl') if x.get('phase')=='section']
        self.assertEqual(sections,[0,1,2,3])
        self.send(sid,'再见');self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')

    def test_reference_arbiter_service_and_more_than_32_question_rounds(self):
        plan=copy.deepcopy(self.plan)
        binding=plan['arbitration'];primitive=binding.pop('primitive');params=binding.pop('params')
        plan['services']['brain']={'primitive':primitive,'params':params};binding['service']='brain'
        sid=self.launch(plan);self.send(sid,'想喝点饮品');self.expect(sid,'ACTIVITY_WAITING','drink')
        for round_no in range(2,36):
            self.send(sid,'还没想好')
            wait(lambda:any(e['status']=='ACTIVITY_WAITING' and e.get('result',{}).get('round')==round_no for e in self.events(sid)))
        count=sum(x.get('op')=='ask_drink' for x in self.lines('activity.jsonl'));time.sleep(.08)
        self.assertEqual(sum(x.get('op')=='ask_drink' for x in self.lines('activity.jsonl')),count)
        self.send(sid,'来杯咖啡');self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.send(sid,'再见');self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')
        self.assertEqual(sum(x.get('phase')=='setup' for x in self.lines('arbiter.jsonl')),1)

    def test_asr_output_enters_shared_event_source_without_step_wires(self):
        plan=copy.deepcopy(self.plan)
        plan['steps'].insert(0,{'step_id':'asr_mock','action':'R2R.Example.ReceptionActivity',
            'params':{'operation':'emit_speech','text':'来杯咖啡','event_id':'asr_turn_1'}})
        sid=self.launch(plan)
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        decisions=[x for x in self.lines('arbiter.jsonl') if x.get('phase')=='decision']
        self.assertTrue(any(x['event']['event_id']=='asr_turn_1' and x['event']['data']['text']=='来杯咖啡' for x in decisions))
        self.send(sid,'再见');self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')

    def test_answer_during_prompt_waits_for_boundary_and_stale_turn_is_rejected(self):
        plan=copy.deepcopy(self.plan)
        plan['steps'][1]['steps'][0]['steps'][0]['request']['prompt_ms']=250
        sid=self.launch(plan);self.send(sid,'想喝饮品')
        wait(lambda:any(x.get('phase')=='start' and x.get('op')=='ask_drink' for x in self.lines('activity.jsonl')))
        self.send(sid,'来杯水');self.expect(sid,'ACTIVITY_COMPLETED','drink')
        asks=[x for x in self.lines('activity.jsonl') if x.get('phase')=='start' and x.get('op')=='ask_drink']
        self.assertEqual(len(asks),2)
        self.assertEqual(asks[-1]['slots']['beverage'],'water')
        self.call('task_event',{'session_id':sid,'source':'visitor_speech','event':{
            'event_id':'stale-answer','type':'speech.final','data':{'text':'来杯咖啡'},'correlation':{'turn_id':'old_turn_1'}}})
        self.expect(sid,'ARBITRATION_EVENT_REJECTED')
        self.send(sid,'再见');self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')

    def test_decision_timeout_fail_scope_cancels_with_no_action_replay(self):
        plan=copy.deepcopy(self.plan)
        plan['arbitration'].update(timeout_ms=40,on_error='fail_scope')
        plan['arbitration']['params']['delay_ms']=300
        sid=self.launch(plan);self.send(sid,'来杯水')
        self.expect(sid,'ARBITRATION_ERROR')
        self.assertEqual(self.terminal(sid)['summary']['status'],'FAILED')
        self.assertFalse(self.call('task_devices')['actions'])
        self.assertFalse(any(x.get('phase')=='controller_stopped' for x in self.lines('activity.jsonl')))

    def test_conditional_repeat_deadline_and_cancelled_task_event_rejected(self):
        plan=copy.deepcopy(self.plan)
        plan['steps'][1]['steps'][0]['repeat']['timeout_ms']=80
        sid=self.launch(plan);self.send(sid,'想喝饮品')
        self.expect(sid,'ACTIVITY_WAIT_TIMEOUT','drink')
        self.call('cancel',{'session_id':sid});self.terminal(sid)
        result=self.call('task_event',{'session_id':sid,'source':'visitor_speech',
            'event':{'event_id':'late','data':{'text':'来水'}}},success=False)
        # The scope may still be closing, or its scheduler entry may be gone.
        if result['error']['code']=='CLOSED':
            self.assertIs(result['data']['accepted'],False)
            self.assertEqual(result['data']['reason'],'closed')
        else:
            self.assertEqual(result['error']['code'],'INVALID_EVENT')
            self.assertEqual(result['message'],'no active arbitration Task')

if __name__=='__main__':unittest.main()
