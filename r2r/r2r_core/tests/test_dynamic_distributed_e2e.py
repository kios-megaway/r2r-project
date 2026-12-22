"""Real peers execute remote leaves inside a local composed service."""
from contextlib import ExitStack
from pathlib import Path
import tempfile
import os
import copy
import json
import subprocess
import unittest
import uuid

from test_distributed_results_e2e import Node, ASR, INTENT, BUILD, port, wait
from r2r import CapabilityClient
from r2r.harness import export_catalog, export_trace, evaluate_trace, primitive_capability


BRAIN = 'R2R.Test.Brain'
BRAIN_SOURCE = """import r2r
from r2r import arbitration
@r2r.primitive(name='R2R.Test.Brain',version='1.0.0',author='tests',spec=dict(summary='test arbiter',args=[],inputs=[],outputs=[],waits=[],emits=[]))
class UserPrimitive(r2r.Arbitrator):
    def arbitrate(self,event,context):
        if event['source']=='__lifecycle':return arbitration.wait()
        return arbitration.intent('work')
"""


class DynamicDistributedE2E(unittest.TestCase):
    def test_composite_remote_results_and_repeated_calls(self):
        with tempfile.TemporaryDirectory(prefix='r2r-dynamic-') as tmp, ExitStack() as stack:
            group, secret = uuid.uuid4().hex, uuid.uuid4().hex
            listen = port()
            a = Node(stack, Path(tmp), 'coordinator', group, secret, [INTENT], listen)
            b = Node(stack, Path(tmp), 'executor', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}')
            for me, peer in ((a, b), (b, a)):
                wait(lambda: any(n['uuid'] == peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            service = dict(request_schema=dict(type='object', properties=dict(text=dict(type='string')), required=['text']),
                steps=[dict(step_id='remote', action=ASR, target=b.uid, params={'text': '${request.text}'}),
                       dict(step_id='local', action=INTENT, target=a.uid, depends_on='remote', params={'text': '${steps.remote.result.text}'})],
                result={'text': '${steps.local.result.text}', 'executor': '${steps.remote.result.executor}'})
            plan = dict(id='distributed_composite', graph_version=2, services={'work': service}, steps=[
                dict(step_id='first', service='work', request={'text': 'coffee'}),
                dict(step_id='second', service='work', depends_on='first', request={'text': '${steps.first.result.text}'})])
            try:
                sid = a.run(plan)
            except Exception:
                print((a.root / "daemon.log").read_text()[-10000:])
                raise
            report = a.report(sid)
            self.assertEqual(report['summary']['status'], 'COMPLETED', report)
            results = {e['step_id']: e['result'] for e in report['events'] if e['status']=='COMPLETED'}
            for step in ('first', 'second'):
                self.assertEqual(results[step], {'text': 'coffee', 'executor': b.uid})
            self.assertEqual(b.executions().count(ASR), 2)
            self.assertEqual(a.executions().count(INTENT), 2)
            remote = [e for e in report['events'] if e['status']=='COMPLETED' and e.get('action','').split('@')[0]==ASR]
            self.assertEqual(len(remote), 2, remote)
            self.assertTrue(all(e['node_uid']==b.uid for e in remote))
            catalog = export_catalog(CapabilityClient(socket_path=a.api.socket_path), node_uid=b.uid)
            installed = next(item for item in catalog['items'] if item['id']==ASR)
            spec = b.api.call('describe_primitive', {'primitive_id': ASR})
            self.assertEqual(installed['contract_sha256'], primitive_capability(spec)['contract_sha256'])
            self.assertEqual(installed['availability']['status'], 'UNKNOWN')
            trace = export_trace(a.sessions, sid, include_data=True)
            self.assertTrue(trace['complete'], trace)
            self.assertTrue(evaluate_trace(trace, required_actions=[ASR, INTENT])['passed'])
            self.assertTrue(all(e['execution_binding']['trace_id']==sid for e in trace['events']))
            metadata = export_trace(a.sessions, sid)
            self.assertTrue(all('result' not in e for e in metadata['events']))
            self.assertTrue(all('checkpoint' not in e['execution_binding'] for e in metadata['events']))
            for command, params, expected in [('capabilities', {}, 'r2r.capability.catalog.v1'),
                                               ('trace', {'session_id':sid}, 'r2r.harness.trace.v1')]:
                result=subprocess.run([str(BUILD/'bin/r2r_cli'), '--socket', a.api.socket_path,
                    'harness', command, json.dumps(params)],capture_output=True,text=True,timeout=10)
                self.assertEqual(result.returncode,0,result.stdout+result.stderr)
                self.assertIn(expected,result.stdout)
            # The same snapshot may be paged while the live journal continues to grow.
            first = a.sessions.trace(sid, limit=1)
            self.assertEqual(len(first['page']['events']), 1)
            next_page = a.sessions.trace(sid, after=first['page']['next_cursor'], through=first['page']['through'])
            self.assertEqual(next_page['page']['through'], first['page']['through'])



    def test_remote_resident_owner_reuses_one_instance(self):
        with tempfile.TemporaryDirectory(prefix='r2r-remote-service-') as tmp, ExitStack() as stack:
            group, secret = uuid.uuid4().hex, uuid.uuid4().hex
            listen = port()
            a = Node(stack, Path(tmp), 'coordinator', group, secret, [INTENT], listen)
            b = Node(stack, Path(tmp), 'executor', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}')
            for me, peer in ((a, b), (b, a)):
                wait(lambda: any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            plan = dict(id='remote_owner', graph_version=2, services={'remote': {'primitive': ASR, 'target': b.uid},
                'work': {'steps': [{'step_id': 'ask', 'service': 'remote', 'request': {'text': '${request.text}'}}],
                         'result': {'text': '${steps.ask.result.text}', 'executor': '${steps.ask.result.executor}'}}},
                steps=[{'step_id': 'one', 'service': 'work', 'request': {'text': 'water'}},
                       {'step_id': 'two', 'service': 'work', 'depends_on': 'one', 'request': {'text': 'coffee'}}])
            sid = a.run(plan)
            report = a.report(sid)
            self.assertEqual(report['summary']['status'], 'COMPLETED', report)
            results = {e['step_id']: e['result'] for e in report['events'] if e['status']=='COMPLETED'}
            self.assertEqual(results['one']['text'], 'water')
            self.assertEqual(results['two']['executor'], b.uid)
            self.assertEqual(b.executions(), [ASR, ASR])

    def test_remote_arbiter_activity(self):
        with tempfile.TemporaryDirectory(prefix='r2r-remote-arbitration-') as tmp, ExitStack() as stack:
            group, secret = uuid.uuid4().hex, uuid.uuid4().hex
            listen = port()
            a = Node(stack, Path(tmp), 'coordinator', group, secret, [INTENT, BRAIN], listen, primitive_sources={BRAIN: BRAIN_SOURCE})
            b = Node(stack, Path(tmp), 'executor', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}')
            for me, peer in ((a, b), (b, a)):
                wait(lambda: any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            plan = dict(id='remote_activity', graph_version=2,
                arbitrators={'brain': {'primitive': BRAIN}},
                data_sources={'dialogue': {'type':'r2r_msgs/msg/Prompt','external':'input','target':'arbitrators.brain'}},
                steps=[{'step_id':'work','arbiter':'brain','steps':[
                    {'step_id':'remote','action':ASR,'target':b.uid,'params':{'text':'coffee'}},
                    {'step_id':'local','action':INTENT,'target':a.uid,'depends_on':'remote','params':{'text':'${steps.remote.result.text}'}}]}])
            sid=a.run(plan)
            admission=a.api.call('session_io', {'session_id':sid,'action':'write','port':'dialogue',
                'message':{'type':'r2r_msgs/msg/Prompt','message_id':'input_1',
                           'data':{'text':'work','images':[],'image_urls':[]}}})
            self.assertTrue(admission['accepted'])
            try:wait(lambda:len(b.executions())==1)
            except Exception:
                print('REPORT',a.sessions.get(sid,include_events=True))
                print('COORDINATOR',(a.root/'daemon.log').read_text()[-20000:])
                print('EXECUTOR',(b.root/'daemon.log').read_text()[-5000:])
                raise
            try:
                wait(lambda:any(e['status']=='COMPLETED' and e.get('action','').split('@')[0]==ASR for e in a.sessions.get(sid,include_events=True)['events']))
            except Exception:
                print('COORDINATOR', (a.root/'daemon.log').read_text()[-18000:])
                print('EXECUTOR', (b.root/'daemon.log').read_text()[-18000:])
                raise
            wait(lambda:len(a.executions())==1)
            events=a.sessions.get(sid,include_events=True)['events']
            remote=next(e for e in events if e['status']=='COMPLETED' and e.get('action','').split('@')[0]==ASR)
            binding=remote['execution_binding']
            self.assertTrue(binding['event_id'])
            self.assertTrue(binding['decision_id'])
            self.assertEqual(len(binding['contract_sha256']),64)
            a.sessions.cancel(sid)

    def test_remote_failure_and_oversize_do_not_start_dependents(self):
        with tempfile.TemporaryDirectory(prefix='r2r-dynamic-fail-') as tmp, ExitStack() as stack:
            group, secret, listen = uuid.uuid4().hex, uuid.uuid4().hex, port()
            a = Node(stack, Path(tmp), 'coordinator', group, secret, [INTENT], listen)
            b = Node(stack, Path(tmp), 'executor', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}')
            for me, peer in ((a,b),(b,a)):
                wait(lambda:any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            for label, params in [('failure', {'fail':True}), ('oversize', {'size':70000})]:
                with self.subTest(label=label):
                    plan = dict(id=label, graph_version=2, services={'work': {'result':{'text':'${steps.remote.result.text}'}, 'steps':[
                        {'step_id':'remote','action':ASR,'target':b.uid,'params':params},
                        {'step_id':'local','action':INTENT,'target':a.uid,'depends_on':'remote'}]}},
                        steps=[{'step_id':'invoke','service':'work','request':{}}])
                    sid = a.run(plan)
                    report = a.report(sid)
                    self.assertEqual(report['summary']['status'], 'FAILED', report)
                    self.assertEqual(a.executions(), [])
                    self.assertFalse(any(e['status']=='COMPLETED' and e.get('action','').split('@')[0]==ASR for e in report['events']))

    def test_cancel_closes_remote_composition_and_confirms_stop(self):
        with tempfile.TemporaryDirectory(prefix='r2r-dynamic-cancel-') as tmp, ExitStack() as stack:
            group, secret, listen = uuid.uuid4().hex, uuid.uuid4().hex, port()
            a = Node(stack, Path(tmp), 'coordinator', group, secret, [INTENT], listen)
            b = Node(stack, Path(tmp), 'executor', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}', cancel_timeout_ms=500)
            for me, peer in ((a,b),(b,a)):
                wait(lambda:any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            plan = dict(id='cancel_dynamic', graph_version=2, services={'work': {'result':{'text':'${steps.remote.result.text}'}, 'steps':[
                {'step_id':'remote','action':ASR,'target':b.uid,'params':{'delay':30}},
                {'step_id':'local','action':INTENT,'target':a.uid,'depends_on':'remote'}]}},
                steps=[{'step_id':'invoke','service':'work','request':{}}])
            sid = a.run(plan)
            wait(lambda:b.executions()==[ASR])
            a.sessions.cancel(sid)
            wait(lambda:a.sessions.get(sid)['summary']['stop_confirmation']!='PENDING', timeout=12)
            report = a.report(sid)
            self.assertEqual(report['summary']['status'], 'CANCELLED', report)
            self.assertEqual(report['summary']['stop_confirmation'], 'CONFIRMED', report)
            self.assertEqual(a.executions(), [])

    def test_dynamic_timeout_and_participant_loss(self):
        for scenario in ('timeout', 'executor_lost', 'coordinator_lost'):
            with self.subTest(scenario=scenario), tempfile.TemporaryDirectory(prefix='r2r-dynamic-boundary-') as tmp, ExitStack() as stack:
                group,secret,listen=uuid.uuid4().hex,uuid.uuid4().hex,port()
                a=Node(stack,Path(tmp),'coordinator',group,secret,[INTENT],listen)
                b=Node(stack,Path(tmp),'executor',group,secret,[ASR],port(),f'tcp/127.0.0.1:{listen}',cancel_timeout_ms=500)
                for me,peer in ((a,b),(b,a)):
                    wait(lambda:any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
                service={'steps':[{'step_id':'remote','action':ASR,'target':b.uid,'params':{'delay':30}},
                                  {'step_id':'local','action':INTENT,'target':a.uid,'depends_on':'remote'}],
                         'result':{'text':'${steps.remote.result.text}'}}
                if scenario=='timeout':service['timeout_ms']=800
                sid=a.run(dict(id='boundary',graph_version=2,services={'work':service},
                    steps=[{'step_id':'invoke','service':'work','request':{}}]))
                wait(lambda:b.executions()==[ASR])
                if scenario=='executor_lost':b.stop(kill=True)
                if scenario=='coordinator_lost':a.stop(kill=True)
                report=(b if scenario=='coordinator_lost' else a).report(sid)
                self.assertNotEqual(report['summary']['status'],'COMPLETED',report)
                self.assertEqual(b.executions(),[ASR])
                self.assertEqual(a.executions(),[])

    @unittest.skipUnless(os.environ.get('R2R_TEST_DROP_RECEIPT'), 'requires Linux fault fixture')
    def test_cancel_before_remote_dynamic_launch_does_not_execute(self):
        with tempfile.TemporaryDirectory(prefix='r2r-dynamic-prelaunch-') as tmp, ExitStack() as stack:
            group,secret,listen=uuid.uuid4().hex,uuid.uuid4().hex,port()
            release=Path(tmp)/'release'
            a=Node(stack,Path(tmp),'coordinator',group,secret,[INTENT],listen)
            b=Node(stack,Path(tmp),'executor',group,secret,[ASR],port(),f'tcp/127.0.0.1:{listen}',
                preload=os.environ['R2R_TEST_DROP_RECEIPT'],launch_release=release,cancel_timeout_ms=500)
            for me,peer in ((a,b),(b,a)):
                wait(lambda:any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            sid=a.run(dict(id='cancel_before_launch',graph_version=2,services={'work':{
                'steps':[{'step_id':'remote','action':ASR,'target':b.uid}],
                'result':{'text':'${steps.remote.result.text}'}}},
                steps=[{'step_id':'invoke','service':'work','request':{}}]))
            wait(lambda:'[fault fixture] launch paused' in (b.root/'daemon.log').read_text())
            a.sessions.cancel(sid)
            wait(lambda:a.sessions.get(sid)['summary'].get('stop_confirmation')=='CONFIRMED',timeout=5)
            release.touch()
            wait(lambda:'[fault fixture] delayed launch rejected' in (b.root/'daemon.log').read_text())
            self.assertEqual(a.report(sid)['summary']['status'],'CANCELLED')
            self.assertEqual(b.executions(),[])

    @unittest.skipUnless(os.environ.get('R2R_TEST_DROP_RECEIPT'), 'requires Linux fault fixture')
    def test_lost_terminal_ack_does_not_repeat_remote_action(self):
        with tempfile.TemporaryDirectory(prefix='r2r-dynamic-ack-') as tmp, ExitStack() as stack:
            group, secret, listen = uuid.uuid4().hex, uuid.uuid4().hex, port()
            a = Node(stack, Path(tmp), 'coordinator', group, secret, [INTENT], listen, preload=os.environ['R2R_TEST_DROP_RECEIPT'])
            b = Node(stack, Path(tmp), 'executor', group, secret, [ASR], port(), f'tcp/127.0.0.1:{listen}')
            for me, peer in ((a,b),(b,a)):
                wait(lambda:any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            plan = dict(id='ack_dynamic', graph_version=2, services={'work': {'result':{'text':'${steps.remote.result.text}'}, 'steps':[
                {'step_id':'remote','action':ASR,'target':b.uid}]}}, steps=[{'step_id':'invoke','service':'work','request':{}}])
            sid = a.run(plan)
            report = a.report(sid)
            self.assertEqual(report['summary']['status'], 'COMPLETED', report)
            self.assertEqual(b.executions(), [ASR])
            self.assertEqual(sum(e['status']=='COMPLETED' and e.get('action','').split('@')[0]==ASR for e in report['events']), 1)
            self.assertIn('[fault fixture] dropped final commit reply', (a.root/'daemon.log').read_text())


if __name__ == '__main__':
    unittest.main()
