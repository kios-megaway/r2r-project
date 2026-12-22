"""Offline goal contracts and explicit simulation guards. No socket/robot required."""
import copy
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'r2r_core/python_runtime'))
sys.path.insert(1,str(ROOT/'primitives/python'))
from fc_goal import GoalError,GoalInbox,canonical,validate_snapshot,read_goal,digest
from fc_simulation import Simulation

TARGETS={'water':{'navigation_target':'shelf_water','arm':'right','pack_target':'onboard_box','placement':'left'}}
def message(**overrides):
    return dict(type='submit_goal',session_id='session_1',request_id='r1',instruction='pick water',target='water',**TARGETS['water'],**overrides)

class GoalTests(unittest.TestCase):
    def test_accept_freeze_retransmit_identity(self):
        inbox=GoalInbox('session_1',TARGETS)
        receipt=inbox.submit(message())
        before=canonical(inbox.snapshot)
        self.assertEqual(inbox.submit(message()),receipt)
        self.assertEqual(canonical(inbox.snapshot),before)
        self.assertEqual(validate_snapshot(before,'session_1')['goal_sha256'],receipt['goal_sha256'])

    def test_busy_conflict_and_wrong_session(self):
        inbox=GoalInbox('session_1',TARGETS);inbox.submit(message())
        for field,value,error in [('request_id','r2','busy'),('instruction','different','conflict'),('session_id','old','wrong_session')]:
            m=message();m[field]=value
            with self.assertRaisesRegex(GoalError,error):inbox.submit(m)

    def test_missing_and_untrusted_fields(self):
        for change in [('drop','target'),('add','api_key'),('add','action'),('add','milestone')]:
            m=message()
            if change[0]=='drop':m.pop(change[1])
            else:m[change[1]]='untrusted'
            with self.assertRaises(GoalError):GoalInbox('session_1',TARGETS).submit(m)
        m=message();m['placement']='other'
        with self.assertRaisesRegex(GoalError,'unsupported_target'):GoalInbox('session_1',TARGETS).submit(m)

    def test_goal_hash_and_session_rejected(self):
        inbox=GoalInbox('session_1',TARGETS);inbox.submit(message())
        g=copy.deepcopy(inbox.snapshot);g['target']='box'
        with self.assertRaisesRegex(GoalError,'hash'):validate_snapshot(canonical(g),'session_1')
        with self.assertRaisesRegex(GoalError,'session'):validate_snapshot(canonical(inbox.snapshot),'other')
        g=copy.deepcopy(inbox.snapshot);g['revision']=True
        with self.assertRaises(GoalError):validate_snapshot(canonical(g),'session_1')

    def test_duplicate_nonfinite_and_oversize_json(self):
        from fc_goal import strict_json
        for raw in ['{"a":1,"a":2}','{"a":NaN}','x'*17000,b'\xff']:
            with self.assertRaises(GoalError):strict_json(raw)

    def test_late_consumer_and_changed_goal(self):
        inbox=GoalInbox('session_1',TARGETS);inbox.submit(message())
        raw=canonical(inbox.snapshot).encode()
        primitive=SimpleNamespace(_session_id='session_1',get_input_stream=lambda _:SimpleNamespace(read=lambda **_:raw))
        self.assertEqual(read_goal(primitive,50,lambda:False)['request_id'],'r1')
        primitive._fc_goal_hash='different'
        with self.assertRaisesRegex(GoalError,'changed'):read_goal(primitive,50,lambda:False)

    def test_wait_timeout_and_cancel(self):
        primitive=SimpleNamespace(_session_id='session_1',get_input_stream=lambda _:SimpleNamespace(read=lambda **_:None))
        with self.assertRaises(TimeoutError):read_goal(primitive,1,lambda:False)
        with self.assertRaises(InterruptedError):read_goal(primitive,50,lambda:True)

