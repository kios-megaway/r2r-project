"""One handler through direct and resident dispatch, in runtime and SDK copies."""
import os
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, os.environ.get('R2R_TEST_PYTHON_PACKAGE', str(ROOT / 'python_runtime')))
import r2r
from r2r import InvocationContext, R2RPrimitiveBase, ServiceRequest
from r2r.invocation import handler_result, validate_result_channels


ACTIVATION = dict(session_id='session', step_id='move', scope_id='phase', round=1,
                  activation_id='session/move')
GRANTS = [dict(device='robot.arm', activation_id='session/move', authority_id='a' * 32,
               generation=1, fence=2)]


class Handler(R2RPrimitiveBase):
    def __init__(self):
        super().__init__()
        self.params = dict(prompt='door', __activation=ACTIVATION, __device_grants=GRANTS)
        self._session_id = 'session'
        self._step_id = 'owner'
        self.events = []
        self.calls = []
        self.failure = None
        self.cancel = False
        self.subscriptions = {}

    def setup(self):
        self.calls.append('setup')
        self.model = object()
        if self.failure == 'setup':
            raise RuntimeError('partial initialization')

    def serve(self, payload, context):
        self.calls.append(('handle', id(self.model), context.activation))
        self.last_context = context
        if self.failure == 'handle':
            raise RuntimeError('handler failed')
        return context.result(dict(prompt=payload['prompt'], **context.stopped()),
                              success=self.failure != 'result', message='handled')

    def teardown(self):
        self.calls.append('teardown')
        self.model = None

    def publish(self, topic, event):
        self.events.append(event)
        if event['status'] == 'READY' and not hasattr(self, 'sent'):
            self.sent = True
            self.send('one', 'door')
        if event['status'] == 'OPERATION_COMPLETED':
            if event['request_id'] == 'one':
                self.send('two', 'drink')
            else:
                self.cancel = True
        if event['status'] in {'OPERATION_FAILED', 'OPERATION_CANCELLED'}:
            self.cancel = True
        return True

    def send(self, ident, prompt):
        event = next(item for item in self.events if item['status'] == 'READY')
        activation = dict(ACTIVATION, activation_id='session/' + ident, step_id=ident)
        grants = [dict(GRANTS[0], activation_id=activation['activation_id'])]
        request = dict(schema_version='r2r.operation.v1', session_id='session', service_id='owner',
                       instance_id=event['instance_id'], operation_id=ident, request_id=ident,
                       payload=dict(prompt=prompt), activation=activation, device_grants=grants)
        channel = self.params.get('channel', 'task_services')
        self.subscriptions['operations/session/' + channel + '/command/owner'](request)

    def subscribe(self, topic, callback):
        self.subscriptions[topic] = callback
        return True

    def unsubscribe(self, topic):
        self.subscriptions.pop(topic, None)


