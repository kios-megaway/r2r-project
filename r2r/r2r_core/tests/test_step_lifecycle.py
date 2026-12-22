"""Management safety: owner-thread hooks, revisions, restart and exclusive devices."""
import copy
import os
from pathlib import Path
import subprocess
import sys
import threading
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, os.environ.get('R2R_TEST_PYTHON_PACKAGE', str(ROOT / 'python_runtime')))
from r2r import R2RPrimitiveBase
from r2r.lifecycle import StepLifecycle, configuration
from r2r.services import ResidentService


class Primitive(R2RPrimitiveBase):
    __r2r_spec__ = dict(config_schema=dict(type='object', additionalProperties=False,
        properties=dict(device_name=dict(type='string', default='usb:001'),
                        rate=dict(type='integer', enum=[16000, 48000], default=16000))))
    def __init__(self):
        super().__init__()
        self.params = dict(channel='task_services')
        self._session_id, self._step_id = 'session', 'microphone'
        self.subscriptions, self.messages, self.calls = {}, [], []
        self.fail_setup, self.fail_cleanup = False, False
        self.hook_threads = []
        self.config = {}
    def subscribe(self, topic, callback):
        self.subscriptions[topic] = callback
        return True
    def unsubscribe(self, topic):
        self.subscriptions.pop(topic, None)
    def publish(self, topic, message):
        self.messages.append((topic, copy.deepcopy(message)))
        return True
    def configure(self, config):
        self.calls.append(('configure', config['rate']))
        self.hook_threads.append(threading.get_ident())
    def setup(self):
        self.calls.append(('setup', self.config['rate']))
        self.hook_threads.append(threading.get_ident())
        if self.fail_setup:
            raise RuntimeError('open failed')
    def teardown(self):
        self.calls.append(('teardown', self.config['rate']))
        self.hook_threads.append(threading.get_ident())
        if self.fail_cleanup:
            raise RuntimeError('driver still running')


