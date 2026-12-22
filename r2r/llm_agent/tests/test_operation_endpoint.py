"""Same protocol for manual execute()/while and callback-style residents."""
import copy
from pathlib import Path
import sys
import unittest
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'r2r_core/python_runtime'))
from r2r.operations import OperationEndpoint, OperationService, OperationPipeline


class EndpointTests(unittest.TestCase):
    def setUp(self):
        self.wire = []
        self.subscriptions = []
        self.unsubscriptions = []
        self.stop = False
        self.now = 0.0
        self.publish_hook = None
        def publish(topic, event):
            self.wire.append(copy.deepcopy(event))
            return True if self.publish_hook is None else self.publish_hook(topic, event)
        self.primitive = SimpleNamespace(params={}, _session_id='session', _step_id='pick', publish=publish,
            subscribe=lambda topic, fn: self.subscriptions.append((topic, fn)),
            unsubscribe=lambda topic: self.unsubscriptions.append(topic))
        self.endpoint = OperationEndpoint(self.primitive, 'demo', cancelled=lambda: self.stop, clock=lambda: self.now)

    def tearDown(self):
        self.publish_hook = None
        self.endpoint.close()

    def start(self):
        self.endpoint.start()
        self.endpoint.ready()

    def command(self, op='op', request='r', **changes):
        result = dict(schema_version='r2r.operation.v1', session_id='session', service_id='pick',
                      instance_id=self.endpoint.epoch, request_id=request, operation_id=op, payload={'target': 'cup'})
        result.update(changes)
        return result

    def request(self, **changes):
        self.endpoint.receive(self.command(**changes))
        return self.endpoint.next_request(timeout_ms=0)

    def test_initialize_only_reports_ready_when_author_explicitly_calls_ready(self):
        self.endpoint.start()
        self.assertEqual([e['status'] for e in self.wire], ['INITIALIZING'])
        self.endpoint.receive(self.command())
        with self.assertRaises(RuntimeError): self.endpoint.next_request()
        self.endpoint.ready()
        self.assertIsNone(self.endpoint.next_request(timeout_ms=0))
        self.assertEqual(self.wire[-1]['operation_protocol'], 'r2r.operation.v1')
        self.assertEqual(len(self.subscriptions), 1)

    def test_manual_loop_two_results_without_reinitialization(self):
        self.start()
        for index in range(2):
            request = self.request(op='op_'+str(index), request='request_'+str(index))
            self.assertEqual(self.endpoint.state, 'BUSY')
            self.endpoint.complete(request, data={'index': index})
            self.assertEqual(self.endpoint.state, 'READY')
        self.assertEqual(len(self.endpoint.history), 2)
        self.assertEqual(sum(e['status']=='INITIALIZING' for e in self.wire), 1)
        self.assertEqual(sum(e['status']=='OPERATION_COMPLETED' for e in self.wire), 2)

    def test_fail_is_an_operation_result_not_endpoint_shutdown(self):
        self.start(); request = self.request()
        result = self.endpoint.fail(request, message='object absent', data={'found': False})
        self.assertEqual(result['status'], 'OPERATION_FAILED')
        self.assertEqual(self.endpoint.state, 'READY')
        self.assertEqual(result['request_id'], 'r')

    def test_poll_handles_heartbeat_without_a_background_thread(self):
        self.start(); self.now = 1
        self.assertIsNone(self.endpoint.next_request(timeout_ms=0))
        self.assertEqual(sum(e['status']=='READY' for e in self.wire), 2)
        request = self.request()
        self.now = 2
        with self.assertRaises(RuntimeError): self.endpoint.ready()
        with self.assertRaises(RuntimeError): self.endpoint.next_request(timeout_ms=0)
        self.assertEqual(sum(e['status']=='READY' for e in self.wire), 2)
        self.endpoint.complete(request)

    def test_duplicate_command_returns_cached_result_and_never_returns_new_request(self):
        self.start(); request = self.request()
        first = self.endpoint.complete(request, data={'x': 1})
        for _ in range(10):
            self.endpoint.receive(request)
            self.assertIsNone(self.endpoint.next_request(timeout_ms=0))
        terminals = [e for e in self.wire if e['status']=='OPERATION_COMPLETED']
        self.assertEqual(len(terminals), 11)
        self.assertTrue(all(e == first for e in terminals))
        self.assertEqual(sum(e['status']=='OPERATION_STARTED' for e in self.wire), 1)

    def test_changed_same_operation_id_never_executes(self):
        self.start(); request = self.request(); first = self.endpoint.complete(request)
        for changed in (dict(request,payload={'new': True}),dict(request,request_id='new')):
            self.endpoint.receive(changed)
            self.assertIsNone(self.endpoint.next_request(timeout_ms=0))
        self.assertEqual(self.endpoint.history['op'][1], first)
        self.assertEqual(sum(e['status']=='OPERATION_STARTED' for e in self.wire), 1)

    def test_wrong_epoch_session_service_schema_and_extra_fields_are_ignored(self):
        self.start()
        for changes in ({'session_id':'other'},{'instance_id':'old'},{'service_id':'other'},
                        {'schema_version':'old'},{'unknown':True},{'operation_id':'../bad'}):
            self.endpoint.receive(self.command(**changes))
            self.assertIsNone(self.endpoint.next_request(timeout_ms=0))
        self.assertFalse(any(e['status']=='OPERATION_STARTED' for e in self.wire))

    def test_completion_must_match_active_identity_and_untouched_payload(self):
        self.start(); request = self.request()
        for changes in ({'request_id':'wrong'},{'operation_id':'wrong'},{'payload':{'changed':True}}):
            with self.assertRaises(ValueError): self.endpoint.complete(dict(request, **changes))
        self.assertEqual(self.endpoint.state,'BUSY')
        self.endpoint.complete(request)
        request2 = self.request(op='op2',request='r2')
        with self.assertRaises(ValueError): self.endpoint.complete(request)
        self.endpoint.complete(request2)

    def test_explicit_null_result_data_is_not_rewritten(self):
        self.start();request=self.request()
        event=self.endpoint.complete(request,data=None)
        self.assertIsNone(event['data'])
        self.assertEqual(self.endpoint.complete(request,data=None),event)
        with self.assertRaises(ValueError):self.endpoint.complete(request,data={})

    def test_double_completion_replays_but_conflicting_result_is_rejected(self):
        self.start(); request = self.request()
        first = self.endpoint.complete(request,data={'a':1})
        self.assertEqual(self.endpoint.complete(request,data={'a':1}),first)
        with self.assertRaises(ValueError): self.endpoint.fail(request,data={'a':1})
        with self.assertRaises(ValueError): self.endpoint.complete(request,data={'a':2})
        self.assertEqual(self.endpoint.history['op'][1],first)

    def test_cancellation_before_receiving_never_starts_action(self):
        self.start(); self.endpoint.receive(self.command()); self.stop=True
        self.assertIsNone(self.endpoint.next_request(timeout_ms=0))
        self.assertFalse(any(e['status']=='OPERATION_STARTED' for e in self.wire))

    def test_cancellation_during_started_publish_does_not_return_work(self):
        self.start()
        def hook(topic,event):
            if event['status']=='OPERATION_STARTED':self.stop=True
            return True
        self.publish_hook=hook
        self.assertIsNone(self.request())
        self.assertEqual(self.wire[-1]['status'],'OPERATION_CANCELLED')

    def test_cancellation_during_action_wins_over_success_and_no_ready(self):
        self.start(); request=self.request();self.stop=True
        event=self.endpoint.complete(request,data={'reported_success':True})
        self.assertEqual(event['status'],'OPERATION_CANCELLED')
        self.assertEqual(self.wire[-1]['status'],'OPERATION_CANCELLED')
        self.assertIsNone(self.endpoint.next_request(timeout_ms=0))

    def test_abandoning_active_operation_reports_fault_not_fake_cancel_or_success(self):
        self.start();self.request();self.stop=True;self.endpoint.close()
        self.assertEqual(self.endpoint.state,'STOPPED')
        self.assertEqual(self.wire[-1]['status'],'FAULT')
        self.assertFalse(any(e['status'] in {'OPERATION_COMPLETED','OPERATION_CANCELLED'} for e in self.wire))
        self.assertEqual(len(self.unsubscriptions),1)

    def test_context_exception_is_sanitized_and_subscription_always_removed(self):
        with self.assertRaisesRegex(ValueError,'sensitive'):
            with self.endpoint:
                raise ValueError('sensitive credential')
        self.assertNotIn('sensitive',str(self.wire))
        self.assertIn('FAULT',[e['status'] for e in self.wire])
        self.assertEqual(self.endpoint.state,'STOPPED')
        self.assertEqual(len(self.unsubscriptions),1)
        self.endpoint.close();self.assertEqual(len(self.unsubscriptions),1)

    def test_publish_failure_commits_result_and_never_reexecutes(self):
        self.start();request=self.request()
        self.publish_hook=lambda t,e:e['status']!='OPERATION_COMPLETED'
        with self.assertRaises(RuntimeError):self.endpoint.complete(request)
        self.assertIn('op',self.endpoint.history)
        self.assertEqual(self.endpoint.state,'FAULT')
        with self.assertRaises(RuntimeError):self.endpoint.next_request(timeout_ms=0)
        with self.assertRaises(RuntimeError):self.endpoint.ready()
        self.publish_hook=None
        self.endpoint.fault('transport unavailable')
        self.assertEqual(self.wire[-1]['status'],'FAULT')

    def test_started_delivery_failure_keeps_active_unknown(self):
        self.start();self.publish_hook=lambda t,e:e['status']!='OPERATION_STARTED'
        with self.assertRaises(RuntimeError):self.request()
        self.assertIsNotNone(self.endpoint._active)
        self.assertEqual(self.endpoint.state,'FAULT')
        self.publish_hook=None;self.endpoint.close()
        self.assertEqual(self.wire[-1]['status'],'FAULT')
        self.assertFalse(self.endpoint.history)

    def test_unsubscribe_failure_still_marks_closed_and_drains_queue(self):
        self.start();self.endpoint.receive(self.command())
        def broken(*args):raise OSError('unsubscribe failed')
        self.primitive.unsubscribe=broken
        with self.assertRaises(OSError):self.endpoint.close()
        self.assertEqual(self.endpoint.state,'STOPPED')
        self.assertTrue(self.endpoint.inbox.empty())
        self.endpoint.close()

    def test_exception_after_action_started_is_unknown_not_fabricated_failure(self):
        with self.assertRaises(ValueError):
            with self.endpoint:
                self.endpoint.ready()
                self.request()
                raise ValueError('private device error')
        self.assertEqual(self.wire[-1]['status'],'FAULT')
        self.assertFalse(any(e['status'] in {'OPERATION_COMPLETED','OPERATION_FAILED','OPERATION_CANCELLED'} for e in self.wire))
        self.assertNotIn('private device error',str(self.wire))
        self.assertEqual(len(self.unsubscriptions),1)

    def test_completed_then_ready_publish_failure_keeps_settled_result(self):
        self.start();request=self.request()
        self.publish_hook=lambda t,e:e['status']!='READY'
        with self.assertRaises(RuntimeError):self.endpoint.complete(request,data={'done':True})
        self.assertEqual(self.endpoint.history['op'][1]['status'],'OPERATION_COMPLETED')
        self.assertEqual(self.endpoint.state,'FAULT')
        self.assertFalse(self.endpoint._active)
        with self.assertRaises(RuntimeError):self.endpoint.next_request(timeout_ms=0)

    def test_partial_subscription_failure_is_cleaned_up(self):
        def broken(*args):raise OSError('subscribe failed')
        self.primitive.subscribe=broken
        with self.assertRaises(OSError):self.endpoint.start()
        self.assertEqual(len(self.unsubscriptions),1)
        self.assertEqual(self.endpoint.state,'STOPPED')
        self.assertFalse(any(e['status']=='READY' for e in self.wire))

    def test_invalid_results_do_not_silently_complete(self):
        self.start();request=self.request()
        for fields in ({'success':1},{'data':float('nan')},{'message':{'invalid':'type'}},
                       {'data':'x'*65536}):
            with self.assertRaises(ValueError):self.endpoint.complete(request,**fields)
        self.assertEqual(self.endpoint.state,'BUSY')
        self.assertFalse(self.endpoint.history)
        self.endpoint.fail(request,message='application rejected invalid output')

    def test_bounded_history_rejects_new_work_without_eviction(self):
        self.start();request=self.request();self.endpoint.complete(request)
        with patch.object(self.endpoint, 'history_limit', 1):
            self.assertIsNone(self.request(op='op2',request='r2'))
        self.assertEqual(self.wire[-1]['status'],'REJECTED')
        self.assertEqual(len(self.endpoint.history),1)

    def test_queue_overflow_does_not_run_actions_on_callback_thread(self):
        self.start()
        self.endpoint.receive(self.command('op1'))
        self.endpoint.receive(self.command('op2'))
        self.assertFalse(any(e['status']=='OPERATION_STARTED' for e in self.wire))
        req=self.endpoint.next_request(timeout_ms=0)
        self.assertEqual(req['operation_id'],'op1')
        self.endpoint.complete(req)
        self.assertIsNone(self.endpoint.next_request(timeout_ms=0))

    def test_poll_timeout_and_closed_lifecycle_guards(self):
        for value in (-1,30001,True,1.2):
            with self.assertRaises(ValueError):self.endpoint.next_request(timeout_ms=value)
        self.start();self.endpoint.close()
        for method in (self.endpoint.start,self.endpoint.ready,self.endpoint.next_request):
            with self.assertRaises(RuntimeError):method()
        self.endpoint.receive(self.command())
        self.assertTrue(self.endpoint.inbox.empty())

    def test_pipeline_understands_manual_results_and_waits_for_verifier(self):
        pipeline_events=[];commands=[]
        pipe=OperationPipeline('session',[{'step_id':'pick','milestone':'verify'},'pack'],
            lambda s,c:commands.append(c) or (self.endpoint.receive(c) if s=='pick' else None) or True,
            pipeline_events.append,clock=lambda:self.now,require_protocol=True)
        self.publish_hook=lambda t,e:pipe.handle(e) or True
        self.start()
        for service in ('verify','pack'):
            pipe.handle(dict(schema_version='r2r.operation.v1',session_id='session',service_id=service,
                instance_id=service+'_epoch',status='READY',operation_protocol='r2r.operation.v1'))
        pipe.submit('order',{})
        request=self.endpoint.next_request(timeout_ms=0)
        self.endpoint.complete(request,data={'held':True})
        self.assertEqual(commands[-1]['service_id'],'verify')
        self.assertFalse(any(e['status']=='STEP_COMPLETED' for e in pipeline_events))
        verify={k:v for k,v in commands[-1].items() if k!='payload'}
        pipe.handle(dict(verify,status='OPERATION_COMPLETED',data={'verdict':'PASS'}))
        self.assertEqual(commands[-1]['service_id'],'pack')
        # Late duplicated pick result cannot fire another verification request.
        before=len(commands);self.endpoint.receive(request);self.endpoint.next_request(timeout_ms=0)
        self.assertEqual(len(commands),before)
        self.assertTrue(any(e.get('duplicate') for e in pipeline_events))


