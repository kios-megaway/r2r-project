"""Real scheduler tests: composed services, typed sources and multimodal arbitration."""
import copy
import json
import time
import unittest
import yaml
from test_arbitration_e2e import ArbitrationE2E, EXAMPLE, wait

class CompositionE2E(ArbitrationE2E):
    worker_count=10

    def setUp(self):
        super().setUp()
        self.plan=yaml.safe_load((EXAMPLE.parents[1]/'r2r_core/tests/fixtures/reception_legacy_composed.yaml').read_text())['tasks'][0]
        self.plan['input']={'activity_report':str(self.root/'activity.jsonl'),
                            'arbiter_report':str(self.root/'arbiter.jsonl'),
                            'data_report':str(self.root/'data.jsonl')}

    def audio(self,sid,text,event_id=None):
        return self.send(sid,event_id=event_id,source='audio_segments',typ='audio.segment.complete',
                         data={'audio':{'mock_transcript':text}})

    def test_leaf_and_composite_are_interchangeable(self):
        schema={'type':'object','properties':{'text':{'type':'string'}},'required':['text'],'additionalProperties':False}
        channels=[{'name':'text','type':'string'}]
        implementation={'primitive':'R2R.Mock.Reception.Text'}
        wrapped={'name':'组合文本服务','request_schema':schema,'result_channels':channels,
                 'steps':[{'step_id':'work','action':'R2R.Mock.Reception.Text','params':{'text':{'from':'request.text'}}}],
                 'result':{'text':{'from':'steps.work.result.text'}}}
        for service in (implementation,wrapped):
            task={'graph_version':2,'services':{'normalize':service},'steps':[
                {'step_id':'call','service':'normalize','request':{'text':'  coffee  '}},
                {'step_id':'consume','action':'R2R.Mock.Reception.Text','params':{'text':{'from':'steps.call.result.text'}}}]}
            sid=self.launch(task);report=self.terminal(sid)
            self.assertEqual(report['summary']['status'],'COMPLETED',report)
            results={e['step_id']:e.get('result') for e in report['events'] if e['status']=='COMPLETED'}
            self.assertEqual(results['call'],{'text':'coffee'});self.assertEqual(results['consume'],{'text':'coffee'})
            if 'steps' in service:
                state=self.call('step_get',{'session_id':sid,'step_id':'call'})['state']
                self.assertEqual(state['state'],'COMPLETED');self.assertEqual(state['kind'],'composition')
                self.assertEqual(state['interface']['result_channels'],channels)
                self.assertTrue(state['children']);self.assertFalse(state['capabilities']['restart'])
                inventory=self.call('step_list',{'session_id':sid})['steps']
                calls=[row for row in inventory if row.get('parent_step_id')=='call' and row.get('service_id')]
                self.assertTrue(calls)
                owner=next(row for row in inventory if row['step_id']==calls[0]['service_id'])
                self.assertEqual(owner['action'],'R2R.Mock.Reception.Text')
                self.assertEqual(calls[0]['interface']['result_channels'],channels)
                refused=self.call('step_restart',{'session_id':sid,'step_id':'call'},success=False)
                self.assertEqual(refused['error']['code'],'UNSUPPORTED_OPERATION')

    def test_nested_group_contracts_and_aggregate_management(self):
        from r2r import StepClient
        schema={'type':'object','properties':{'text':{'type':'string','default':'  tea  '}},'additionalProperties':False}
        group={'step_id':'inner','request_schema':schema,'context':{},'result_channels':[{'name':'text','type':'string'}],
               'steps':[{'step_id':'work','action':'R2R.Mock.Reception.Text','params':{'text':{'from':'context.text'}}}],
               'result':{'text':{'from':'steps.work.result.text'}}}
        task={'graph_version':2,'steps':[{'step_id':'outer','steps':[group],
               'result_channels':[{'name':'text','type':'string'}],'result':{'text':{'from':'steps.inner.result.text'}}},
               {'step_id':'consume','action':'R2R.Mock.Reception.Text','params':{'text':{'from':'steps.outer.result.text'}}}]}
        sid=self.launch(task);report=self.terminal(sid)
        self.assertEqual(report['summary']['status'],'COMPLETED',report)
        self.assertEqual(next(e['result'] for e in report['events'] if e['step_id']=='consume' and e['status']=='COMPLETED'),{'text':'tea'})
        client=StepClient(sid,'outer',socket_path=str(self.root/'daemon.sock'))
        state=client.get();self.assertFalse(state['live']);self.assertEqual(state['state'],'COMPLETED')
        self.assertEqual(state['kind'],'group');self.assertTrue(state['capabilities']['children'])
        children=client.children();self.assertEqual([row['step_id'] for row in children],['outer__1__inner'])
        inner=StepClient(sid,'outer__1__inner',socket_path=str(self.root/'daemon.sock'))
        self.assertTrue(inner.children());self.assertEqual(inner.get()['parent_step_id'],'outer')
        for invalid_input,invalid_output in ((True,False),(False,True)):
            bad=copy.deepcopy(task)
            if invalid_input:
                bad['steps'].insert(0,{'step_id':'source','action':'R2R.Control.Barrier','params':{'text':17}})
                bad['steps'][1]['context']={'text':{'from':'steps.source.result.text'}}
                bad['steps'][1]['steps'][0]['context']={'text':{'from':'context.text'}}
            else:
                bad['steps'][0]['result_channels'][0]['type']='integer'
                validation=self.call('validate_plan',{'plan':bad})
                self.assertFalse(validation['valid'],validation)
                self.assertTrue(any(i['code']=='binding-type-mismatch' and i.get('path')=='/steps/1/params/text'
                                    for i in validation['issues']))
                # Without a consumer, the incorrect public declaration is checked at the group boundary.
                bad['steps'].pop()
            sid=self.launch(bad);report=self.terminal(sid)
            self.assertEqual(report['summary']['status'],'FAILED',report)
            self.assertFalse(any(e['step_id']=='consume' and e['status']=='COMPLETED' for e in report['events']))
            state=self.call('step_get',{'session_id':sid,'step_id':'outer'})['state']
            self.assertEqual(state['state'],'FAILED')

    def test_composite_rejects_incompatible_declared_result_before_dispatch(self):
        task={'graph_version':2,'services':{'normalize':{
              'steps':[{'step_id':'work','action':'R2R.Mock.Reception.Text','params':{'text':{'from':'request.text'}}}],
              'result':{'text':{'from':'steps.work.result.text'}},'result_channels':[{'name':'text','type':'integer'}]}},
              'steps':[{'step_id':'call','service':'normalize','request':{'text':'coffee'}},
              {'step_id':'consume','action':'R2R.Mock.Reception.Text','params':{'text':{'from':'steps.call.result.text'}}}]}
        validation=self.call('validate_plan',{'plan':task})
        self.assertFalse(validation['valid'],validation)
        mismatch=next(i for i in validation['issues'] if i['code']=='binding-type-mismatch')
        self.assertEqual(mismatch['path'],'/steps/1/params/text')
        # A service can still violate its own declared contract at runtime.
        task['steps'].pop()
        sid=self.launch(task);report=self.terminal(sid)
        self.assertEqual(report['summary']['status'],'FAILED',report)
        self.assertFalse(any(e['step_id']=='call' and e['status']=='COMPLETED' for e in report['events']))

    def test_intent_flow_uses_same_contract_and_query_api(self):
        from r2r import StepClient
        schema={'type':'object','properties':{'text':{'type':'string','default':' visitor '}},'additionalProperties':False}
        for invalid in (False,True):
            plan=copy.deepcopy(self.plan);plan['graph_version']=2
            plan['services']={};plan.pop('data_sources',None)
            plan['event_sources']={'visitor_presence':{'kind':'event','binding':'lobby_presence.changed','type':'visitor.arrived'}}
            plan['arbitration']['event_sources']=['visitor_presence'];plan['arbitration'].pop('steps',None);plan['arbitration'].pop('inputs',None)
            group={'step_id':'welcome','on_intent':['welcome'],'request_schema':schema,'context':{},
                   'steps':[{'step_id':'work','action':'R2R.Mock.Reception.Text','params':{'text':{'from':'context.text'}}}],
                   'result':{'text':{'from':'steps.work.result.text'}},
                   'result_channels':[{'name':'text','type':'integer' if invalid else 'string'}]}
            plan['steps']=[group];plan['finish_when']={'intent':'welcome'}
            sid=self.launch(plan);self.send(sid,source='visitor_presence',typ='visitor.arrived',data={})
            event=self.expect(sid,'ACTIVITY_FAILED' if invalid else 'ACTIVITY_COMPLETED','welcome')
            activity=event['result']['activity']
            state=StepClient(sid,activity['instance_id'],socket_path=str(self.root/'daemon.sock')).get()
            self.assertEqual(state['state'],'FAILED' if invalid else 'COMPLETED');self.assertEqual(state['kind'],'activity')
            self.assertEqual(state['interface']['request_schema'],schema)
            self.assertTrue(StepClient(sid,activity['instance_id'],socket_path=str(self.root/'daemon.sock')).children())
            if invalid:
                self.assertFalse(self.seen(sid,'ACTIVITY_COMPLETED','welcome'))
                self.call('cancel',{'session_id':sid})
            else:
                self.assertEqual(event['result']['result'],{'text':'visitor'})
            self.terminal(sid)

    def test_composed_reception(self):
        for group in self.plan['steps']:
            if group.get('step_id')=='company_intro':group['steps'][0]['request']['section_ms']=500
        sid=self.launch()
        # Nested frame source is namespaced by normalization, hidden from main UI.
        self.send(sid,source='arbitration_frame',typ='camera.frame',data={'image':{'frame_id':'frame-1'}})
        self.send(sid,source='visitor_presence',typ='visitor.arrived',data={})
        self.expect(sid,'ACTIVITY_WAITING','welcome')
        self.audio(sid,'我来拜访同事')
        self.expect(sid,'ACTIVITY_WAITING','drink')
        for round_no in (2,3):
            self.audio(sid,'还没想好')
            wait(lambda:any(e['status']=='ACTIVITY_WAITING' and e.get('result',{}).get('round')==round_no for e in self.events(sid)))
        self.audio(sid,'先介绍公司')
        wait(lambda:any(x.get('op')=='introduce' and x.get('phase')=='start' for x in self.lines('activity.jsonl')))
        self.audio(sid,'来一杯水',event_id='water-audio')
        self.assertTrue(self.audio(sid,'来一杯水',event_id='water-audio')['duplicate'])
        self.expect(sid,'ACTIVITY_COMPLETED','drink')
        self.expect(sid,'ACTIVITY_RESUMED','company_intro')
        self.expect(sid,'ACTIVITY_COMPLETED','company_intro')
        self.audio(sid,'带我参观展厅');self.expect(sid,'ACTIVITY_COMPLETED','tour')
        self.audio(sid,'再见');self.assertEqual(self.terminal(sid)['summary']['status'],'COMPLETED')
        records=self.lines('data.jsonl')
        for name in ('audio','asr_model','camera'):
            self.assertEqual(sum(x.get('phase')=='setup' and x.get('owner')==name for x in records),1)
        recognizes=[x for x in records if x.get('operation')=='recognize']
        self.assertEqual(sum(x['request']['audio']['mock_transcript']=='来一杯水' for x in recognizes),1)
        self.assertTrue(any(e['status']=='COMPOSITION_COMPLETED' for e in self.events(sid)))
        sections=[x['section'] for x in self.lines('activity.jsonl') if x.get('phase')=='section']
        self.assertEqual(sections,[0,1,2,3])

    def test_ordinary_composite_requests_are_isolated(self):
        plan={'services':copy.deepcopy(self.plan['services']), 'input':self.plan['input'], 'steps':[
            {'step_id':'first','service':'asr','request':{'audio':{'mock_transcript':'one'}}},
            {'step_id':'second','service':'asr','request':{'audio':{'mock_transcript':'two'}}}]}
        plan['services']={k:v for k,v in plan['services'].items() if k in ('audio','asr_model','asr')}
        plan['services']['asr'].pop('on_event')
        sid=self.launch(plan);result=self.terminal(sid)
        self.assertEqual(result['summary']['status'],'COMPLETED',result)
        results={e['step_id']:e.get('result') for e in result['events'] if e['status']=='COMPLETED'}
        self.assertEqual(results['first'],{'text':'one'});self.assertEqual(results['second'],{'text':'two'})
        self.assertEqual(sum(x.get('phase')=='setup' and x.get('owner')=='asr_model' for x in self.lines('data.jsonl')),1)

    def test_invalid_dependency_and_typed_event_rejected(self):
        plan=copy.deepcopy(self.plan)
        plan['services']['asr']['steps'][2]['request']['audio']={'from':'steps.missing.result.audio'}
        validation=self.call('validate_plan',{'plan':plan});self.assertFalse(validation['valid'],validation)
        sid=self.launch()
        response=self.call('task_event',{'session_id':sid,'source':'audio_segments','event':{'event_id':'invalid','data':{'audio':{'mock_transcript':17}}}},success=False)
        self.assertFalse(response['success'])
        self.call('cancel',{'session_id':sid})

    def test_dependency_failure_and_deadline(self):
        plan=copy.deepcopy(self.plan)
        plan['services']['asr']['steps'][2]['request']['fail']=True
        sid=self.launch(plan)
        self.audio(sid,'来一杯水')
        self.expect(sid,'COMPOSITION_EVENT_FAILED')
        self.assertFalse(self.seen(sid,'ACTIVITY_STARTED','drink'))
        self.call('cancel',{'session_id':sid})
        self.terminal(sid)
        plan=copy.deepcopy(self.plan);plan['services']['asr']['timeout_ms']=50
        plan['services']['asr']['steps'][0]['request']['delay_ms']=300
        sid=self.launch(plan);self.audio(sid,'来一杯水');self.expect(sid,'COMPOSITION_EVENT_FAILED')
        self.assertFalse(self.seen(sid,'ACTIVITY_STARTED','drink'));self.call('cancel',{'session_id':sid})

    def test_shared_source_fanout_orders_speech_without_retranscription(self):
        plan=copy.deepcopy(self.plan)
        plan['services']['observer_model']={'primitive':'R2R.Example.ReceptionData','params':{'report_path':str(self.root/'observer.jsonl')}}
        plan['services']['observer']={
            'on_event':{"trigger":'visitor_speech','request':{'text':{'from':'event.data.text'}}},
            'steps':[{'step_id':'record','service':'observer_model','request':{'operation':'observe','text':{'from':'request.text'}}}],
            'result':{'text':{'from':'steps.record.result.text'}}}
        sid=self.launch(plan)
        for i in range(6):self.audio(sid,'utterance-'+str(i),event_id='audio-'+str(i))
        wait(lambda:len([x for x in self.lines('observer.jsonl') if x.get('operation')=='observe'])==6)
        observer=[x['request']['text'] for x in self.lines('observer.jsonl') if x.get('operation')=='observe']
        self.assertEqual(observer,['utterance-'+str(i) for i in range(6)])
        recognized=[x for x in self.lines('data.jsonl') if x.get('operation')=='recognize']
        self.assertEqual(len(recognized),6)
        wait(lambda:len([x for x in self.lines('arbiter.jsonl') if x.get('phase')=='decision' and x.get('event',{}).get('type')=='speech.final'])==6)
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_nested_event_trigger_requires_new_samples_each_round(self):
        plan=copy.deepcopy(self.plan)
        plan['data_sources'].update({
            'doorbell':{'type':'std_msgs/msg/String','max_age_ms':250},
            'badge':{'type':'std_msgs/msg/String'},
            'registration':{'type':'std_msgs/msg/String'},
        })
        plan['services']['trigger_log']={'primitive':'R2R.Example.ReceptionData',
                                       'params':{'report_path':str(self.root/'trigger_log.jsonl')}}
        plan['services']['welcome_trigger']={
            'on_event':{'trigger':{'and':['doorbell',{'or':['badge','registration']}]},
                        'request':{'door':'${data_sources.doorbell}','anchor':'${event.source}'}},
            'steps':[{'step_id':'log','service':'trigger_log','request':{
                'operation':'observe','text':'${request.door}','anchor':'${request.anchor}'}}],
            'result':{'text':'${steps.log.result.text}'},
        }
        sid=self.launch(plan)
        def put(source,value,event_id):
            return self.send(sid,event_id=event_id,source=source,typ='std_msgs/msg/String',data={'data':value})
        def observed():
            return [[x['request']['text'],x['request']['anchor']] for x in self.lines('trigger_log.jsonl') if x.get('operation')=='observe']
        self.assertTrue(put('doorbell','expired','door-0')['accepted'])
        time.sleep(.3)
        self.assertTrue(put('badge','present','badge-1')['accepted'])
        self.assertTrue(put('doorbell','first','door-1')['accepted'])
        wait(lambda:len(observed())>=1)
        self.assertTrue(put('badge','present','badge-1')['duplicate'])
        self.assertTrue(put('doorbell','second','door-2')['accepted'])
        self.assertTrue(put('registration','present','registration-1')['accepted'])
        wait(lambda:len(observed())>=2)
        self.assertTrue(put('badge','present','badge-2')['accepted'])
        self.assertTrue(put('doorbell','third','door-3')['accepted'])
        wait(lambda:len(observed())>=3)
        self.call('cancel',{'session_id':sid});self.terminal(sid)
        self.assertEqual(observed(),[['first','doorbell'],['second','registration'],['third','doorbell']])
        self.assertFalse(self.seen(sid,'COMPOSITION_EVENT_FAILED'))

    def test_event_trigger_freezes_queued_samples_and_preserves_backpressure_round(self):
        plan=copy.deepcopy(self.plan)
        plan['arbitration_limits']={'pending_events':1}
        plan['data_sources'].update({'left':{'type':'std_msgs/msg/String','capacity':1},
                                     'right':{'type':'std_msgs/msg/String','capacity':1}})
        plan['services']['trigger_log']={'primitive':'R2R.Example.ReceptionData',
                                       'params':{'report_path':str(self.root/'trigger_log.jsonl')}}
        plan['services']['join']={
            'on_event':{'trigger':{'and':['left','right']},'request':{
                'text':'${data_sources.left}','right':'${data_sources.right}'}},
            'steps':[{'step_id':'log','service':'trigger_log','request':{
                'operation':'observe','delay_ms':600,'text':'${request.text}','right':'${request.right}'}}],
            'result':{'text':'${steps.log.result.text}'},
        }
        sid=self.launch(plan)
        def put(source,value,event_id):
            return self.send(sid,event_id=event_id,source=source,typ='std_msgs/msg/String',data={'data':value})
        def observed():
            return [[x['request']['text'],x['request']['right']] for x in self.lines('trigger_log.jsonl') if x.get('operation')=='observe']
        put('left','L1','left-1');put('right','R1','right-1')
        wait(lambda:len(observed())==1)
        put('left','L2','left-2');put('right','R2','right-2')
        self.assertTrue(put('left','L3','left-3')['accepted'])
        refused=put('right','R3','right-3')
        self.assertFalse(refused['accepted']);self.assertEqual(refused['reason'],'event_backpressure')
        wait(lambda:len(observed())==2)
        self.assertTrue(put('right','R3','right-3')['accepted'])
        wait(lambda:len(observed())==3)
        self.call('cancel',{'session_id':sid});self.terminal(sid)
        self.assertEqual(observed(),[['L1','R1'],['L2','R2'],['L3','R3']])
        self.assertFalse(self.seen(sid,'COMPOSITION_EVENT_FAILED'))

    def test_single_trigger_retains_admitted_event_after_queue_wait(self):
        plan=copy.deepcopy(self.plan)
        plan['data_sources']['orders']={'type':'std_msgs/msg/String','max_age_ms':100,'capacity':1}
        plan['services']['trigger_log']={'primitive':'R2R.Example.ReceptionData',
                                       'params':{'report_path':str(self.root/'trigger_log.jsonl')}}
        plan['services']['queued']={
            'on_event':{'trigger':'orders','request':{'text':'${data_sources.orders}'}},
            'steps':[{'step_id':'log','service':'trigger_log','request':{
                'operation':'observe','delay_ms':400,'text':'${request.text}'}}],
            'result':{'text':'${steps.log.result.text}'},
        }
        sid=self.launch(plan)
        def observed():
            return [x['request']['text'] for x in self.lines('trigger_log.jsonl') if x.get('operation')=='observe']
        self.send(sid,event_id='order-1',source='orders',data={'data':'one'})
        wait(lambda:len(observed())==1)
        self.send(sid,event_id='order-2',source='orders',data={'data':'two'})
        wait(lambda:len(observed())==2)
        self.call('cancel',{'session_id':sid});self.terminal(sid)
        self.assertEqual(observed(),['one','two'])
        self.assertFalse(self.seen(sid,'COMPOSITION_EVENT_FAILED'))

    def test_snapshot_latest_and_call_input_freezing(self):
        plan=copy.deepcopy(self.plan)
        plan['data_sources']['current_view']={'type':'camera.frame','delivery':'latest','schema':{'type':'object'}}
        # Expose both snapshots to the mock arbiter, without adding UI links.
        plan['arbitration']['inputs']['latest']={'from':'sources.current_view.data.image','default':{}}
        plan['arbitration']['steps'][1]['params']['text']={'from':'sources.visitor_speech.data.text','default':''}
        plan['arbitration']['steps'][0]['request']['delay_ms']=150
        sid=self.launch(plan)
        stamp=int(time.time()*1000)
        def put(source,id,offset,image):
            return self.call('task_event',{'session_id':sid,'source':source,'event':{
                'event_id':id,'timestamp_ms':stamp+offset,'data':{'image':{'frame_id':image}}}})
        put('arbitration_frame','older',-500,'old');put('arbitration_frame','closest',0,'closest')
        put('arbitration_frame','future',500,'future')
        put('current_view','new-latest',100,'new-latest');put('current_view','old-late',-100,'old-late')
        self.call('task_event',{'session_id':sid,'source':'visitor_speech','event':{
            'event_id':'speech-snapshot','timestamp_ms':stamp,'data':{'text':'unclear'}}})
        wait(lambda:any(x.get('operation')=='snapshot' for x in self.lines('data.jsonl')))
        put('current_view','after-dispatch',200,'after-dispatch')
        decision=wait(lambda:next((x for x in self.lines('arbiter.jsonl') if x.get('event',{}).get('event_id')=='speech-snapshot'),None))
        self.assertEqual(decision['context']['inputs']['image'],{'frame_id':'closest'})
        self.assertEqual(decision['context']['inputs']['latest'],{'frame_id':'new-latest'})
        self.assertEqual(decision['context']['inputs']['text'],'unclear')
        self.call('cancel',{'session_id':sid});self.terminal(sid)

    def test_nested_composite_branch_and_device_leaf(self):
        plan=copy.deepcopy(self.plan)
        services={k:v for k,v in plan['services'].items() if k in ('audio','asr_model','asr','robot')}
        services['asr'].pop('on_event')
        services['wrapped']={'steps':[{'step_id':'transcribe','service':'asr','request':{'audio':{'from':'request.audio'}}},
            {'step_id':'pick','action':'R2R.Control.Barrier','params':{'choice':'yes'},'branches':{'field':'choice','cases':{'yes':'yes','no':'no'}}},
            {'step_id':'selected','service':'audio','waits':{'start':'pick.yes'},'request':{'operation':'filter','text':{'from':'steps.transcribe.result.text'}}},
            {'step_id':'excluded','service':'audio','waits':{'start':'pick.no'},'request':{'operation':'filter','text':'wrong'}},
            {'step_id':'deliver','service':'robot','devices':['robot01.arm'],'depends_on':'selected','request':{'operation':'device','command':'deliver'}}],
            'result':{'text':{'from':'steps.selected.result.text'}}}
        services['wrapped']['steps'].append({'step_id':'repeat_read','repeat':2,'steps':[{'step_id':'read','service':'audio','request':{'operation':'filter','text':'repeat'}}]})
        services['wrapped']['steps'].append({'step_id':'result','action':'R2R.Control.Barrier','params':{'ok':True}})
        task={'services':services,'input':plan['input'],'steps':[{'step_id':'run','service':'wrapped','request':{'audio':{'mock_transcript':'nested'}}}]}
        task['services']['wrapped']['timeout_ms']=5000
        sid=self.launch(task);report=self.terminal(sid)
        self.assertEqual(report['summary']['status'],'COMPLETED',report)
        self.assertEqual(next(e['result'] for e in report['events'] if e['step_id']=='run' and e['status']=='COMPLETED'),{'text':'nested'})
        self.assertTrue(any(e['status']=='SKIPPED' for e in report['events']))
        self.assertFalse(self.call('task_devices')['actions'])

    def test_bad_producer_input_or_output_is_local_failure(self):
        plan=copy.deepcopy(self.plan)
        plan['services']['asr']['on_event']['request']['audio']={'from':'event.data.missing'}
        sid=self.launch(plan);self.audio(sid,'unclear')
        self.expect(sid,'COMPOSITION_EVENT_FAILED')
        self.assertEqual(self.report(sid)['summary']['status'],'RUNNING')
        self.call('cancel',{'session_id':sid});self.terminal(sid)
        plan=copy.deepcopy(self.plan)
        plan['data_sources']['visitor_speech']['schema']['properties']['text']['type']='integer'
        sid=self.launch(plan);self.audio(sid,'unclear')
        self.expect(sid,'COMPOSITION_EVENT_FAILED')
        self.assertEqual(self.report(sid)['summary']['status'],'RUNNING')
        self.call('cancel',{'session_id':sid});self.terminal(sid)

def load_tests(loader, tests, pattern):
    return unittest.TestSuite(CompositionE2E(name) for name in CompositionE2E.__dict__ if name.startswith('test_'))

if __name__=='__main__':unittest.main()
