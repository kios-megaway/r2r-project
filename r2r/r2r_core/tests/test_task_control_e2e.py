"""Real daemon -> original Python pool -> resident service -> task signals."""
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import uuid

ROOT=Path(__file__).resolve().parents[2]
BUILD=Path(os.environ.get('R2R_TEST_BUILD',ROOT/'build'))
EXAMPLE=ROOT/'examples/shared_vlm_task'


from test_ports import port


def wait(fn, timeout=20):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        value=fn()
        if value:return value
        time.sleep(.02)
    raise TimeoutError('task did not reach expected state')


class TaskControlE2E(unittest.TestCase):
    def test_shared_model_requests_signal_gate_and_fanout(self):
        with tempfile.TemporaryDirectory(prefix='r2r-task-control-') as tmp:
            root=Path(tmp);primitives=root/'primitives';primitives.mkdir()
            (primitives/'R2R_Example_SharedVLM.py').write_text((EXAMPLE/'primitives/R2R_Example_SharedVLM.py').read_text())
            (primitives/'R2R_Test_Conditional.py').write_text('''import r2r
from r2r import R2RPrimitiveBase
@r2r.primitive(name="R2R.Test.Conditional",version="1.0.0",author="R2R",cost=0.01,spec={"summary":"test","args":[],"inputs":[],"outputs":[],"waits":[],"emits":[{"name":"chosen"},{"name":"other"}]})
class UserPrimitive(R2RPrimitiveBase):
    def execute(self):
        self.emit_signal("chosen", {"safe":True})
        return self.create_result(True).add_data("echo", self.params.get("echo", "hello"))
''')
            (primitives/'R2R_Example_VisitorState.py').write_text((EXAMPLE/'primitives/R2R_Example_VisitorState.py').read_text())
            (primitives/'R2R_Example_InterruptibleAction.py').write_text((EXAMPLE/'primitives/R2R_Example_InterruptibleAction.py').read_text())
            manifest={'uuid':'task_control_'+uuid.uuid4().hex,'morphology':{'type':'Generic'},'capabilities':[
                {'id':name,'implementations':[{'name':'python','driver':'python','profiles':[
                    {'name':'default','quality':1.,'costs':{'latency':.01,'energy':0,'compute':.01}}]}]}
                for name in ['R2R.Example.SharedVLM','R2R.Test.Conditional','R2R.Example.VisitorState','R2R.Example.InterruptibleAction']]}
            (root/'manifest.json').write_text(json.dumps(manifest))
            config={'security': {'local_auth': False}, 'node':{'manifest_path':'manifest.json','log_level':'info'},
                'network':{'interface_ip':'127.0.0.1','zenoh':{'mode':'peer','connect':[],'listen_port':port()},'visualization':{'port':port()}},
                'tasks':{'config_path':'tasks.json','journal_dir':str(root/'sessions')},
                'extensions':{'python_primitive_dir':str(primitives),'worker_pool_size':2,'worker_pool_min':2,'worker_pool_max':2},
                'collaboration':{'bidding_window_ms':50,'silent_threshold':0,'safety':{'min_battery_soc':0}},
                'time_sync':{'enabled':False},'daemon':{'socket_path':str(root/'daemon.sock')}}
            (root/'node.json').write_text(json.dumps(config));(root/'tasks.json').write_text('{"tasks":[]}')
            env=dict(os.environ,R2R_STATE_FILE=str(root/'state.json'),XDG_STATE_HOME=str(root/'state'),XDG_CONFIG_HOME=str(root/'config'),R2R_WEBSOCKET_HOST='127.0.0.1')
            for key in ['R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN']:env.pop(key,None)
            env['PYTHONHOME']=os.environ.get('R2R_TEST_PYTHON_HOME','/usr')
            log=open(root/'daemon.log','w')
            proc=subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(root/'node.json')],cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT)
            def call(command,params=None):
                body=json.dumps({'command':command,'params':params or {}}).encode()
                with socket.socket(socket.AF_UNIX) as s:
                    s.settimeout(15);s.connect(str(root/'daemon.sock'));s.sendall(struct.pack('!I',len(body))+body)
                    def read(n):
                        data=b''
                        while len(data)<n:
                            chunk=s.recv(n-len(data))
                            if not chunk:raise EOFError(command)
                            data+=chunk
                        return data
                    result=json.loads(read(struct.unpack('!I',read(4))[0]))
                    self.assertTrue(result['success'],result)
                    return result.get('data',{})
            def launch(plan):
                before={s['session_id'] for s in call('list_sessions',{'limit':100}).get('sessions',[])}
                call('inject_plan',{'plan':plan})
                return wait(lambda:next((s['session_id'] for s in call('list_sessions',{'limit':100}).get('sessions',[]) if s['session_id'] not in before),None))
            try:
                wait(lambda:(root/'daemon.sock').exists())
                import yaml
                plan=yaml.safe_load((EXAMPLE/'tasks.yaml').read_text())['tasks'][0]
                plan['services']['vlm']['params']['report']=str(root/'model.jsonl')
                validation=call('validate_plan',{'plan':plan});self.assertTrue(validation['valid'],validation)
                sid=launch(plan)
                def terminal():
                    report=call('session_report',{'session_id':sid})
                    return report if report['summary']['status'] in ['COMPLETED','FAILED','CANCELLED'] else None
                report=wait(terminal)
                self.assertEqual(report['summary']['status'],'COMPLETED',report)
                role_plan={'graph_version':2,'roles':[{'id':'node','requirements':{'type':'Generic'}}],
                    'steps':[{'step_id':'first','role':'node','action':'R2R.Test.Conditional'},
                             {'step_id':'second','role':'node','action':'R2R.Test.Conditional',
                              'params':{'echo':'${steps.first.result.echo}'}},
                             {'step_id':'third','role':'node','action':'R2R.Test.Conditional',
                              'params':{'echo':{'from':'steps.second.result.echo'}}}]}
                role_sid=launch(role_plan)
                role_report=wait(lambda: (lambda r: r if r['summary']['status'] in ['COMPLETED','FAILED'] else None)(
                    call('session_report',{'session_id':role_sid})))
                self.assertEqual(role_report['summary']['status'],'COMPLETED',role_report)
                role_results={e['step_id']:e['result'] for e in role_report['events'] if e['status']=='COMPLETED'}
                self.assertEqual(role_results['third_node']['echo'],'hello')
                records=[json.loads(line) for line in (root/'model.jsonl').read_text().splitlines()]
                self.assertEqual(len(records),2)
                self.assertEqual(len({r['pid'] for r in records}),1)
                self.assertEqual(len({r['load_id'] for r in records}),1)
                self.assertEqual([r['call_index'] for r in records],[1,2])
                self.assertEqual(len({r['request_id'] for r in records}),2)
                self.assertNotEqual(records[0]['prompt'],records[1]['prompt'])
                # New top-level service declaration, same primitive contract,
                # and an entire assembled observation passed by one reference.
                service_log=root/'declared-service.jsonl'
                declared={'input':{'observation':{'sample_id':'s-1','frames':{
                    'front':'stream://front/s-1','left':'stream://left/s-1','right':'stream://right/s-1'},
                    'joints':'blob://joints/s-1'}},
                    'services':{'vla':{'primitive':'R2R.Example.SharedVLM',
                                       'params':{'report':str(service_log)}}},
                    'steps':[{'step_id':'infer','service':'vla','request':{
                        'prompt':'plan grasp','observation':{'$ref':'input.observation'}}}]}
                sid=launch(declared);service_report=wait(terminal)
                self.assertEqual(service_report['summary']['status'],'COMPLETED',service_report)
                result=next(e['result'] for e in service_report['events'] if e['step_id']=='infer' and e['status']=='COMPLETED')
                self.assertEqual(result['observation']['sample_id'],'s-1')
                self.assertEqual(result['prompt'],'plan grasp')
                self.assertEqual(result['verdict'],'uncertain')
                self.assertEqual(len(service_log.read_text().splitlines()),1)
                # Closed contracts catch unused/typo fields before invoking the owner.
                unknown=json.loads(json.dumps(declared))
                unknown['steps'][0]['request']['observation_value']=True
                validation=call('validate_plan',{'plan':unknown})
                self.assertFalse(validation['valid'],validation)
                self.assertTrue(any(issue['code']=='request-contract'
                                    for issue in validation['issues']),validation)
                self.assertEqual(len(service_log.read_text().splitlines()),1)
                # A whole request binding must resolve to the declared business object.
                declared['input']['request']={'sample_id':'s-1','prompt':'plan grasp',
                                              'observation':declared['input']['observation']}
                declared['steps'][0]['request']={'$ref':'input.request'}
                sid=launch(declared);service_report=wait(terminal)
                self.assertEqual(service_report['summary']['status'],'COMPLETED',service_report)
                result=next(e['result'] for e in service_report['events'] if e['step_id']=='infer' and e['status']=='COMPLETED')
                self.assertEqual(result['sample_id'],'s-1')
                # Explicit conditional output fans out; successful completion must
                # not emit the unused 'other' port. Missing != false under NOT.
                gate=lambda sid,signal,neg=False:{'step_id':sid,'action':'R2R.Control.SignalGate','params':{
                    'sources':{'s':{'signal':signal,'field':'safe'}},'rule':{'not':'s'} if neg else 's','timeout_ms':150}}
                branch={'steps':[{'step_id':'choose','action':'R2R.Test.Conditional','emits':{'chosen':'picked','other':'unused'}},
                    gate('one','picked'),gate('two','choose.chosen'),gate('not_other','unused',True)]}
                sid=launch(branch);report=wait(terminal)
                self.assertEqual(report['summary']['status'],'COMPLETED',report)
                results={e['step_id']:e.get('result') for e in report['events'] if e['status']=='COMPLETED'}
                self.assertEqual(results['one']['verdict'],'passed')
                self.assertEqual(results['two']['verdict'],'passed')
                self.assertEqual(results['not_other']['verdict'],'unknown')
                # Unselected control branches are skipped, and a nested OR join
                # waits only for the selected branch to complete.
                selected=gate('select','choose.chosen');selected['params']['complete_on']='settled'
                node=lambda name,after:dict(gate(name,'choose.chosen'),waits={'start':after})
                branching={'steps':[{'step_id':'choose','action':'R2R.Test.Conditional'},selected,
                    node('yes','select.passed'),node('no','select.rejected'),
                    node('no_child','no'),node('join',{'or':['yes','no_child']})]}
                sid=launch(branching);report=wait(terminal)
                self.assertEqual(report['summary']['status'],'COMPLETED',report)
                skipped={e['step_id'] for e in report['events'] if e['status']=='SKIPPED'}
                self.assertEqual(skipped,{'no','no_child'})
                self.assertTrue(any(e['step_id']=='join' and e['status']=='COMPLETED' for e in report['events']))

                # Two rounds use one model owner. Clarification carries the
                # prior result, arbitrary business branches settle, and the next
                # round starts only after selected work from this one completes.
                plan=yaml.safe_load((EXAMPLE/'dynamic_tasks.yaml').read_text())['tasks'][0]
                plan['steps'][0]['params']['report']=str(root/'rounds.jsonl')
                tour=plan['steps'][1]['steps'][-1]
                tour['waits']['start']={'and':[tour['waits']['start'],{'not':'choose.coffee'}]}
                validation=call('validate_plan',{'plan':plan})
                self.assertTrue(validation['valid'],validation)
                sid=launch(plan);report=wait(terminal)
                self.assertEqual(report['summary']['status'],'COMPLETED',report)
                rounds=[json.loads(line) for line in (root/'rounds.jsonl').read_text().splitlines()]
                self.assertEqual(len(rounds),10)
                self.assertEqual(len({r['load_id'] for r in rounds}),1)
                self.assertEqual(len({r['pid'] for r in rounds}),1)
                self.assertEqual([r['call_index'] for r in rounds],list(range(rounds[0]['call_index'],rounds[0]['call_index']+10)))
                self.assertEqual([r['activation']['round'] for r in rounds],[1]*5+[2]*5)
                self.assertEqual([r['visitor_id'] for r in rounds],[1]*5+[2]*5)
                self.assertEqual([r['previous'] for r in rounds if r['activation']['step_id']=='clarify'],['no_match']*2)
                skipped={e['step_id'] for e in report['events'] if e['status']=='SKIPPED'}
                self.assertEqual(skipped,{'reception__1__serve_coffee','reception__1__no_drink',
                                         'reception__2__serve_coffee','reception__2__no_drink'})
                activations=[e['execution_binding']['activation'] for e in report['events']
                             if e['status']=='COMPLETED' and e['step_id'].endswith('__ask')]
                self.assertEqual([a['round'] for a in activations],[1,2])
                self.assertEqual(len({r['request_id'] for r in rounds}),10)
                # Live observations can emit both opposing events over time;
                # they are not mutually exclusive one-shot choices. Each phase
                # waits for its observer to stop before starting the next round.
                plan=yaml.safe_load((EXAMPLE/'observed_tasks.yaml').read_text())['tasks'][0]
                plan['steps'][0]['params']['report']=str(root/'observed.jsonl')
                plan['steps'][1]['observe'].append({'step_id':'received_state',
                    'sources':{'sample':{'signal':'camera.state'}},'rule':'sample','mode':'event',
                    'timeout_ms':3000})
                plan['steps'].append({'step_id':'never_false','action':'R2R.Control.Barrier',
                    'waits':{'start':'reception__1__received_state.no_match'},'params':{}})
                validation=call('validate_plan',{'plan':plan})
                self.assertTrue(validation['valid'],validation)
                sid=launch(plan);report=wait(terminal)
                self.assertEqual(report['summary']['status'],'COMPLETED',report)
                states=[e for e in report['events'] if e['status']=='OBSERVATION']
                for round_no in [1,2]:
                    watch=f'reception__{round_no}__departure'
                    observations=[e for e in states if e['step_id']==watch]
                    self.assertEqual([e['result']['verdict'] for e in observations if e['result']['verdict']!='uncertain'],['no_match','match'])
                    verdicts=[e['result']['verdict'] for e in observations]
                    self.assertTrue(all(a!=b for a,b in zip(verdicts,verdicts[1:])))
                    self.assertTrue(all(e['result']['activation']['round']==round_no for e in observations))
                    stopped=[e for e in report['events'] if e['step_id']==watch and e['status']=='COMPLETED']
                    self.assertEqual(len(stopped),1)
                    self.assertEqual(stopped[0]['result']['status'],'STOPPED')
                events=report['events']
                stop_first=next(i for i,e in enumerate(events) if e['step_id']=='reception__1__departure' and e['status']=='COMPLETED')
                start_second=next(i for i,e in enumerate(events) if e['step_id']=='reception__2__enter' and e['status']=='RUNNING')
                self.assertLess(stop_first,start_second)
                self.assertTrue(any(e['step_id']=='never_false' and e['status']=='SKIPPED' for e in events))
                observed=[json.loads(line) for line in (root/'observed.jsonl').read_text().splitlines()]
                self.assertEqual(len(observed),4)
                self.assertEqual(len({r['load_id'] for r in observed}),1)
                self.assertEqual([r['visitor_id'] for r in observed],[1,1,2,2])
                # A missing observation times out as unknown. Closing the watch
                # skips work waiting for an event that can no longer arrive, so
                # the phase can exit without reporting that event as true.
                plan={'steps':[{'step_id':'phase','observe':[{'step_id':'watch',
                    'sources':{'missing':{'signal':'source.other'}},'rule':'missing','timeout_ms':120}],
                    'steps':[{'step_id':'source','action':'R2R.Test.Conditional'},
                             {'step_id':'must_skip','action':'R2R.Test.Conditional',
                              'waits':{'start':'watch.match'}}]}]}
                sid=launch(plan);report=wait(terminal)
                self.assertEqual(report['summary']['status'],'COMPLETED',report)
                self.assertTrue(any(e['step_id']=='phase__1__must_skip' and e['status']=='SKIPPED'
                                    for e in report['events']))
                watch_result=next(e['result'] for e in report['events']
                    if e['step_id']=='phase__1__watch' and e['status']=='COMPLETED')
                self.assertEqual(watch_result['status'],'TIMEOUT')
                self.assertTrue(all(e['result']['verdict']=='uncertain' for e in report['events']
                                    if e['status']=='OBSERVATION'))
                # Real Worker action cancellation: the next phase starts only
                # after the controller receipt and terminal publication.
                for confirm in [True, False]:
                    plan=yaml.safe_load((EXAMPLE/'interrupted_tasks.yaml').read_text())['tasks'][0]
                    if confirm:plan['steps'][0]['repeat']=2
                    action_log=root/('stop-confirmed.jsonl' if confirm else 'stop-unknown.jsonl')
                    plan['steps'][0]['steps'][1]['params'].update(report=str(action_log), confirm_stop=confirm)
                    plan['steps'].append({'step_id':'needs_cancelled_result','action':'R2R.Example.InterruptibleAction',
                                          'depends_on':'reception__1__move','params':{'duration_ms':10}})
                    next_log=root/('after-confirmed.jsonl' if confirm else 'after-unknown.jsonl')
                    plan['steps'][1]['params']['report']=str(next_log)
                    validation=call('validate_plan',{'plan':plan});self.assertTrue(validation['valid'],validation)
                    sid=launch(plan);report=wait(terminal)
                    records=[json.loads(line) for line in action_log.read_text().splitlines()]
                    self.assertEqual([r['event'] for r in records],
                                     ['started','cancel_requested','stopped' if confirm else 'unconfirmed'] * (2 if confirm else 1))
                    events=report['events']
                    self.assertTrue(any(e['step_id']=='reception__1__move' and e['status']=='CANCELLED' for e in events),report)
                    self.assertTrue(any(e['step_id']=='reception__1__serve' and e['status']=='SKIPPED' for e in events),report)
                    self.assertFalse(any(e['step_id']=='reception__1__serve' and e['status']=='RUNNING' for e in events),report)
                    if confirm:
                        self.assertEqual(report['summary']['status'],'COMPLETED',report)
                        self.assertTrue(any(e['step_id']=='needs_cancelled_result' and e['status']=='SKIPPED' for e in events),report)
                        after=[json.loads(line) for line in next_log.read_text().splitlines()]
                        self.assertGreater(after[0]['time'],records[-1]['time'])
                        for offset in [0,3]:
                            self.assertGreaterEqual(records[offset+2]['time']-records[offset+1]['time'],.18)
                        self.assertGreater(records[3]['time'],records[2]['time'])
                        self.assertNotEqual(records[0]['activation']['activation_id'],records[3]['activation']['activation_id'])
                        self.assertTrue(any(e['step_id']=='finish_completed' and e['status']=='SKIPPED' for e in events),report)
                    else:
                        self.assertEqual(report['summary']['status'],'FAILED',report)
                        self.assertFalse(next_log.exists())
                        self.assertTrue(any(e.get('result',{}).get('outcome')=='UNKNOWN'
                                            for e in events if isinstance(e.get('result'),dict)),report)
                # A service request is cancelled without stopping its model
                # owner; a following call reuses the same loaded model.
                service_log=root/'service-interrupt.jsonl'
                plan={'steps':[
                    {'step_id':'vlm','action':'R2R.Example.SharedVLM','params':{'report':str(service_log)}},
                    {'step_id':'phase','interrupt':{'when':'departure.match','timeout_ms':1000},
                     'observe':[{'step_id':'departure','sources':{'visitor':{'signal':'vlm.state','field':'present'}},
                                 'rule':{'not':'visitor'},'timeout_ms':6000}],
                     'steps':[{'step_id':'request','service':'vlm','request':{'prompt':'long action',
                               'delay_ms':5000,'depart_after_ms':100,'confirm_stop':True}}]},
                    {'step_id':'next','service':'vlm','waits':{'start':'phase.interrupted'},
                     'request':{'prompt':'reuse loaded model'}}]}
                sid=launch(plan);report=wait(terminal)
                self.assertEqual(report['summary']['status'],'COMPLETED',report)
                records=[json.loads(line) for line in service_log.read_text().splitlines()]
                self.assertEqual(len(records),2)
                self.assertEqual(records[0]['load_id'],records[1]['load_id'])
                self.assertIn('stop_receipt',records[0])
                self.assertEqual(records[0]['stop_receipt']['activation_id'],sid+'/phase__1__request')
                # Missing values are rejected before invoking the owner; a
                # fallback applies only to a missing field, preserving nulls.
                invalid={'input':{},'steps':[{'step_id':'vlm','action':'R2R.Example.SharedVLM',
                    'params':{'report':str(root/'must-not-run.jsonl')}},
                    {'step_id':'bad','service':'vlm','request':{'prompt':{'$ref':'input.missing'}}}]}
                sid=launch(invalid);report=wait(terminal)
                self.assertEqual(report['summary']['status'],'FAILED',report)
                self.assertFalse((root/'must-not-run.jsonl').exists())

            except BaseException:
                log.flush();print((root/'daemon.log').read_text()[-25000:],file=sys.stderr);raise
            finally:
                try:call('shutdown');proc.wait(timeout=10)
                except Exception:proc.kill();proc.wait()
                log.close()

if __name__=='__main__':unittest.main()