class SimulationTests(unittest.TestCase):
    def test_explicit_simulation_only_and_state_transitions(self):
        with tempfile.TemporaryDirectory() as td:
            path=Path(td)/'robot.json'
            settings={'mode':'simulation','evidence_dir':td,'action_duration_ms':0,'waypoints':['shelf_water','handoff']}
            path.write_text(json.dumps(settings))
            with patch.dict(os.environ,{'FC_ROBOT_CONFIG':str(path)}):
                sim=Simulation('session_1')
                inbox=GoalInbox('session_1',TARGETS);inbox.submit(message());g=inbox.snapshot
                sim.act('control',{'pose':'transport'},g,lambda:False,'ready')
                sim.act('navigate',{},g,lambda:False,'nav')
                sim.act('grasp',{},g,lambda:False,'grasp')
                with self.assertRaises(ValueError):sim.act('control',{'pose':'transport'},None,lambda:False,'unsafe')
                sim.act('pack',{},g,lambda:False,'pack')
                self.assertEqual(len(sim.state()['packed']),1)
                with self.assertRaises(ValueError):sim.act('pack',{},g,lambda:False,'duplicate')
                self.assertEqual(Simulation('session_2').state()['packed'],[])
                with self.assertRaises(BlockingIOError):
                    with sim.lock('controller',True):sim.act('control',{'pose':'transport'},None,lambda:False,'conflict')
                settings['mode']='real';path.write_text(json.dumps(settings))
                with self.assertRaisesRegex(ValueError,'real robot adapter'):Simulation('session_1')

    def test_goal_is_not_overwritten_by_another_consumer(self):
        with tempfile.TemporaryDirectory() as td:
            path=Path(td)/'robot.json';path.write_text(json.dumps({'mode':'simulation','evidence_dir':td,'action_duration_ms':0}))
            with patch.dict(os.environ,{'FC_ROBOT_CONFIG':str(path)}):
                sim=Simulation('session_1'); inbox=GoalInbox('session_1',TARGETS);inbox.submit(message())
                sim.act('control',{'pose':'transport'},inbox.snapshot,lambda:False,'ready')
                other=copy.deepcopy(inbox.snapshot);other['goal_sha256']='other'
                with self.assertRaisesRegex(ValueError,'goal changed'):sim.act('control',{'pose':'transport'},other,lambda:False,'next')


class GoalMilestoneTests(unittest.TestCase):
    def test_gate_reads_context_and_sends_same_goal_to_model(self):
        from R2R_VLM_Milestone import R2R_VLM_Milestone
        from fc_simulation import frame
        from unittest.mock import patch
        import r2r
        with tempfile.TemporaryDirectory() as td:
            robot=Path(td)/'robot.json'
            robot.write_text(json.dumps({'mode':'simulation','evidence_dir':td,'action_duration_ms':0,'waypoints':['shelf_water']}))
            inbox=GoalInbox('session_1',TARGETS);inbox.submit(message())
            config={'context_inputs':{'goal':'task_goal'},'criteria':[{'id':'held','description':'held'}]}
            primitive=R2R_VLM_Milestone();primitive._session_id='session_1'
            primitive.params={'logical_step_id':'grasp','milestone':config}
            with patch.dict(os.environ,{'FC_ROBOT_CONFIG':str(robot)}):
                sim=Simulation('session_1')
                sim.act('control',{'pose':'transport'},inbox.snapshot,lambda:False,'ready')
                sim.act('navigate',{},inbox.snapshot,lambda:False,'nav')
                sim.act('grasp',{},inbox.snapshot,lambda:False,'action')
                def stream(port):
                    return SimpleNamespace(read=lambda **_:canonical(inbox.snapshot).encode() if port=='goal' else frame(sim,'head','epoch',1)[0])
                primitive.get_input_stream=stream
                profile={'artifact_dir':td,'model':'test','base_url':'http://localhost:1/v1','_api_key':'','_profile_name':'default'}
                reply={'choices':[{'finish_reason':'tool_calls','message':{'tool_calls':[{'type':'function','function':{'name':'report_milestone','arguments':json.dumps({'criteria':[{'id':'held','verdict':'PASS','confidence':1,'reason':'test','evidence_refs':['image']}]})}}]}}]}
                with patch('R2R_VLM_Milestone.load_profile',return_value=profile),patch('R2R_VLM_Milestone.call_model',return_value=reply) as model,patch.object(r2r,'is_cancelled',return_value=False):
                    primitive.execute()
                    facts=json.loads(model.call_args[0][2]['messages'][1]['content'][0]['text'])
                    self.assertEqual(facts['goal'],inbox.snapshot)
                ev=json.loads(next(Path(td).glob('eval_*/evaluation.json')).read_text())
                self.assertEqual(ev['goal_sha256'],inbox.snapshot['goal_sha256'])
                self.assertTrue(ev['released'])

    def test_invalid_goal_context_never_calls_model(self):
        from R2R_VLM_Milestone import R2R_VLM_Milestone
        import r2r
        with tempfile.TemporaryDirectory() as td:
            primitive=R2R_VLM_Milestone();primitive._session_id='session_1'
            primitive.params={'logical_step_id':'grasp','milestone':{'context_inputs':{'goal':'task_goal'},'criteria':[{'id':'held','description':'held'}]}}
            inbox=GoalInbox('other_session',TARGETS)
            m=message();m['session_id']='other_session';inbox.submit(m)
            primitive.get_input_stream=lambda _:SimpleNamespace(read=lambda **_:canonical(inbox.snapshot).encode())
            profile={'artifact_dir':td,'model':'test','base_url':'http://localhost:1/v1','_api_key':'','_profile_name':'default'}
            with patch('R2R_VLM_Milestone.load_profile',return_value=profile),patch('R2R_VLM_Milestone.call_model') as model,patch.object(r2r,'is_cancelled',return_value=False):
                primitive.execute();model.assert_not_called()
            ev=json.loads(next(Path(td).glob('eval_*/evaluation.json')).read_text())
            self.assertFalse(ev['released']);self.assertEqual(ev['error_code'],'GOAL_CONTEXT_FAILED')



