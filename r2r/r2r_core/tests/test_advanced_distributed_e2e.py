"""Admission, confirmed race settlement and checkpoint recovery over real peers."""
from contextlib import ExitStack
from pathlib import Path
import tempfile
import os
import unittest
import uuid

from test_distributed_results_e2e import Node, ASR, INTENT, port, wait

COOPERATIVE = '''import os, time
from pathlib import Path
import r2r
@r2r.primitive(name=NAME,version='1.0.0',author='tests',spec=dict(
    summary='cooperative execution fixture',args=[],inputs=[],outputs=[],waits=[],emits=[],
    request_schema=dict(type='object',properties=dict(delay=dict(type='number',default=0),
        hold=dict(type='boolean',default=False),wait_for=dict(type='string',default=''),
        fail=dict(type='boolean',default=False),cooperate=dict(type='boolean',default=True),
        value=dict(type='string',default='')))))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self,request,context):
        def mark(event):
            with Path(MARKER).open('a') as stream:stream.write(event+'\\n')
        mark(NAME)
        gate_deadline=time.monotonic()+15
        while request['wait_for'] and not Path(request['wait_for']).exists():
            if context.cancelled():return {'stopped':True}
            if time.monotonic()>gate_deadline:raise RuntimeError('race candidate did not start')
            time.sleep(.005)
        until=time.monotonic()+request['delay']
        while request['hold'] or time.monotonic()<until:
            if request['cooperate'] and context.cancelled():
                mark('STOPPED:'+NAME)
                return {'stopped':True}
            time.sleep(.005)
        mark('RETURNED:'+NAME)
        if request['fail']:return context.result({},success=False,message='candidate failed')
        return {'executor':os.environ['R2R_NODE_UUID'],'value':request['value']}
'''


BRAIN = 'R2R.Test.Brain'
BRAIN_SOURCE = """import r2r
from r2r import arbitration
@r2r.primitive(name='R2R.Test.Brain',version='1.0.0',author='tests',spec=dict(summary='test arbiter',args=[],inputs=[],outputs=[],waits=[],emits=[]))
class UserPrimitive(r2r.Arbitrator):
    def arbitrate(self,event,context):
        if event['source']=='__lifecycle':return arbitration.wait()
        return arbitration.intent(event['data']['text'])
"""
CHECKPOINT = """import time
from pathlib import Path
import r2r
@r2r.primitive(name=NAME,version='1.0.0',author='tests',spec=dict(summary='checkpoint fixture',args=[],inputs=[],outputs=[],waits=[],emits=[],resumption=dict(checkpoint_version='1',restartable=True)))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self,request,context):
        def mark(event):
            with Path(MARKER).open('a') as stream:stream.write(event+'\\n')
        mark('START')
        resume=request.get('resume_from') or {}
        if resume:mark('RESUME:'+str(resume['next']))
        for section in range(resume.get('next',0),4):
            until=time.monotonic()+.5
            while time.monotonic()<until:
                if context.cancelled():
                    mark('PAUSED:'+str(section))
                    return context.result({},success=False,message='paused',checkpoint={'next':section})
                time.sleep(.005)
            mark('SECTION:'+str(section))
        return {'sections':4}
"""

