import copy
from pathlib import Path
import sys
import unittest
sys.path.insert(0,str(Path(__file__).resolve().parents[2]/'r2r_core/python_runtime'))
from r2r.operations import OperationPipeline,OperationService
from types import SimpleNamespace

class PipelineTests(unittest.TestCase):
    def setUp(self):
        self.commands=[];self.log=[];self.time=0
        self.pipeline=OperationPipeline('session',[{'step_id':'pick','milestone':'verify'},'pack'],
                lambda service,msg:self.commands.append(msg) or True,self.log.append,clock=lambda:self.time)
    def ready(self):
        for service in ('pick','verify','pack'):
            self.pipeline.handle({'schema_version':'r2r.operation.v1','session_id':'session',
                'service_id':service,'instance_id':service+'_epoch','status':'READY'})
    def result(self,status='OPERATION_COMPLETED',data=None):
        cmd=self.commands[-1]
        return {k:v for k,v in dict(cmd,status=status,data=data or {}).items() if k!='payload'}
    def test_started_is_not_ready_and_result_not_step_done_before_milestone(self):
        with self.assertRaises(RuntimeError):self.pipeline.submit('r',{})
        self.ready();self.pipeline.submit('r',{'target':'box'})
        started=self.result('OPERATION_STARTED');self.pipeline.handle(started)
        self.assertEqual(len(self.commands),1)
        done=self.result(data={'held':True});self.pipeline.handle(done)
        self.assertEqual(self.commands[-1]['service_id'],'verify')
        self.assertFalse(any(e['status']=='STEP_COMPLETED' for e in self.log))
        self.pipeline.handle(done);self.assertEqual(len(self.commands),2)
        self.pipeline.handle(self.result(data={'verdict':'PASS'}))
        self.assertEqual(self.commands[-1]['service_id'],'pack')
        self.pipeline.handle(self.result())
        self.assertEqual(self.pipeline.results['r'][1]['status'],'COMPLETED')
        self.pipeline.submit('r',{'target':'box'});self.assertEqual(len(self.commands),3)
    def test_readiness_expires_and_arbitrary_payload_does_not_need_fc_schema(self):
        self.ready();self.time=4
        with self.assertRaises(RuntimeError):self.pipeline.submit('r',{'custom':[1,2,3]})
        self.ready();self.pipeline.submit('r',{'custom':[1,2,3]})
        self.assertEqual(self.commands[-1]['payload'],{'custom':[1,2,3]})
        self.assertEqual(len([e for e in self.log if e['status']=='RESOURCE_READY']),3)

    def test_terminal_failure_is_observable_duplicate_is_not_reexecution_and_late_is_annotated(self):
        self.ready();self.pipeline.submit('r',{'target':'box'})
        failed=self.result('OPERATION_FAILED',{'reason':'blocked'})
        self.pipeline.handle(failed)
        self.assertTrue(any(e['status']=='OPERATION_FAILED' and e['scope']=='operation' for e in self.log))
        self.assertTrue(any(e['status']=='STEP_FAILED' for e in self.log))
        count=len(self.log);self.pipeline.handle(failed)
        self.assertGreater(len(self.log),count)
        duplicate=[e for e in self.log if e['status']=='OPERATION_FAILED' and e.get('disposition')=='duplicate']
        self.assertTrue(duplicate)
        self.assertEqual(self.pipeline.results['r'][1]['status'],'FAILED')
        late=dict(failed,operation_id='late-op')
        # An unissued late result is ignored: no false completion and no hidden side effect.
        before=len(self.log);self.pipeline.handle(late);self.assertEqual(len(self.log),before)

    def test_action_failure_skips_verifier_and_downstream(self):
        self.ready();self.pipeline.submit('r',{})
        self.pipeline.handle(self.result('OPERATION_FAILED'))
        self.assertEqual(len(self.commands),1);self.assertTrue(self.pipeline.poisoned)
    def test_verifier_fail_uncertain_or_invalid_never_releases_next(self):
        for verdict in ('FAIL','UNCERTAIN','other'):
            self.setUp();self.ready();self.pipeline.submit('r',{})
            self.pipeline.handle(self.result());self.pipeline.handle(self.result(data={'verdict':verdict}))
            self.assertEqual(len(self.commands),2)
            self.assertEqual(self.pipeline.results['r'][1]['status'],'FAILED')
    def test_wrong_request_epoch_or_session_ignored(self):
        self.ready();self.pipeline.submit('r',{})
        for key in ('operation_id','request_id','instance_id','session_id'):
            event=self.result();event[key]='other';self.pipeline.handle(event)
        self.assertEqual(len(self.commands),1)
    def test_timeout_late_success_and_new_request_blocked(self):
        self.ready();self.pipeline.submit('r',{});late=self.result()
        self.time=31;self.pipeline.tick();self.pipeline.handle(late)
        self.assertEqual(self.pipeline.results['r'][1]['status'],'UNKNOWN')
        with self.assertRaises(RuntimeError):self.pipeline.submit('new',{})
        self.assertEqual(len(self.commands),1)
    def test_cancel_late_success_ignored(self):
        self.ready();self.pipeline.submit('r',{});late=self.result()
        self.pipeline.cancel();self.pipeline.handle(late)
        self.assertEqual(self.pipeline.results['r'][1]['status'],'CANCELLED')
        self.assertEqual(len(self.commands),1)
    def test_restart_and_busy_conflict(self):
        self.ready();self.pipeline.submit('r',{})
        with self.assertRaises(RuntimeError):self.pipeline.submit('other',{})
        with self.assertRaises(RuntimeError):self.pipeline.submit('r',{'different':True})
        self.pipeline.handle({'schema_version':'r2r.operation.v1','session_id':'session','service_id':'pick',
            'instance_id':'restarted','status':'READY'})
        self.assertTrue(self.pipeline.poisoned)