class BatchGoalTests(unittest.TestCase):
    def request(self):
        fields=message()
        for key in ('type','session_id','request_id'):fields.pop(key)
        return dict(type='submit_batch',session_id='session_1',request_id='batch1',items=[dict(fields,quantity=2),fields])

    def test_quantity_expansion_freeze_and_replay(self):
        inbox=GoalInbox('session_1',TARGETS,kind='batch')
        receipt=inbox.submit(self.request())
        self.assertEqual(len(inbox.snapshot['items']),3)
        self.assertEqual(inbox.snapshot['schema_version'],'fc.goal_batch.v1')
        self.assertEqual(inbox.submit(self.request()),receipt)
        other=self.request();other['items'][0]['quantity']=1
        with self.assertRaisesRegex(GoalError,'conflict'):inbox.submit(other)
        other['request_id']='new'
        with self.assertRaisesRegex(GoalError,'busy'):inbox.submit(other)

    def test_limits_wrong_type_and_reserved_fields(self):
        for quantity in (0,-1,True,17,'2'):
            m=self.request();m['items'][0]['quantity']=quantity
            with self.assertRaises(GoalError):GoalInbox('session_1',TARGETS,'batch').submit(m)
        m=self.request();m['items']=[]
        with self.assertRaises(GoalError):GoalInbox('session_1',TARGETS,'batch').submit(m)
        with self.assertRaises(GoalError):GoalInbox('session_1',TARGETS,'batch').submit(message())
        with self.assertRaises(GoalError):GoalInbox('session_1',TARGETS).submit(self.request())

    def test_bound_item_is_distinct_and_does_not_read_latest_batch_stream(self):
        inbox=GoalInbox('session_1',TARGETS);inbox.submit(message())
        item=dict(inbox.snapshot,schema_version='fc.item_goal.v1',batch_id='batch1',group_id='collect',item_index=0)
        item.pop('goal_sha256');item['goal_sha256']=digest(item)
        primitive=SimpleNamespace(params={'__foreach_goal':item},_session_id='session_1',get_input_stream=lambda _:self.fail('item must use immutable binding'))
        self.assertEqual(read_goal(primitive,10,lambda:False),item)



class ForeachToolTests(unittest.TestCase):
    def test_foreach_body_stays_finite_with_general_task_variants(self):
        from tool_schema import build_tools
        tools=build_tools([{"id":"R2R.FC.Goal.WebSocket","spec_declared":True}])
        item=tools[1]['function']['parameters']['properties']['steps']['items']
        self.assertEqual(item['required'],['step_id'])
        self.assertEqual(item['oneOf'], [{'required': [kind]} for kind in ('action', 'service', 'steps', 'foreach')])
        body=item['properties']['foreach']['properties']['steps']['items']
        self.assertNotIn('foreach',body['properties'])
        self.assertEqual(body['required'],['step_id','action'])

if __name__=='__main__':unittest.main()
