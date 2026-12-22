import sys
from pathlib import Path
import threading
import unittest
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'python_runtime'))
from r2r.services import ResidentService, ServiceRequest


class ResidentServiceTests(unittest.TestCase):
    def setUp(self):
        self.events = []
        self.subscriptions = {}
        self.stopped = False
        self.primitive = SimpleNamespace(_session_id='session', _step_id='vlm', params={'channel':'task_services'},
            publish=lambda topic, data: self.events.append(data) or True,
            subscribe=lambda topic, cb: self.subscriptions.__setitem__(topic, cb),
            unsubscribe=lambda topic: self.subscriptions.pop(topic, None))
        self.service = ResidentService(self.primitive, cancelled=lambda:self.stopped)
        self.service.start(); self.service.ready()

    def tearDown(self):
        self.stopped = True; self.service.close()
        self.assertFalse(self.subscriptions)

    def command(self, ident, **changes):
        request = dict(schema_version='r2r.operation.v1', session_id='session', service_id='vlm',
            instance_id=self.service.epoch, operation_id=ident, request_id=ident, payload={'prompt':ident})
        request.update(changes)
        return request

    def control(self, ident, command='cancel', **changes):
        result = dict(schema_version='r2r.service.control.v1', session_id='session', service_id='vlm',
                      instance_id=self.service.epoch, request_id=ident, command=command)
        result.update(changes)
        self.service.control(result)

    def test_invocation_identity_roundtrip_and_wrong_session_rejection(self):
        identity = dict(invocation_id='session/call', parent_id='session/parent', batch_id='session/batch')
        self.service.receive(self.command('call', invocation=identity))
        request = self.service.next_request(timeout_ms=0)
        self.assertIsNotNone(request)
        context = ServiceRequest(self.service, request)
        self.assertEqual(context.batch_id, 'session/batch')
        self.assertEqual(context.parent_id, 'session/parent')
        self.service.complete(request, data={})
        for key in ('invocation_id', 'parent_id', 'batch_id'):
            bad = dict(identity, **{key: 'other/identity'})
            self.assertIsNone(self.service._request(self.command('call', invocation=bad)))

    def test_cancel_one_request_preserves_model_owner_and_next_request(self):
        self.service.receive(self.command('arrival'))
        first=self.service.next_request(timeout_ms=0)
        self.control('arrival')
        self.assertTrue(self.service.cancelled())
        self.assertFalse(self.service.service_cancelled())
        result=self.service.complete(first, data={'verdict':'match'})
        self.assertEqual(result['status'],'OPERATION_CANCELLED')
        self.service.receive(self.command('departure'))
        second=self.service.next_request(timeout_ms=0)
        self.assertIsNotNone(second)
        self.assertFalse(self.service.cancelled())
        self.assertEqual(self.service.complete(second,data={'verdict':'no_match'})['status'],'OPERATION_COMPLETED')
        self.assertEqual(self.service.epoch, second['instance_id'])

    def test_wrong_scope_and_stale_epoch_cannot_cancel(self):
        self.service.receive(self.command('arrival'));first=self.service.next_request(timeout_ms=0)
        for changes in [{'session_id':'other'},{'service_id':'other'},{'instance_id':'old'}]:
            self.control('arrival',**changes)
        self.control('departure')
        self.assertFalse(self.service.cancelled())
        self.service.complete(first,data={})

    def test_query_is_read_only_and_replays_same_receipt(self):
        self.service.receive(self.command('arrival'));first=self.service.next_request(timeout_ms=0)
        result=self.service.complete(first,data={'model':'loaded_once'})
        self.control('arrival','query')
        self.assertEqual(self.events[-1],result)
        self.assertEqual(sum(e['status']=='OPERATION_STARTED' for e in self.events),1)
        self.control('absent','query')
        self.assertEqual(self.events[-1],result)

    def test_activation_metadata_is_validated_and_preserved(self):
        activation=dict(session_id='session', scope_id='reception', round=2,
                        step_id='ask', activation_id='session/reception__2__ask')
        self.service.receive(self.command('reception__2__ask', activation=activation))
        request=self.service.next_request(timeout_ms=0)
        context=ServiceRequest(self.service, request)
        self.assertEqual(context.activation, activation)
        context.activation['round']=99
        self.assertEqual(request['activation']['round'],2)
        self.service.complete(request,data={})
        for changes in [dict(session_id='other'),dict(round=True),dict(round=0),
                        dict(activation_id='session/reception__1__ask')]:
            bad=dict(activation, **changes)
            self.service.receive(self.command('reception__2__ask', activation=bad))
            self.assertIsNone(self.service.next_request(timeout_ms=0))
        self.assertEqual(sum(e['status']=='OPERATION_STARTED' for e in self.events),1)

    def test_stop_receipt_is_bound_to_the_current_activation(self):
        from r2r.base import R2RPrimitiveBase
        from r2r.cancellation import stop_receipt
        activation = dict(session_id='session',scope_id='phase',round=1,
                          step_id='move',activation_id='session/phase__1__move')
        primitive = R2RPrimitiveBase()
        primitive.params = {'__activation': activation}
        result = primitive.create_stopped_result(evidence={'controller_state': 'STOPPED'}).to_dict()
        self.assertFalse(result['success'])
        self.assertEqual(result['data']['stop_receipt'],stop_receipt(activation,evidence={'controller_state':'STOPPED'}))
        request = self.command('phase__1__move',activation=activation)
        self.service.receive(request)
        received = self.service.next_request(timeout_ms=0)
        context = ServiceRequest(self.service,received)
        self.assertEqual(context.stopped()['stop_receipt']['activation_id'],'session/phase__1__move')
        self.service.complete(received,data=context.stopped())
        for bad in [None,{},dict(session_id='other',activation_id='session/move')]:
            with self.assertRaises(ValueError):stop_receipt(bad)
        with self.assertRaises(ValueError):stop_receipt(activation,evidence='STOPPED')

    def test_device_grants_follow_the_call_and_stop_receipt(self):
        from r2r.base import R2RPrimitiveBase
        activation = dict(session_id='session', scope_id='task', round=1,
                          step_id='move', activation_id='session/move')
        grants = [dict(device='robot.arm', activation_id='session/move',
                       authority_id='a' * 32, generation=2, fence=17)]
        self.service.receive(self.command('move', activation=activation, device_grants=grants))
        request = self.service.next_request(timeout_ms=0)
        self.assertIsNotNone(request)
        context = ServiceRequest(self.service, request)
        self.assertEqual(context.device_grants, grants)
        self.assertEqual(context.stopped()['stop_receipt']['grants'], grants)
        primitive = R2RPrimitiveBase()
        primitive.params = dict(__activation=activation, __device_grants=grants)
        returned = primitive.device_grants
        returned[0]['fence'] = 999
        self.assertEqual(primitive.device_grants, grants)
        result = primitive.create_device_result(evidence={'state': 'STOPPED'}).to_dict()
        self.assertTrue(result['success'])
        self.assertEqual(result['data']['stop_receipt']['grants'], grants)
        self.service.complete(request, data=context.stopped())
        self.service.receive(self.command('bad', device_grants=grants))
        self.assertIsNone(self.service.next_request(timeout_ms=0))
        from r2r.cancellation import validate_device_grants
        for field, value in [('generation', True), ('fence', 0), ('activation_id', 'old/move'), ('authority_id', 'bad')]:
            bad = [dict(grants[0], **{field: value})]
            with self.assertRaises(ValueError):validate_device_grants(bad, 'session/move')
        with self.assertRaises(ValueError):validate_device_grants(grants * 2, 'session/move')

    def test_serve_uses_one_owner_thread_and_different_prompts(self):
        seen=[]
        def handler(payload, context):
            seen.append((payload['prompt'],threading.get_ident(),context.request_id))
            if len(seen)==2:self.stopped=True
            return {'verdict':'match'}
        self.service.receive(self.command('arrival'))
        original=self.service.complete
        def complete(request, **kwargs):
            result=original(request, **kwargs)
            if request['request_id']=='arrival':self.service.receive(self.command('departure'))
            return result
        self.service.complete=complete
        self.service.serve(handler)
        self.assertEqual([x[0] for x in seen],['arrival','departure'])
        self.assertEqual({x[1] for x in seen},{threading.get_ident()})

