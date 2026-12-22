import asyncio
import copy
import json
import os
from pathlib import Path
import socket
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
sys.path.insert(0,str(Path(__file__).resolve().parents[2]/'r2r_core/python_runtime'))
from r2r.operations import OperationPipeline, OperationEndpoint
from r2r.task_service import GoalIngress, GoalSocket, audit_root
from daemon_client import TaskHandle, GoalSubmissionUnknown, GoalRejected, TaskStartUnknown, DaemonClient, DaemonError


class IngressTests(unittest.TestCase):
    def setUp(self):
        self.commands=[];self.events=[]
        self.pipeline=OperationPipeline('session',['act'],lambda s,c:self.commands.append(c) or True,self.events.append)
        self.ingress=GoalIngress(self.pipeline,'session')
        self.pipeline.handle(dict(schema_version='r2r.operation.v1',session_id='session',service_id='act',instance_id='epoch',status='READY'))

    def submit(self,rid='request',payload=None):
        return self.ingress.handle({'command':'submit','session_id':'session','request_id':rid,'payload':payload})

    def finish(self,status='OPERATION_COMPLETED'):
        command=self.commands[-1]
        self.pipeline.handle(dict({k:v for k,v in command.items() if k!='payload'},status=status,data={}))

    def test_goal_is_business_payload_only_and_same_id_deduplicates(self):
        payload={'any_business_format':[1,{'sku':'item'}]}
        self.assertTrue(self.submit(payload=payload)['accepted'])
        self.assertEqual(self.commands[-1]['payload'],payload)
        self.assertTrue(self.submit(payload=payload)['accepted'])
        self.assertEqual(len(self.commands),1)
        self.finish()
        result=self.ingress.handle({'command':'status','session_id':'session','request_id':'request'})
        self.assertEqual(result['status'],'COMPLETED')
        self.assertTrue(self.submit(payload=payload)['accepted'])
        self.assertEqual(len(self.commands),1)
        self.assertFalse(self.submit(payload={'changed':True})['accepted'])

    def test_busy_and_failure_do_not_queue_or_restart(self):
        self.submit();self.assertFalse(self.submit('another')['accepted'])
        self.finish('OPERATION_FAILED')
        state=self.ingress.handle({'command':'status','session_id':'session'})
        self.assertEqual(state['state'],'RECOVERY_REQUIRED')
        self.assertFalse(self.submit('another')['accepted'])
        self.assertEqual(len(self.commands),1)

    def test_not_ready_wrong_session_id_size_and_unknown_command(self):
        for request in ({'command':'cancel','session_id':'session'}, {'command':'status','session_id':'other'},
                        {'command':'submit','session_id':'session','request_id':'../bad','payload':{}},
                        {'command':'submit','session_id':'session','request_id':'r','payload':{},'extra':True}):
            self.assertFalse(self.ingress.handle(request)['accepted'])
        self.assertFalse(self.submit('big','x'*32769)['accepted'])
        self.assertFalse(self.commands)
        self.pipeline.ready.clear()
        self.assertFalse(self.submit('waiting')['accepted'])

    def test_unknown_result_not_invented_and_audit_failure_is_ambiguous(self):
        result=self.ingress.handle({'command':'status','session_id':'session','request_id':'absent'})
        self.assertEqual(result['status'],'NOT_FOUND')
        def fail(e):raise ValueError('audit quota')
        self.pipeline.record=fail
        with self.assertRaises(RuntimeError):self.submit()
        self.assertFalse(self.commands)

    def test_channel_is_injected_not_owned_by_application(self):
        primitive=SimpleNamespace(_session_id='session',_step_id='act',params={'channel':'task_goal'})
        endpoint=OperationEndpoint(primitive,cancelled=lambda:False)
        self.assertEqual(endpoint.root,'operations/session/task_goal')

    def test_auto_audit_uses_process_config_not_goal_payload(self):
        with patch.dict(os.environ,{'HOME':'/home/test','XDG_STATE_HOME':'/state'},clear=True):
            self.assertEqual(audit_root(),Path('/state/r2r/operation-audit'))
        with patch.dict(os.environ,{'HOME':'/home/test'},clear=True):
            self.assertEqual(audit_root(),Path('/home/test/.local/state/r2r/operation-audit'))
        with patch.dict(os.environ,{'R2R_OPERATION_AUDIT_DIR':'relative'},clear=True):
            with self.assertRaises(ValueError):audit_root()

    def test_local_reply_loss_does_not_undo_admission_or_repeat_action(self):
        import uuid
        endpoint=GoalSocket('test_'+uuid.uuid4().hex)
        # Transport identity is private IPC; request identity belongs to the pipeline.
        request={'command':'submit','session_id':'session','request_id':'lost','payload':{'target':'cup'}}
        try:
            connection=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)
            connection.connect(str(endpoint.path));connection.sendall(json.dumps(request).encode()+b'\n')
            connection.close()
            endpoint.poll(self.ingress.handle)
            self.assertEqual(len(self.commands),1)
            self.assertTrue(self.ingress.handle(request)['accepted'])
            self.assertEqual(len(self.commands),1)
        finally:endpoint.close()

    def test_private_socket_refuses_collision_and_cleans_only_owned_endpoint(self):
        import uuid
        sid='test_'+uuid.uuid4().hex
        endpoint=GoalSocket(sid)
        try:
            self.assertEqual(endpoint.path.stat().st_mode & 0o777,0o600)
            with self.assertRaises(OSError):GoalSocket(sid)
            self.assertTrue(endpoint.path.exists())
            connection=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)
            connection.connect(str(endpoint.path));connection.sendall(b'{"value":1}\n')
            endpoint.poll(lambda q:{'echo':q['value']})
            self.assertEqual(json.loads(connection.recv(1024)),{'echo':1})
            connection.close()
        finally:
            endpoint.close()
        self.assertFalse(endpoint.path.exists())