class InvocationTests(unittest.TestCase):
    def test_declared_result_channels_are_normalized_and_validated(self):
        class Contract(R2RPrimitiveBase):
            __r2r_spec__ = {'result_channels': [
                {'name': 'front_image', 'type': 'object'},
                {'name': 'debug', 'type': 'string', 'required': False}]}

        primitive = Contract()
        validate_result_channels(primitive, {'front_image': {'path': '/tmp/frame'}})
        for result in ({}, {'front_image': {}, 'unknown': 1},
                       {'front_image': 'not an object'}):
            with self.subTest(result=result), self.assertRaises(ValueError):
                validate_result_channels(primitive, result)

    def test_request_contract_is_identical_in_finite_and_resident_modes(self):
        class Contract(Handler):
            __r2r_spec__ = {'args': [{'name': 'weights'}], 'request_schema': {
                'type': 'object', 'additionalProperties': False, 'required': ['prompt'],
                'properties': {'prompt': {'type': 'string'},
                               'language': {'type': 'string', 'enum': ['zh', 'en'], 'default': 'zh'}}}}

            def serve(self, payload, context):
                self.payloads.append(payload.copy())
                return super().serve(payload, context)

        for service in (False, True):
            primitive = Contract()
            primitive.payloads = []
            if service:
                primitive.params = dict(channel='task_services', weights='model')
            else:
                primitive.params['weights'] = 'model'
            with patch.object(r2r, 'is_cancelled', lambda: primitive.cancel):
                primitive.execute()
            self.assertEqual([p['language'] for p in primitive.payloads], ['zh'] * (2 if service else 1))
            self.assertTrue(all('weights' not in p for p in primitive.payloads))
            self.assertEqual(primitive.params['weights'], 'model')

    def test_request_validation_rejects_before_user_handler_and_setup(self):
        from r2r.invocation import _handle
        class Contract(Handler):
            __r2r_spec__ = {'request_schema': {'type': 'object', 'required': ['prompt'],
                'additionalProperties': False, 'properties': {'prompt': {'type': 'string'}}}}
        for payload in ({}, {'prompt': 1}, {'prompt': 'ok', 'extra': True}):
            for service in (False, True):
                primitive = Contract()
                with self.subTest(payload=payload, service=service), self.assertRaises(ValueError):
                    if service:
                        _handle(primitive, payload, InvocationContext())
                    else:
                        primitive.params = payload
                        primitive.execute()
                self.assertEqual(primitive.calls, [])

    def test_function_primitives_validate_before_annotation_coercion(self):
        import io
        import json
        namespace = {'calls': []}
        exec("""
import r2r
@r2r.primitive(name='R2R.Test.FunctionContract', version='1.0.0', author='tests', spec={
    'summary': '', 'args': [], 'inputs': [], 'outputs': [], 'waits': [], 'emits': [],
    'request_schema': {'type': 'object', 'additionalProperties': False,
                       'properties': {'value': {'type': 'integer', 'default': 7}}}})
def add(value: int = 0):
    calls.append(value)
    return {'number': value}
""", namespace)
        primitive = namespace['UserPrimitive']()
        self.assertEqual(primitive.execute('{}')['data'], {'number': 7})
        with patch('sys.stderr', new_callable=io.StringIO):
            result = primitive.execute(json.dumps({'value': '2'}))
        self.assertFalse(result['success'])
        self.assertIn('request.value', result['message'])
        self.assertEqual(namespace['calls'], [7])

    def test_nested_request_validation_defaults_and_binding_checks(self):
        from r2r.request_contract import normalize_value
        schema = {'type': 'object', 'properties': {'images': {'type': 'array',
            'items': {'type': 'object', 'required': ['id'], 'properties': {
                'id': {'type': 'integer'}, 'enabled': {'type': 'boolean', 'default': True}}}}}}
        payload = {'images': [{'id': 2}]}
        self.assertEqual(normalize_value(payload, schema), {'images': [{'id': 2, 'enabled': True}]})
        self.assertEqual(payload, {'images': [{'id': 2}]})
        with self.assertRaisesRegex(ValueError, r'images\[0\].id'):
            normalize_value({'images': [{'id': True}]}, schema)
        self.assertEqual(normalize_value({'from': 'steps.x.result'}, schema, bindings=True),
                         {'from': 'steps.x.result'})
        with self.assertRaises(ValueError):
            normalize_value({'from': 'steps.x.result', 'default': 'bad'}, schema, bindings=True)

    def test_direct_dispatch_is_finite_and_uses_current_grants(self):
        primitive = Handler()
        with patch.object(r2r, 'is_cancelled', lambda: False):
            result = primitive.execute()
        self.assertTrue(result['success'])
        self.assertEqual(result['data']['prompt'], 'door')
        self.assertEqual(result['data']['stop_receipt']['grants'], GRANTS)
        self.assertEqual(primitive.calls[0], 'setup')
        self.assertEqual(primitive.calls[-1], 'teardown')
        self.assertIsInstance(primitive.last_context, InvocationContext)
        self.assertEqual(primitive.last_context.request_id, 'move')
        self.assertEqual(primitive.last_context.activation, ACTIVATION)
        self.assertFalse(primitive.subscriptions)

    def test_same_class_serves_twice_with_one_setup_and_one_teardown(self):
        primitive = Handler()
        primitive.params = dict(channel='task_services', weights='model-v1')
        with patch.object(r2r, 'is_cancelled', lambda: primitive.cancel):
            result = primitive.execute()
        self.assertTrue(result['success'])
        self.assertEqual(primitive.calls.count('setup'), 1)
        self.assertEqual(primitive.calls.count('teardown'), 1)
        calls = [item for item in primitive.calls if isinstance(item, tuple)]
        self.assertEqual(len(calls), 2)
        self.assertEqual(calls[0][1], calls[1][1])
        terminals = [event for event in primitive.events if event['status'] == 'OPERATION_COMPLETED']
        self.assertEqual([event['data']['prompt'] for event in terminals], ['door', 'drink'])
        self.assertNotEqual(terminals[0]['data']['stop_receipt']['grants'],
                            terminals[1]['data']['stop_receipt']['grants'])
        self.assertIsInstance(primitive.last_context, InvocationContext)
        self.assertIsInstance(primitive.last_context, ServiceRequest)
        self.assertFalse(primitive.subscriptions)

    def test_explicit_failure_is_preserved_in_both_modes(self):
        for service in [False, True]:
            with self.subTest(service=service):
                primitive = Handler()
                primitive.failure = 'result'
                if service:
                    primitive.params = dict(channel='task_services')
                with patch.object(r2r, 'is_cancelled', lambda: primitive.cancel):
                    result = primitive.execute()
                if service:
                    terminals = [event for event in primitive.events if event['status'] == 'OPERATION_FAILED']
                    self.assertEqual(len(terminals), 1)
                    result = terminals[0]
                else:
                    self.assertFalse(result['success'])
                self.assertEqual(result['message'], 'handled')
                self.assertIn('stop_receipt', result['data'])

    def test_teardown_runs_after_partial_setup_and_handler_failures(self):
        for service in [False, True]:
            for failure in ['setup', 'handle']:
                with self.subTest(service=service, failure=failure):
                    primitive = Handler()
                    primitive.failure = failure
                    if service:
                        primitive.params = dict(channel='task_services')
                    with patch.object(r2r, 'is_cancelled', lambda: False):
                        with self.assertRaises(RuntimeError):
                            primitive.execute()
                    self.assertEqual(primitive.calls[-1], 'teardown')
                    self.assertFalse(primitive.subscriptions)
                    if failure == 'setup':
                        self.assertFalse(any(event['status'] == 'READY' for event in primitive.events))

    def test_cancelled_finite_handler_cannot_report_success(self):
        primitive = Handler()
        with patch.object(r2r, 'is_cancelled', lambda: True):
            result = primitive.execute()
        self.assertFalse(result['success'])
        self.assertEqual(result['data']['stop_receipt']['grants'], GRANTS)

    def test_business_fields_are_not_interpreted_as_an_outcome(self):
        value = dict(success=False, data='business field', message='business field')
        result = handler_result(value)
        self.assertTrue(result['success'])
        self.assertEqual(result['data'], value)
        for value in [None, False, 1, [], '']:
            with self.assertRaises(ValueError):
                handler_result(value)

    def test_context_snapshots_and_receipts_cannot_be_changed_by_mutation(self):
        context = InvocationContext(activation=ACTIVATION, device_grants=GRANTS)
        context.activation['activation_id'] = 'other'
        context.device_grants[0]['fence'] = 100
        receipt = context.stopped(evidence=dict(controller_state='STOPPED'))
        self.assertEqual(receipt['stop_receipt']['grants'], GRANTS)
        self.assertEqual(receipt['stop_receipt']['activation_id'], 'session/move')
        with self.assertRaises(ValueError):
            InvocationContext(activation=dict(ACTIVATION, activation_id='other'), device_grants=GRANTS)
        with self.assertRaises(ValueError):
            InvocationContext().stopped()
        with self.assertRaises(ValueError):
            context.result(success='false')

    def test_old_execute_override_keeps_its_lifecycle(self):
        class Legacy(Handler):
            def execute(self):
                return self.create_result(True).add_data('legacy', True)
        primitive = Legacy()
        self.assertTrue(primitive.execute().to_dict()['data']['legacy'])
        self.assertEqual(primitive.calls, [])

    def test_declared_serve_capability_is_derived_from_method(self):
        from r2r.invocation import declare_service
        spec = {}
        declare_service(spec, Handler)
        self.assertEqual(spec, {'supports_service': True,
                                'operation_protocol': 'r2r.operation.v1'})
        class Finite(R2RPrimitiveBase):
            pass
        plain = {}
        declare_service(plain, Finite)
        self.assertEqual(plain, {})
        with self.assertRaises(ValueError):
            declare_service({'supports_service': True}, Finite)

    def test_explicit_execute_is_bypassed_only_on_service_promotion(self):
        import json
        class Explicit(Handler):
            def execute(self):
                self.calls.append('execute')
                return self.execute_once()
        primitive = Explicit()
        with patch.object(r2r, 'is_cancelled', lambda: primitive.cancel):
            result = primitive.execute_wrapper(json.dumps(primitive.params))
        self.assertTrue(result['success'])
        self.assertEqual(primitive.calls[0], 'execute')
        for channel in ['task_services', 'task_goal', 'custom_pipeline']:
            with self.subTest(channel=channel):
                primitive = Explicit()
                with patch.object(r2r, 'is_cancelled', lambda: primitive.cancel):
                    result = primitive.execute_wrapper(json.dumps(dict(
                        channel=channel, __operation_service=channel == 'custom_pipeline')))
                self.assertTrue(result['success'])
                self.assertNotIn('execute', primitive.calls)
                self.assertEqual(primitive.calls.count('setup'), 1)
                self.assertEqual(primitive.calls.count('teardown'), 1)
                self.assertEqual(sum(e['status'] == 'OPERATION_COMPLETED' for e in primitive.events), 2)
                self.assertEqual(primitive.last_context.service_id, 'owner')
                self.assertTrue(primitive.last_context.instance_id)

    def test_business_channel_does_not_promote_a_finite_primitive(self):
        primitive = Handler()
        primitive.params['channel'] = 'camera-3'
        with patch.object(r2r, 'is_cancelled', lambda: False):
            result = primitive.execute()
        self.assertTrue(result['success'])
        self.assertFalse(primitive.events)

    def test_previous_handle_api_still_runs_without_claiming_service_capability(self):
        from r2r.invocation import supports_service
        class Previous(Handler):
            serve = R2RPrimitiveBase.serve
            handle = Handler.serve
        for service in [False, True]:
            primitive = Previous()
            self.assertFalse(supports_service(primitive))
            if service:
                primitive.params = {'channel': 'task_services'}
            with patch.object(r2r, 'is_cancelled', lambda: primitive.cancel):
                result = primitive.execute()
            self.assertTrue(result['success'])
            self.assertEqual(primitive.calls.count('setup'), 1)

    def test_finite_context_uses_real_worker_identity_without_dynamic_metadata(self):
        primitive = Handler()
        primitive.params = dict(prompt='door')
        with patch.object(r2r, 'is_cancelled', lambda: False):
            result = primitive.execute()
        self.assertEqual(result['data']['stop_receipt']['activation_id'], 'session/owner')
        self.assertEqual(primitive.last_context.activation['step_id'], 'owner')