class ReplicaStateTests(unittest.TestCase):
    def setUp(self):
        self.events, self.calls = [], []
        self.primitive = SimpleNamespace(_session_id='session',_step_id='replica',
            params={'channel':'task_services','__replica_policy': {'token':'secret','scheduling': {
                'stateful_handoff':True,'state_format':'counter.v1','state_model':'partitioned'}}},
            publish=lambda topic,data:self.events.append(data) or True,
            export_state=lambda context: self.record('export',context) or {'count':3},
            import_state=lambda state,context:self.record('import',context),
            export_delta=lambda context: {'count':3},
            merge_state=lambda delta,context:self.record('merge',context))
        self.service=ResidentService(self.primitive,cancelled=lambda:False)

    def record(self, name, context):
        self.calls.append((name,context,threading.get_ident()))

    def command(self, command, correlation, **fields):
        return dict(schema_version='r2r.state.v1',session_id='session',service_id='replica',
                    instance_id=self.service.epoch,token='secret',correlation_id=correlation,
                    command=command,context=fields)

    def apply(self, command, correlation, **fields):
        self.service.state_receive(self.command(command,correlation,**fields))
        self.service._state_control()
        return self.events[-1]

    def test_partition_snapshot_fences_and_duplicate_ack(self):
        first=self.apply('import','a',state={'count':3},affinity_key='arm',version=2,epoch=3)
        self.assertTrue(first['success'])
        duplicate=self.apply('import','a',state={'count':3},affinity_key='arm',version=2,epoch=3)
        self.assertEqual(first,duplicate)
        self.assertEqual(len(self.calls),1)
        for command,version,epoch in [('import',1,3),('import',2,2),('export',1,3),('export',2,2)]:
            self.assertFalse(self.apply(command,command+str(version)+str(epoch),
                state={'count':1},affinity_key='arm',version=version,epoch=epoch)['success'])
        request=dict(schema_version='r2r.operation.v1',session_id='session',service_id='replica',
            instance_id=self.service.epoch,request_id='call',operation_id='call',payload={},
            replica_context=dict(affinity_key='arm',version=2,epoch=2,state_format='counter.v1'))
        self.assertIsNone(self.service._request(request))
        request['replica_context']['epoch']=3
        self.assertIsNotNone(self.service._request(request))
        self.assertEqual({call[2] for call in self.calls},{threading.get_ident()})

    def test_merge_cursor_rejects_gaps_and_deduplicates_versions(self):
        self.primitive.params['__replica_policy']['scheduling']['state_model']='mergeable'
        self.assertFalse(self.apply('merge','gap',version=2,delta={'count':3})['success'])
        self.assertTrue(self.apply('merge','one',version=1,delta={'count':3},update_id='update-1')['success'])
        self.assertTrue(self.apply('merge','duplicate',version=1,delta={'count':3},update_id='update-1')['success'])
        self.assertEqual([call[0] for call in self.calls],['merge'])
        self.assertTrue(self.apply('import','snapshot',version=8,state={'count':10})['success'])
        self.assertTrue(self.apply('merge','after',version=9,delta={'count':11})['success'])
        self.assertEqual(self.service._merge_cursor,9)

    def test_wrong_authority_or_instance_cannot_enqueue_state_hooks(self):
        for changes in ({'token':'wrong'},{'session_id':'other'},{'instance_id':'old'},{'service_id':'other'}):
            command=self.command('export','blocked')
            command.update(changes)
            self.service.state_receive(command)
        self.service._state_control()
        self.assertEqual(self.calls,[])
        self.assertEqual(self.events,[])


if __name__=='__main__':unittest.main()