class AdvancedDistributedE2E(unittest.TestCase):
    def nodes(self, stack, root, *, kill_timeout=5000):
        group,secret=uuid.uuid4().hex,uuid.uuid4().hex
        listen=port()
        source=lambda ident,name:COOPERATIVE.replace('NAME',repr(ident)).replace('MARKER',repr(str(root/name/'executions')))
        a=Node(stack,root,'coordinator',group,secret,[INTENT,ASR],listen,
               primitive_sources={INTENT:source(INTENT,'coordinator'),ASR:source(ASR,'coordinator')},cancel_timeout_ms=kill_timeout)
        b=Node(stack,root,'executor',group,secret,[ASR,INTENT],port(),f'tcp/127.0.0.1:{listen}',
               primitive_sources={ASR:source(ASR,'executor'),INTENT:source(INTENT,'executor')},cancel_timeout_ms=kill_timeout)
        for me,peer in ((a,b),(b,a)):
            wait(lambda:any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
        return a,b

    def check_race(self, *, composite=False, all_fail=False, uncooperative=False, remote_wins=False, unstarted=False):
        with tempfile.TemporaryDirectory(prefix='r2r-race-') as tmp,ExitStack() as stack:
            root=Path(tmp);a,b=self.nodes(stack,root,kill_timeout=100 if uncooperative else 5000)
            steps=[dict(step_id='local',action=INTENT,target=a.uid,race=True,
                        params=dict(delay=.5 if remote_wins else .05,fail=all_fail,cooperate=not uncooperative)),
                   dict(step_id='remote',action=ASR,target=b.uid,race=True,
                        params=dict(delay=.05 if remote_wins else .5,fail=all_fail,cooperate=not uncooperative)),
                   dict(step_id='after',action=INTENT,target=a.uid,depends_on='local')]
            if unstarted:steps[1]['depends_on']='local'
            if uncooperative:
                steps[0]['params']['delay']=.15;steps[1]['params']['delay']=3
            if not all_fail:
                loser=0 if remote_wins else 1
                steps[loser]['params']['hold']=True
                if not unstarted:
                    steps[1-loser]['params']['wait_for']=str(root/('coordinator' if loser==0 else 'executor')/'executions')
            plan=dict(id='race',steps=steps)
            if composite:plan=dict(id='race',graph_version=2,services={'work':dict(steps=steps,result={})},steps=[dict(step_id='call',service='work',request={})])
            try:
                sid=a.run(plan);report=a.report(sid)
                if all_fail or uncooperative:
                    self.assertEqual(report['summary']['status'],'FAILED',report)
                    expected_error='PRIMITIVE_ERROR' if all_fail else 'TRANSPORT_ERROR'
                    self.assertEqual(report['summary']['first_error_class'],expected_error,report)
                    self.assertFalse(any(e['status']=='COMPLETED' and e['step_id'].endswith('after') for e in report['events']),report)
                else:
                    self.assertEqual(report['summary']['status'],'COMPLETED',report)
                    terminal=[e for e in report['events'] if e['status'] in ('COMPLETED','SKIPPED')]
                    loser='local' if remote_wins else 'remote';winner='remote' if remote_wins else 'local'
                    lost=next(e for e in terminal if e['step_id'].endswith(loser))
                    won=next(e for e in terminal if e['step_id'].endswith(winner))
                    self.assertEqual(lost['status'],'SKIPPED',terminal)
                    self.assertEqual(won['status'],'COMPLETED',terminal)
                    self.assertLess(lost['journal_cursor'],won['journal_cursor'])
                    self.assertEqual(sum(e['status']=='COMPLETED' and e['step_id'].endswith('after') for e in terminal),1,terminal)
                    for node in (a,b):self.assertLessEqual(node.executions().count(ASR),1)
                    if unstarted:self.assertNotIn(ASR,b.executions())
            except Exception:
                for log in root.glob('*/daemon.log'):print(log,log.read_text()[-18000:])
                raise

    def test_local_winner_stops_remote_before_downstream(self):self.check_race()
    def test_remote_winner_stops_local_before_downstream(self):self.check_race(remote_wins=True)
    def test_composite_race(self):self.check_race(composite=True)
    def test_unstarted_remote_loser_never_executes(self):self.check_race(unstarted=True)
    def test_all_candidates_fail(self):self.check_race(all_fail=True)
    def test_killed_loser_blocks_downstream(self):self.check_race(uncooperative=True)


    def check_reauction(self, *, lose_revoke=False):
        preload=os.environ.get('R2R_TEST_DROP_RECEIPT') if lose_revoke else None
        if lose_revoke and not preload:self.skipTest('fault interposer not supplied')
        with tempfile.TemporaryDirectory(prefix='r2r-transfer-') as tmp,ExitStack() as stack:
            root=Path(tmp);group,secret=uuid.uuid4().hex,uuid.uuid4().hex;listen=port()
            source=COOPERATIVE.replace('NAME',repr(INTENT)).replace('MARKER',repr(str(root/'coordinator'/'executions')))
            a=Node(stack,root,'coordinator',group,secret,[INTENT],listen,primitive_sources={INTENT:source})
            b=Node(stack,root,'old',group,secret,[ASR],port(),f'tcp/127.0.0.1:{listen}',profile_quality=.1,
                   preload=preload,admission_fault='revoke_ack' if lose_revoke else None)
            wait(lambda:any(n['uuid']==b.uid and n['ready'] for n in a.api.call('list_nodes')['nodes']))
            try:
                sid=a.run(dict(id='transfer',steps=[dict(step_id='gate',action=INTENT,target=a.uid,params={'delay':8}),
                    dict(step_id='work',action=ASR,re_auction=True,depends_on='gate',params={'text':'transferred'}),
                    dict(step_id='after',action=INTENT,target=a.uid,depends_on='work',params={'value':'${steps.work.result.text}'})]))
                wait(lambda:INTENT in a.executions())
                c=Node(stack,root,'replacement',group,secret,[ASR],port(),f'tcp/127.0.0.1:{listen}')
                wait(lambda:any(n['uuid']==c.uid and n['ready'] for n in a.api.call('list_nodes')['nodes']))
                report=a.report(sid)
                self.assertEqual(b.executions(),[],report)
                if lose_revoke:
                    self.assertEqual(report['summary']['status'],'FAILED',report)
                    self.assertEqual(c.executions(),[],report)
                    self.assertFalse(any(e['status']=='COMPLETED' and e['step_id']=='after' for e in report['events']),report)
                    self.assertIn('dropped revoke reply',(b.root/'daemon.log').read_text())
                else:
                    self.assertEqual(report['summary']['status'],'COMPLETED',report)
                    self.assertEqual(c.executions(),[ASR],report)
                    after=next(e for e in report['events'] if e['status']=='COMPLETED' and e['step_id']=='after')
                    self.assertEqual(after['result']['value'],'transferred',report)
                    changed=next(e for e in report['events'] if e['status']=='ASSIGNMENT_CHANGED')
                    self.assertEqual(changed['result']['old_node'],b.uid)
                    self.assertEqual(changed['result']['new_node'],c.uid)
                    self.assertTrue(changed['result']['previous_not_started'])
            except Exception:
                for log in root.glob('*/daemon.log'):print(log,log.read_text()[-18000:])
                raise

    def test_reauction_revokes_old_admission(self):self.check_reauction()
    def test_lost_revoke_ack_forbids_replacement(self):self.check_reauction(lose_revoke=True)

    def check_checkpoint(self, *, restart=False):
        with tempfile.TemporaryDirectory(prefix='r2r-checkpoint-') as tmp,ExitStack() as stack:
            root=Path(tmp);group,secret=uuid.uuid4().hex,uuid.uuid4().hex;listen=port()
            activity=CHECKPOINT.replace('NAME',repr(ASR))
            local_activity=activity.replace('MARKER',repr(str(root/'coordinator'/'checkpoint')))
            remote_activity=activity.replace('MARKER',repr(str(root/'executor'/'executions')))
            a=Node(stack,root,'coordinator',group,secret,[INTENT],listen,primitive_sources={ASR:local_activity,BRAIN:BRAIN_SOURCE,INTENT:COOPERATIVE.replace('NAME',repr(INTENT)).replace('MARKER',repr(str(root/'coordinator'/'executions')))})
            b=Node(stack,root,'executor',group,secret,[ASR],port(),f'tcp/127.0.0.1:{listen}',primitive_sources={ASR:remote_activity})
            wait(lambda:any(n['uuid']==b.uid and n['ready'] for n in a.api.call('list_nodes')['nodes']))
            plan=dict(id='checkpoint',graph_version=2,arbitrators={'brain':{'primitive':BRAIN}},
                data_sources={'dialogue':{'type':'r2r_msgs/msg/Prompt','external':'input','target':'arbitrators.brain'}},steps=[
                    dict(step_id='intro',arbiter='brain',resume={'mode':'checkpoint'},steps=[
                        dict(step_id='speak',action=ASR,target=b.uid,params={'resume_from':'${context.resume}'})]),
                    dict(step_id='insert',arbiter='brain',transition={'mode':'insert','after_success':'resume','after_failure':'hold'},steps=[
                        dict(step_id='pause',action=INTENT,target=a.uid,params={'delay':4 if restart else .2})])])
            def send(sid,text):
                return a.api.call('session_io',dict(session_id=sid,action='write',port='dialogue',message={
                    'type':'r2r_msgs/msg/Prompt','message_id':uuid.uuid4().hex,'data':{'text':text,'images':[],'image_urls':[]}}))
            def events(sid):return a.sessions.get(sid,include_events=True)['events']
            try:
                sid=a.run(plan);send(sid,'intro')
                wait(lambda:'SECTION:0' in b.executions())
                send(sid,'insert');wait(lambda:any(x.startswith('PAUSED:') for x in b.executions()))
                if restart:
                    wait(lambda:any(e['status']=='ACTIVITY_PAUSED' for e in events(sid)))
                    wait(lambda:INTENT in a.executions())
                    b.stop(kill=True)
                    # Same manifest/node identity and files, new daemon incarnation.
                    import subprocess
                    old=b.proc
                    b.proc=subprocess.Popen(old.args,cwd=b.root,env=b.env,stdout=b.log,stderr=subprocess.STDOUT,start_new_session=True)
                    wait(lambda:b.api.call('status')['ready'])
                    wait(lambda:any(e['status'] in ('ARBITRATION_FAILED','FAILED','ACTIVITY_FAILED','ACTIVITY_UNKNOWN') for e in events(sid)),timeout=15)
                    self.assertFalse(any(x.startswith('RESUME:') for x in b.executions()))
                else:
                    wait(lambda:any(e['status']=='ACTIVITY_COMPLETED' and e.get('result',{}).get('activity',{}).get('intent')=='intro' for e in events(sid)),timeout=15)
                    self.assertEqual([x for x in b.executions() if x.startswith('SECTION:')],['SECTION:0','SECTION:1','SECTION:2','SECTION:3'])
                    self.assertEqual(sum(x.startswith('RESUME:') for x in b.executions()),1)
                    returned=next(e for e in events(sid) if e.get('execution_binding',{}).get('checkpoint'))
                    contract=returned['execution_binding']['execution_contract']
                    self.assertEqual(contract['node_uid'],b.uid)
                    self.assertEqual(len(contract['contract_sha256']),64)
                    self.assertTrue(contract['executor_incarnation'])
                if not restart:a.sessions.cancel(sid)
                else:self.assertEqual(a.report(sid)['summary']['status'],'FAILED')
            except Exception:
                print('EVENTS',events(sid) if 'sid' in locals() else [])
                for log in root.glob('*/daemon.log'):print(log,log.read_text()[-18000:])
                raise

    def test_remote_checkpoint_resume(self):self.check_checkpoint()
    def test_restarted_executor_cannot_resume_checkpoint(self):self.check_checkpoint(restart=True)

if __name__=='__main__':unittest.main()