class ServiceTests(unittest.TestCase):
    def test_initialization_precedes_ready_and_operations_share_resources(self):
        wire=[];calls=[];commands=[]
        p=SimpleNamespace(params={},_session_id='session',_step_id='pick')
        service=None;count=[0]
        def publish(topic,msg):
            wire.append(copy.deepcopy(msg))
            if msg['status']=='READY' and not commands:
                commands.append(True)
                for op in ('first',):service.receive({'schema_version':'r2r.operation.v1','session_id':'session',
                    'service_id':'pick','instance_id':service.epoch,'request_id':'r','operation_id':op,'payload':{}})
            return True
        p.publish=publish;p.subscribe=lambda *a:None;p.unsubscribe=lambda *a:None
        resource={}
        def init():calls.append('init');return resource
        def execute(res,req):self.assertIs(res,resource);count[0]+=1;return {'success':True}
        service=OperationService(p,'channel',init,execute,cancelled=lambda:count[0]>=1)
        service.run()
        self.assertEqual(calls,['init'])
        self.assertEqual([e['status'] for e in wire][:2],['INITIALIZING','READY'])
    def test_duplicate_operation_replays_result_without_action(self):
        wire=[];calls=[]
        p=SimpleNamespace(params={},_session_id='session',_step_id='pick',publish=lambda t,e:wire.append(e) or True)
        service=OperationService(p,'channel',lambda:None,lambda r,q:calls.append(q) or {'success':True},cancelled=lambda:False)
        p.subscribe=lambda *a:None;p.unsubscribe=lambda *a:None
        service.start();service.ready()
        req={'schema_version':'r2r.operation.v1','session_id':'session','service_id':'pick','instance_id':service.epoch,
             'operation_id':'op','request_id':'r','payload':{}}
        service.process(None,req);service.process(None,req)
        changed=dict(req,payload={'changed':True});service.process(None,changed)
        self.assertEqual(len(calls),1)
        service.close()
    def test_init_failure_never_emits_ready(self):
        wire=[]
        p=SimpleNamespace(params={},_session_id='session',_step_id='pick',publish=lambda t,e:wire.append(e) or True,
                          subscribe=lambda *a:None,unsubscribe=lambda *a:None)
        def init():raise ValueError('cannot load')
        OperationService(p,'channel',init,lambda *a:None,cancelled=lambda:False).run()
        self.assertNotIn('READY',[x['status'] for x in wire])
        self.assertIn('FAULT',[x['status'] for x in wire])

if __name__=='__main__':unittest.main()
