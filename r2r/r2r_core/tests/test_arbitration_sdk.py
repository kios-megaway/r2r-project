"""Contracts for optional arbitration and managed progress across both modes."""
import sys
from pathlib import Path
import unittest
from types import SimpleNamespace
if '--standalone' in sys.argv:
    sys.argv.remove('--standalone')
else:
    sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'python_runtime'))
from r2r.base import R2RPrimitiveBase
from r2r.invocation import (declare_service, supports_arbitration, supports_service,
    validate_arbitration_decision, InvocationContext, handler_result, _handle)
from r2r.services import ResidentService

class Rule(R2RPrimitiveBase):
    def arbitrate(self,event,context):
        return {'kind':'intent','intent':'drink','slots':event['data']}

class ArbitrationSDK(unittest.TestCase):
    def test_capability_is_method_not_flag_and_serve_is_optional(self):
        self.assertTrue(supports_arbitration(Rule));self.assertFalse(supports_service(Rule))
        spec={};declare_service(spec,Rule)
        self.assertEqual(spec['arbitration_protocol'],'r2r.arbitration.v1')
        self.assertNotIn('supports_service',spec)
        with self.assertRaises(ValueError):declare_service({'supports_arbitration':True},R2RPrimitiveBase)
        with self.assertRaises(ValueError):declare_service({'supports_arbitration':False},Rule)

    def test_decorator_exposes_arbitration_with_standard_metadata(self):
        import r2r
        @r2r.primitive(name='R2R.Test.Arbitration',version='1.0.0',author='R2R',spec={
            'summary':'rule','args':[],'inputs':[],'outputs':[],'waits':[],'emits':[]})
        class Decorated(Rule):
            pass
        self.assertTrue(Decorated.__r2r_spec__['supports_arbitration'])
        self.assertEqual(Decorated.__r2r_spec__['version'],'1.0.0')

    def test_arbitrator_preserves_custom_ports_service_and_result_contract(self):
        import r2r
        from r2r import arbitration
        @r2r.primitive(name='R2R.Test.FullArbitrator',version='1.0.0',author='tests',spec={
            'summary':'Ordinary primitive plus arbitration',
            'args':[{'name':'label','type':'string','default':'test'}],
            'inputs':[{'name':'image','method':'stream','type':'sensor_msgs/msg/CompressedImage'}],
            'outputs':[{'name':'diagnostics','method':'stream','type':'std_msgs/msg/String'}],
            'waits':[{'name':'trigger'}],'emits':[{'name':'observed'}],
            'request_schema':{'type':'object','properties':{'text':{'type':'string'}},
                              'required':['text'],'additionalProperties':False},
            'result_channels':[{'name':'echo','type':'string'}]})
        class Full(r2r.Arbitrator):
            def serve(self, request, context):return {'echo':request['text']}
            def arbitrate(self, event, context):return arbitration.wait('no_change')
        spec=Full.__r2r_spec__
        self.assertTrue(spec['supports_service'])
        self.assertTrue(spec['supports_arbitration'])
        self.assertEqual(spec['inputs'][0]['name'],'image')
        self.assertEqual(spec['outputs'][0]['name'],'diagnostics')
        self.assertEqual(spec['waits'][0]['name'],'trigger')
        self.assertEqual(spec['emits'][0]['name'],'observed')
        primitive=Full()
        context=InvocationContext();context.interface='serve'
        self.assertEqual(_handle(primitive,{'text':'hello'},context).to_dict()['data'],{'echo':'hello'})
        with self.assertRaises(ValueError):_handle(primitive,{'other':'bad'},context)
        context.interface='arbitrate'
        frozen={'schema_version':'r2r.arbitration.context.v2','base':{'input_revision':1}}
        result=_handle(primitive,{'event':{},'context':frozen},context).to_dict()['data']
        self.assertEqual(result['decision'],{'kind':'wait','reason':'no_change'})
        self.assertEqual(primitive.monitor_status(),{'state':'DISABLED'})

    def test_model_arbitrator_does_not_require_super_setup(self):
        import r2r
        from unittest.mock import patch
        class Custom(r2r.Arbitrator):
            def setup(self):self.custom_ready=True
        primitive=Custom();primitive.params={'model':{'endpoint':'http://localhost/chat','model':'test'}}
        primitive.setup()
        with patch('r2r.model_arbitration.ModelArbitrator') as adapter:
            adapter.return_value.arbitrate.return_value={'decision':{'kind':'wait','reason':'no_change'}}
            for _ in range(2):
                result=primitive.arbitrate({}, {'base':{'session_id':'s'}})
                self.assertEqual(result['decision']['kind'],'wait')
            adapter.assert_called_once_with(primitive.params['model'])
        self.assertTrue(primitive.custom_ready)

    def test_shared_contract_digest_vectors(self):
        import json
        from r2r.arbitration import contract_digest
        fixtures=json.loads(Path(__file__).with_name('fixtures').joinpath('arbitration-digests.json').read_text())
        for row in fixtures:
            self.assertEqual(contract_digest(row['value']),row['sha256'])
        with self.assertRaises(ValueError):contract_digest({'x':float('nan')})

    def test_v2_invocation_freezes_base_before_author_code_runs(self):
        from r2r.arbitration import clarify
        class Chat(Rule):
            __r2r_spec__ = {'arbitration_protocol': 'r2r.arbitration.v2'}
            def arbitrate(self, event, context):
                context['base']['input_revision'] = 999
                return clarify('drink', {}, '喝水还是咖啡？', ['beverage'], ['e1'])
        spec={'arbitration_protocol':'r2r.arbitration.v2'};declare_service(spec,Chat)
        context=InvocationContext();context.interface='arbitrate'
        frozen={'schema_version':'r2r.arbitration.context.v2','base':{'input_revision':1}}
        result=_handle(Chat(),{'event':{},'context':frozen},context).to_dict()['data']
        self.assertEqual(result['base']['input_revision'],1)
        self.assertEqual(frozen['base']['input_revision'],1)
        self.assertEqual(result['decision'],{'kind':'wait','reason':'clarification'})

    def test_v2_closed_shapes_reject_action_question_and_forged_base(self):
        from r2r.arbitration import validate_draft, clarify, intent, wait
        valid=clarify('drink', {}, '喝什么？', ['beverage'], ['e1'])
        self.assertEqual(validate_draft(valid),valid)
        for bad in [wait('clarification'), {'decision': {'kind':'wait','reason':'invented'}},
                    {**valid,'decision':intent('drink')['decision']},
                    {**valid,'base':{}}, {**valid,'decision':{'kind':'unhandled'}},
                    {**valid,'draft':{'intent':'drink','partial_slots':[],'evidence_ids':['e1']}}]:
            with self.subTest(bad=bad), self.assertRaises(ValueError):validate_draft(bad)

    def test_event_helper_uses_one_shared_session_source(self):
        p=Rule();p._session_id='session';sent=[]
        p.publish=lambda topic,data:sent.append((topic,data)) or True
        self.assertTrue(p.emit_task_event('speech',{'text':'water'},event_id='utterance_1',event_type='speech.final'))
        self.assertEqual(sent[0][0],'task_events/session/speech')
        self.assertEqual(sent[0][1]['event_id'],'utterance_1')
        with self.assertRaises(ValueError):p.emit_task_event('../speech',{},event_id='utterance_1')

    def test_decision_contract_and_business_channel_independence(self):
        for bad in [None,{}, {'kind':'intent','intent':'../bad'}, {'kind':'update'},
                    {'kind':'cancel','target':'other/session'}, {'kind':'intent','intent':'drink','new_instance':1},
                    {'kind':'update','slots':[]},{'kind':'unhandled','action':'move'}]:
            with self.assertRaises(ValueError):validate_arbitration_decision(bad)
        primitive=Rule();primitive.__class__.__r2r_spec__={'result_channels':[{'name':'business','type':'string'}]}
        context=InvocationContext();context.interface='arbitrate'
        result=_handle(primitive,{'event':{'data':{'beverage':'water'}},'context':{}},context)
        self.assertEqual(result.to_dict()['data']['intent'],'drink')

    def test_managed_checkpoint_stays_outside_business_data(self):
        context=InvocationContext()
        outcome=handler_result(context.result({'spoken':2},checkpoint={'next_section':3}))
        self.assertEqual(outcome['data'],{'spoken':2});self.assertEqual(outcome['checkpoint'],{'next_section':3})
        with self.assertRaises(ValueError):context.result({},checkpoint='invalid')

    def test_wire_interface_checkpoint_cancel_and_round_above_32(self):
        events=[]
        primitive=SimpleNamespace(_session_id='session',_step_id='brain',params={'channel':'task_services'},
            publish=lambda topic,data:events.append(data) or True,
            subscribe=lambda *args:True,unsubscribe=lambda *args:None)
        endpoint=ResidentService(primitive,cancelled=lambda:False)
        with endpoint:
            endpoint.ready()
            request={'schema_version':'r2r.operation.v1','session_id':'session','service_id':'brain',
                'instance_id':endpoint.epoch,'operation_id':'round_40','request_id':'round_40',
                'interface':'arbitrate','payload':{'event':{},'context':{}},
                'activation':{'session_id':'session','scope_id':'drink','round':40,'step_id':'ask',
                              'activation_id':'session/round_40'}}
            endpoint.receive(request);accepted=endpoint.next_request(timeout_ms=0)
            self.assertEqual(accepted['interface'],'arbitrate')
            result=endpoint.complete(accepted,data={'kind':'unhandled'},checkpoint={'next_section':2})
            self.assertEqual(result['checkpoint'],{'next_section':2})
            self.assertNotIn('checkpoint',result['data'])


    def test_invalid_service_input_is_scoped_to_one_invocation(self):
        from r2r.invocation import _invoke, RequestValidationError
        class Echo(R2RPrimitiveBase):
            __r2r_spec__={'request_schema':{'type':'object','properties':{'text':{'type':'string'}},'required':['text'],'additionalProperties':False}}
            def serve(self,request,context):
                return {'text':request['text']}
        primitive=Echo();primitive.params={}
        with self.assertRaises(RequestValidationError):_invoke(primitive,{},InvocationContext())
        requests=[{'session_id':'session','request_id':'r'+str(i),'operation_id':'o'+str(i),
                   'service_id':'echo','instance_id':'one','payload':payload}
                  for i,payload in enumerate([{}, {'text':'after-invalid'}])]
        primitive._session_id='session';primitive._step_id='echo';primitive.params['channel']='task_services'
        endpoint=ResidentService(primitive)
        endpoint.ready=lambda:None;endpoint.service_cancelled=lambda:not requests
        endpoint.next_request=lambda:requests.pop(0)
        completed=[]
        endpoint.complete=lambda request,**value:completed.append(value)
        endpoint.serve(lambda payload,context:_handle(primitive,payload,context))
        self.assertEqual(len(completed),2)
        self.assertFalse(completed[0]['success'])
        self.assertIn('missing required',completed[0]['message'])
        self.assertEqual(completed[1]['data'],{'text':'after-invalid'})

    def test_business_fault_is_not_disguised_as_input_rejection(self):
        from r2r.invocation import _invoke, RequestValidationError
        class Fault(R2RPrimitiveBase):
            __r2r_spec__={}
            def serve(self,request,context):raise ValueError('hardware fault')
        with self.assertRaises(ValueError) as caught:_invoke(Fault(),{},InvocationContext())
        self.assertNotIsInstance(caught.exception,RequestValidationError)

if __name__=='__main__':unittest.main()