class InvocationIdentityTests(unittest.TestCase):
    def test_copy_isolation_and_validation(self):
        from r2r.invocation import InvocationContext
        identity = dict(invocation_id='s/leaf', parent_id='s/call', batch_id='s/batch')
        context = InvocationContext(session_id='s', request_id='leaf', invocation=identity)
        identity['batch_id'] = 'other'
        self.assertEqual(context.batch_id, 's/batch')
        context.invocation['parent_id'] = 'changed'
        self.assertEqual(context.parent_id, 's/call')
        self.assertEqual(context.invocation_id, 's/leaf')
        for key, value in [('invocation_id', 's/other'), ('parent_id', 'x/call'),
                           ('batch_id', ''), ('batch_id', 'x/batch'), ('parent_id', 's/leaf')]:
            bad = dict(context.invocation, **{key: value})
            with self.assertRaises(ValueError):
                InvocationContext(session_id='s', request_id='leaf', invocation=bad)


class ReplicaDeclarationTests(unittest.TestCase):
    def test_state_hooks_must_exist_and_be_synchronous_with_supported_signatures(self):
        from r2r.invocation import declare_service
        import copy
        spec=dict(execution=dict(side_effects=[]),scheduling=dict(replica_safe=True,
            stateful_handoff=True,state_format='counter.v1',routing_mode='affinity'))
        class Partitioned(R2RPrimitiveBase):
            def serve(self,request,context): pass
            def export_state(self,context): return {}
            def import_state(self,state,context): pass
        declare_service(copy.deepcopy(spec),Partitioned)
        class Missing(R2RPrimitiveBase):
            def serve(self,request,context): pass
        with self.assertRaisesRegex(ValueError,'export_state'):
            declare_service(copy.deepcopy(spec),Missing)
        class WrongSignature(Partitioned):
            def import_state(self,state): pass
        with self.assertRaisesRegex(ValueError,'signature'):
            declare_service(copy.deepcopy(spec),WrongSignature)
        class Async(Partitioned):
            async def export_state(self,context): return {}
        class Generator(Partitioned):
            def export_state(self,context): yield {}
        for cls in (Async,Generator):
            with self.assertRaisesRegex(ValueError,'synchronous'):
                declare_service(copy.deepcopy(spec),cls)
        shared=copy.deepcopy(spec)
        shared['scheduling']['state_model']='mergeable'
        with self.assertRaisesRegex(ValueError,'export_delta'):
            declare_service(shared,Partitioned)
        bad=copy.deepcopy(spec)
        bad['execution']['side_effects']=['device_command']
        with self.assertRaisesRegex(ValueError,'side_effects'):
            declare_service(bad,Partitioned)


if __name__ == '__main__':
    unittest.main()