class GoalClientTests(unittest.IsolatedAsyncioTestCase):
    async def test_simple_submit_wait_and_preserve_payload_snapshot(self):
        calls=[]
        async def call(command,params):
            calls.append((command,copy.deepcopy(params)))
            if command=='submit_goal':return {'accepted':True}
            return {'status':'COMPLETED','request_id':params['request_id']}
        task=TaskHandle(SimpleNamespace(call=call),'session')
        payload={'target':['a']};request=task.goal(payload,'order');payload['target'].append('mutated')
        await request.submit();result=await request.wait()
        self.assertEqual(result['status'],'COMPLETED')
        self.assertEqual(calls[0][1]['payload'],{'target':['a']})
        self.assertEqual([c[0] for c in calls],['submit_goal','goal_status'])

    async def test_lost_admission_exposes_same_request_handle_no_auto_retry(self):
        calls=[]
        async def call(command,params):calls.append(params);raise TimeoutError('lost')
        task=TaskHandle(SimpleNamespace(call=call),'session')
        with self.assertRaises(GoalSubmissionUnknown) as caught:await task.submit_goal({'x':1})
        request=caught.exception.request
        with self.assertRaises(GoalSubmissionUnknown):await request.submit()
        self.assertEqual(len(calls),2)
        self.assertEqual(calls[0]['request_id'],calls[1]['request_id'])
        self.assertEqual(calls[0]['payload'],calls[1]['payload'])

    async def test_rejection_unknown_and_wait_timeout_never_cancel(self):
        calls=[]
        async def call(command,params):calls.append(command);return {'accepted':False,'code':'BUSY'}
        task=TaskHandle(SimpleNamespace(call=call),'session')
        with self.assertRaises(GoalRejected):await task.submit_goal({})
        request=task.goal({})
        with self.assertRaises(TimeoutError):await request.wait(timeout_s=0)
        self.assertEqual(calls,['submit_goal'])
        async def missing(*a):return {'status':'NOT_FOUND'}
        task.client.call=missing
        with self.assertRaises(GoalSubmissionUnknown):await request.wait()

    async def test_start_has_one_reply_session_and_ambiguous_context(self):
        client=DaemonClient('unused')
        async def call(command,params):
            self.assertEqual(command,'start_task');return {'session_id':'session'}
        client.call=call
        task=await client.start_task('named');self.assertEqual(task.session_id,'session')
        self.assertEqual(client.task('session').session_id,'session')
        async def lost(*args):raise TimeoutError('lost')
        client.call=lost
        with self.assertRaises(TaskStartUnknown) as caught:await client.start_task('named')
        self.assertTrue(caught.exception.context_id.startswith('goal_start_'))
        with self.assertRaises(ValueError):await client.start_task('name',plan={})

    async def test_no_invalid_or_oversize_payload_is_sent(self):
        task=TaskHandle(None,'session')
        for payload in ('x'*32769,float('nan')):
            with self.assertRaises(ValueError):task.goal(payload)
        with self.assertRaises(ValueError):task.goal({},'../invalid')
        with self.assertRaises(ValueError):task.goal({},'')
        with self.assertRaises(ValueError):TaskHandle(None,'../invalid')

    async def test_ready_failure_is_not_hidden_by_retry(self):
        async def call(*args):return {'state':'RECOVERY_REQUIRED','ready':False}
        task=TaskHandle(SimpleNamespace(call=call),'session')
        with self.assertRaises(GoalRejected):await task.wait_ready()
        async def forbidden(*args):raise DaemonError('unauthorized: missing token')
        task.client.call=forbidden
        with self.assertRaises(DaemonError):await task.wait_ready()


if __name__=='__main__':unittest.main()