class ServiceAdapterTests(unittest.TestCase):
    def test_service_uses_endpoint_and_cleans_on_action_exception(self):
        wire=[];resources=object();cleaned=[];calls=[];service=None
        def publish(topic,event):
            wire.append(copy.deepcopy(event))
            if event['status']=='READY' and not calls:
                service.receive(dict(schema_version='r2r.operation.v1',session_id='session',service_id='act',
                    instance_id=service.epoch,request_id='r',operation_id='op',payload={}))
            return True
        primitive=SimpleNamespace(params={},_session_id='session',_step_id='act',publish=publish,
            subscribe=lambda *a:None,unsubscribe=lambda *a:None)
        def execute(res,req):
            calls.append(res)
            raise ValueError('secret callback failure')
        service=OperationService(primitive,'demo',lambda:resources,execute,cleaned.append,
            cancelled=lambda:bool(calls))
        self.assertIsInstance(service,OperationEndpoint)
        service.run()
        self.assertEqual(calls,[resources]);self.assertEqual(cleaned,[resources])
        self.assertNotIn('secret',str(wire))
        self.assertEqual(sum(e['status']=='OPERATION_CANCELLED' for e in wire),1)

    def test_callback_mutation_cannot_change_operation_identity(self):
        wire=[]
        primitive=SimpleNamespace(params={},_session_id='session',_step_id='act',publish=lambda t,e:wire.append(e) or True,
            subscribe=lambda *a:None,unsubscribe=lambda *a:None)
        def execute(res,req):req['operation_id']='forged';return {'success':True}
        service=OperationService(primitive,'demo',lambda:None,execute,cancelled=lambda:False)
        with service:
            service.ready()
            command=dict(schema_version='r2r.operation.v1',session_id='session',service_id='act',
                instance_id=service.epoch,request_id='r',operation_id='original',payload={})
            service.process(None,command)
        result=next(e for e in wire if e['status']=='OPERATION_COMPLETED')
        self.assertEqual(result['operation_id'],'original')

    def test_cleanup_failure_reports_fault_and_unsubscribes(self):
        wire=[];unsub=[]
        p=SimpleNamespace(params={},_session_id='s',_step_id='act',publish=lambda t,e:wire.append(e) or True,
                         subscribe=lambda *a:None,unsubscribe=lambda t:unsub.append(t))
        def cleanup(r):raise ValueError('sensitive cleanup')
        service=OperationService(p,'demo',lambda:object(),lambda *a:None,cleanup,cancelled=lambda:True)
        service.run()
        self.assertEqual(service.state,'STOPPED');self.assertEqual(len(unsub),1)
        self.assertIn('FAULT',[e['status'] for e in wire]);self.assertNotIn('sensitive',str(wire))


if __name__=='__main__':unittest.main()