class LifecycleTests(unittest.TestCase):
    def setUp(self):
        self.p = Primitive()
        self.lifecycle = StepLifecycle(self.p, resident=True).start()
        self.lifecycle.initialize()
        self.service = ResidentService(self.p, cancelled=lambda:False)
        self.service.state = 'READY'
    def tearDown(self):
        self.p.fail_cleanup = False
        self.lifecycle.release()
        self.lifecycle.close()
    def command(self, command='get', request_id='q', **changes):
        msg=dict(schema_version='r2r.step.command.v1', session_id='session', step_id='microphone',
                 request_id=request_id, command=command, instance_id=self.lifecycle.instance_id,
                 expected_revision=self.lifecycle.desired_revision, expected_generation=self.lifecycle.generation)
        msg.update(changes)
        self.lifecycle.receive(msg)
        return {k:v for k,v in self.p.messages[-1][1].items() if k != 'reply_id'} if self.p.messages else None
    def test_configuration_only_stages_then_restart_runs_hooks_on_owner(self):
        calls=copy.deepcopy(self.p.calls)
        reply=[]
        thread=threading.Thread(target=lambda:reply.append(self.command('configure', config=dict(rate=48000))))
        thread.start();thread.join()
        self.assertTrue(reply[0]['accepted'])
        self.assertEqual(self.p.calls,calls)
        self.assertEqual(self.p.config['rate'],16000)
        state=self.command()['state']
        self.assertEqual((state['desired_revision'],state['applied_revision']),(2,1))
        self.assertTrue(state['restart_required'])
        self.assertTrue(self.command('restart', 'restart')['accepted'])
        self.assertEqual(self.p.calls,calls)
        self.assertTrue(self.lifecycle.maintain(self.service))
        self.assertEqual(self.p.calls[-3:],[('teardown',16000),('configure',48000),('setup',48000)])
        self.assertEqual(set(self.p.hook_threads),{threading.get_ident()})
        self.assertEqual(self.command()['state']['generation'],2)
        self.assertEqual(self.command()['state']['operation']['status'],'SUCCEEDED')
        self.assertFalse(self.command()['state']['restart_required'])
    def test_binding_resource_preserves_other_configuration_and_revision_guards(self):
        reference = 'resource://' + 'a' * 64
        reply = self.command('bind_resource', 'bind', field='device_name', reference=reference)
        self.assertTrue(reply['accepted'])
        state = reply['state']
        self.assertEqual(state['config'], dict(device_name=reference, rate=16000))
        self.assertEqual(state['applied_config']['device_name'], 'usb:001')
        self.assertEqual(state['resource_bindings'], dict(device_name=reference))
        self.assertEqual(self.command('bind_resource', 'stale', field='device_name', reference=reference,
                                     expected_revision=1)['code'], 'REVISION_CONFLICT')
        self.assertEqual(self.command('bind_resource', 'wrong_type', field='rate', reference=reference)['code'], 'INVALID_CONFIGURATION')
        self.assertEqual(self.command('bind_resource', 'unknown_field', field='missing', reference=reference)['code'], 'INVALID_CONFIGURATION')
        self.assertEqual(self.command('bind_resource', 'bad_reference', field='device_name', reference='../weights')['code'], 'INVALID_CONFIGURATION')
        self.assertEqual(self.p.config['device_name'], 'usb:001')

    def test_invalid_config_revision_generation_and_identity_never_touch_hardware(self):
        self.assertEqual(self.command('configure',config=dict(rate=True))['code'],'INVALID_CONFIGURATION')
        self.assertEqual(self.command('configure','unknown',config=dict(unknown=1))['code'],'INVALID_CONFIGURATION')
        self.assertEqual(self.command('configure','stale',config={},expected_revision=0)['code'],'REVISION_CONFLICT')
        self.assertEqual(self.command('restart','staleg',expected_generation=0)['code'],'GENERATION_CONFLICT')
        self.assertEqual(self.command('restart','stalei',instance_id='old')['code'],'STALE_INSTANCE')
        self.assertEqual(len(self.p.calls),2)
    def test_idempotency_and_independent_reply_topics(self):
        first=self.command('configure','change',config=dict(rate=48000),expected_revision=1,reply_id='first')
        second=self.command('configure','change',config=dict(rate=48000),expected_revision=1,reply_id='second')
        self.assertEqual(first,second)
        self.assertTrue(self.p.messages[-1][0].endswith('/reply'))
        self.assertEqual(self.p.messages[-1][1]['reply_id'],'second')
        self.assertEqual(self.lifecycle.desired_revision,2)
        self.assertEqual(self.command('configure','change',config=dict(rate=16000))['code'],'REQUEST_ID_CONFLICT')
        self.command('restart','restart',expected_generation=1)
        self.lifecycle.maintain(self.service)
        self.command('restart','restart',expected_generation=1)
        self.lifecycle.maintain(self.service)
        self.assertEqual(self.lifecycle.generation,2)
    def test_pending_restart_excludes_new_config_and_retains_queued_request(self):
        self.command('restart','restart')
        self.assertEqual(self.command('configure','change',config={})['code'],'OPERATION_PENDING')
        self.service.inbox.put({'not_yet_started':True})
        self.assertTrue(self.lifecycle.maintain(self.service))
        self.assertEqual(self.lifecycle.generation,2)
        self.assertEqual(self.service.inbox.get(),{'not_yet_started':True})
    def test_restart_waits_for_active_request_and_preserves_call_history(self):
        self.service.state='NEW'
        self.service.start();self.service.ready()
        request=dict(schema_version='r2r.operation.v1', session_id='session', service_id='microphone',
                     instance_id=self.service.epoch, request_id='capture_status', operation_id='capture_status', payload={})
        self.service.receive(request)
        active=self.service.next_request(timeout_ms=0)
        self.assertIsNotNone(active)
        self.command('restart','restart_after_call')
        self.assertTrue(self.lifecycle.maintain(self.service))
        self.assertEqual(self.lifecycle.generation,1)
        terminal=self.service.complete(active,data={'captured':True})
        self.lifecycle.maintain(self.service)
        self.assertEqual(self.lifecycle.generation,2)
        self.service.receive(request)
        self.assertIsNone(self.service.next_request(timeout_ms=0))
        self.assertIn('capture_status',self.service.history)
        self.assertEqual(self.service.history['capture_status'][1],terminal)
        self.service.close()

    def test_failed_restart_is_queryable_and_can_be_repaired(self):
        self.p.fail_setup=True
        self.command('restart','bad')
        self.assertFalse(self.lifecycle.maintain(self.service))
        self.assertEqual(self.command()['state']['state'],'FAILED')
        self.assertEqual(self.command()['state']['operation']['status'],'FAILED')
        self.p.fail_setup=False
        self.command('configure','repair',config=dict(rate=48000))
        self.command('restart','retry')
        self.assertTrue(self.lifecycle.maintain(self.service))
        self.assertEqual(self.command()['state']['state'],'READY')
    def test_cleanup_failure_keeps_exclusivity_and_blocks_reopen(self):
        self.p.fail_cleanup=True
        self.command('restart','bad')
        self.assertFalse(self.lifecycle.maintain(self.service))
        self.assertEqual(self.command('restart','retry')['code'],'CLEANUP_FAILED')
        self.assertFalse(self.command()['state']['capabilities']['restart'])
        self.assertEqual([c[0] for c in self.p.calls].count('setup'),1)
        replacement=StepLifecycle(self.p,resident=True)
        with self.assertRaises(RuntimeError):replacement.initialize()
        self.assertEqual([c[0] for c in self.p.calls].count('setup'),1)
    def test_queries_do_not_call_application_and_copy_health(self):
        self.p.report_status(healthy=False, details={'device':'disconnected'})
        before=list(self.p.calls)
        state=self.command()['state'];state['config']['rate']=1
        self.assertEqual(self.lifecycle.desired['rate'],16000)
        self.assertFalse(state['health']['healthy'])
        self.assertEqual(self.p.calls,before)
    def test_finite_mode_uses_same_config_without_leaking_it_into_request(self):
        from r2r.invocation import run_handler
        class Finite(Primitive):
            __r2r_spec__=dict(Primitive.__r2r_spec__,request_schema=dict(type='object',additionalProperties=False,
                properties=dict(text=dict(type='string',default='hello'))))
            def serve(self,payload,context):
                self.payload=payload
                return {'rate':self.config['rate']}
        primitive=Finite();primitive.params=dict(config=dict(rate=48000),text='request')
        with patch('r2r.is_cancelled',return_value=False):result=run_handler(primitive,finite=True)
        self.assertTrue(result['success'])
        self.assertEqual(primitive.payload,dict(text='request'))
        self.assertEqual(primitive.calls,[('configure',48000),('setup',48000),('teardown',48000)])
        self.assertEqual(primitive._step_lifecycle.state,'COMPLETED')

    def test_configuration_bounds_and_management_history_never_evict_identities(self):
        self.lifecycle.spec=dict(config_schema=dict(type='object',properties=dict(text=dict(type='string'))))
        self.assertEqual(self.command('configure','large',config=dict(text='x'*20000))['code'],'INVALID_CONFIGURATION')
        for i in range(255):
            self.command('configure','change_'+str(i),config=dict(text=str(i)))
        before=self.lifecycle.desired_revision
        self.assertEqual(self.command('configure','overflow',config=dict(text='last'))['code'],'HISTORY_FULL')
        self.assertEqual(self.lifecycle.desired_revision,before)
        self.assertTrue(self.command('get','still_queryable')['accepted'])

    def test_finite_action_cannot_be_replayed(self):
        self.lifecycle.resident=False
        self.assertEqual(self.command('restart','again')['code'],'FINITE_STEP_REPLAY_FORBIDDEN')
        self.assertEqual(self.command('configure','change',config={})['code'],'FINITE_STEP_RUNNING')
    def test_wrong_session_and_bad_reply_path_are_ignored(self):
        count=len(self.p.messages)
        self.command(session_id='other')
        self.assertEqual(count,len(self.p.messages))
        self.command(reply_id='outside/path')
        self.assertEqual(count,len(self.p.messages))
    def test_exclusive_lease_survives_repeated_owners_and_never_unlinks(self):
        from r2r.device_lease import DeviceLease
        import uuid
        device='test/'+uuid.uuid4().hex
        first=DeviceLease(device)
        try:
            with self.assertRaises(RuntimeError):DeviceLease(device)
            code='from r2r.device_lease import DeviceLease; DeviceLease('+repr(device)+')'
            env=dict(os.environ,PYTHONPATH=sys.path[0])
            child=subprocess.run([sys.executable,'-c',code],env=env,capture_output=True)
            self.assertNotEqual(child.returncode,0)
        finally:first.close()
        second=DeviceLease(device)
        second.close()


if __name__ == '__main__':unittest.main()
