"""Explicit command flow regression: VLA predicts; controller alone mutates world."""
import copy
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'r2r_core/python_runtime'))
sys.path.insert(1,str(ROOT/'primitives/python'))
from fc_simulation import Simulation, now_ms
from fc_goal import GoalInbox
from fc_joint_stream import CommandExecutor,check_command,digest,JOINT_NAMES

class JointCommandTests(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory();self.addCleanup(self.tmp.cleanup)
        path=Path(self.tmp.name)/'robot.json'
        path.write_text(json.dumps({'mode':'simulation','evidence_dir':self.tmp.name,'action_duration_ms':0,'waypoints':['shelf']}))
        env=patch.dict(os.environ,{'FC_ROBOT_CONFIG':str(path)});env.start();self.addCleanup(env.stop)
        self.sim=Simulation('s1')
        cfg={'navigation_target':'shelf','arm':'right','pack_target':'onboard_box','placement':'left'}
        inbox=GoalInbox('s1',{'water':cfg})
        inbox.submit(dict(type='submit_goal',session_id='s1',request_id='r1',instruction='pick water',target='water',**cfg))
        self.goal=inbox.snapshot
        self.sim.act('control',{'pose':'transport'},self.goal,lambda:False,'ready')
        self.sim.act('navigate',{},self.goal,lambda:False,'navigate')
        self.executor=CommandExecutor(self.sim,'controller','epoch')

    def command(self,kind='grasp'):
        at=now_ms()
        c={'schema_version':'fc.joint_command.v1','session_id':'s1','robot_id':'robot_01',
           'controller_id':'controller','controller_instance':'epoch','producer_step':'vla_'+kind,
           'command_id':'cmd_'+kind,'created_at_unix_ms':at,'expires_at_unix_ms':at+10000,
           'kind':kind,'goal':self.goal,'joint_names':JOINT_NAMES,
           'trajectory':[{'time_from_start_ms':200,'positions':[.2 if kind=='grasp' else .03]*14,
                          'gripper':'hold' if kind=='grasp' else 'release'}]}
        c['command_sha256']=digest(c);return c

    def test_controller_executes_predicted_positions_and_replays_without_motion(self):
        c=self.command();before=self.sim.state()
        self.assertIsNone(before['held'])
        result=self.executor.accept(c,'grasp_commands',lambda:False)
        self.assertEqual(result['status'],'COMPLETED')
        self.assertEqual(self.sim.state()['positions'],c['trajectory'][-1]['positions'])
        revision=self.sim.state()['revision']
        replay=self.executor.accept(c,'grasp_commands',lambda:False)
        self.assertTrue(replay['replay']);self.assertEqual(revision,self.sim.state()['revision'])
        pack=self.command('pack');self.executor.accept(pack,'pack_commands',lambda:False)
        self.assertIsNone(self.sim.state()['held']);self.assertEqual(len(self.sim.state()['packed']),1)

    def test_wrong_scope_identity_digest_and_port_are_rejected_before_motion(self):
        revision=self.sim.state()['revision']
        for key,value in [('session_id','other'),('robot_id','other'),('controller_id','other'),
                          ('controller_instance','old'),('command_sha256','bad')]:
            c=self.command();c[key]=value
            with self.assertRaises(ValueError):self.executor.accept(c,'grasp_commands',lambda:False)
        with self.assertRaises(ValueError):self.executor.accept(self.command(),'pack_commands',lambda:False)
        self.assertEqual(revision,self.sim.state()['revision'])

    def test_expired_future_out_of_range_and_bad_joint_order(self):
        cases=[]
        c=self.command();c['expires_at_unix_ms']=1;cases.append(c)
        c=self.command();c['created_at_unix_ms']+=60000;cases.append(c)
        c=self.command();c['trajectory'][0]['positions'][0]=2;cases.append(c)
        c=self.command();c['trajectory'][0]['positions'][0]=True;cases.append(c)
        c=self.command();c['joint_names']=list(reversed(JOINT_NAMES));cases.append(c)
        c=self.command();c['trajectory'][0]['time_from_start_ms']=0;cases.append(c)
        c=self.command();c['trajectory'][0]['gripper']='release';cases.append(c)
        for c in cases:
            c.pop('command_sha256');c['command_sha256']=digest(c)
            with self.assertRaises(ValueError):self.executor.accept(c,'grasp_commands',lambda:False)
        self.assertIsNone(self.sim.state()['held'])

    def test_cancellation_and_conflicting_duplicate_do_not_reexecute(self):
        c=self.command()
        with self.assertRaises(InterruptedError):self.executor.accept(c,'grasp_commands',lambda:True)
        self.assertIsNone(self.sim.state()['held'])
        self.executor.accept(c,'grasp_commands',lambda:False)
        c['trajectory'][0]['positions']=[.3]*14
        with self.assertRaises(ValueError):self.executor.accept(c,'grasp_commands',lambda:False)
        self.assertEqual(self.sim.state()['positions'],[.2]*14)

    def test_vla_does_not_complete_on_prediction_without_controller_feedback(self):
        from types import SimpleNamespace
        import r2r
        from fc_joint_stream import vla_execute
        from fc_goal import canonical
        ready={'schema_version':'fc.joint_feedback.v1','session_id':'s1','robot_id':'robot_01',
               'controller_id':'controller','controller_instance':'epoch','status':'READY'}
        messages=[canonical(ready).encode()]
        sent=[]
        primitive=SimpleNamespace(_session_id='s1',_step_id='grasp',params={'controller_id':'controller','control_timeout_ms':20},
          get_input_stream=lambda _:SimpleNamespace(read=lambda **kw:messages.pop(0) if messages else None),
          get_output_stream=lambda _:SimpleNamespace(write=lambda raw:sent.append(raw) or True))
        with patch('fc_goal.read_goal',return_value=self.goal),patch('fc_joint_stream.read_observations',return_value={}),             patch.object(r2r,'is_cancelled',return_value=False),patch.object(Simulation,'act') as execute:
            with self.assertRaisesRegex(TimeoutError,'completion unconfirmed'):vla_execute(primitive,'grasp')
            execute.assert_not_called()
        self.assertTrue(sent)
        self.assertIsNone(self.sim.state()['held'])

    def test_new_task_configuration_keeps_milestone_on_vla(self):
        from fc_config import load_config
        steps=load_config(ROOT/'config/fulfillment/tasks.yaml')['tasks'][0]['steps']
        by_id={s['step_id']:s for s in steps}
        control=by_id['joint_controller']
        self.assertTrue(control['background']);self.assertNotIn('milestone',control);self.assertNotIn('waits',control)
        for kind in ('grasp','pack'):
            vla=by_id[kind]
            self.assertIn('milestone',vla)
            self.assertEqual(vla['outputs']['commands'],control['inputs'][kind+'_commands'])
            self.assertEqual(vla['inputs']['feedback'],control['outputs']['feedback'])
            self.assertEqual(vla['params']['execution_mode'],'joint_stream')

if __name__=='__main__':unittest.main()
