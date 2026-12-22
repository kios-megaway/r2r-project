"""Explicit simulation adapter for the fulfillment example; never drives hardware."""
import r2r
from r2r import R2RPrimitiveBase
from fc_simulation import execute_guarded, action_execute
from fc_joint_stream import vla_execute

@r2r.primitive(name='R2R.FC.VLA.Grasp', cost=.1, spec={'summary': 'SIMULATION ONLY: R2R.FC.VLA.Grasp; outputs command Stream, waits for joint feedback; no real model/device adapter',
 'args': [{'name': 'execution_mode', 'type': 'string', 'default': 'joint_stream', 'enum': ['joint_stream','legacy_direct']},
          {'name': 'controller_id', 'type': 'string', 'default': 'joint_controller'},
          {'name': 'control_timeout_ms', 'type': 'int', 'default': 5000}, {'name': 'goal_mode', 'type': 'string', 'default': 'stream'},
          {'name': 'goal_timeout_ms', 'type': 'int', 'default': 5000}],
 'inputs': [{'name': 'feedback', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': False}, {'name': 'head', 'type': 'r2r_msgs/msg/Bytes', 'method': 'stream', 'required': True},
            {'name': 'left_wrist', 'type': 'r2r_msgs/msg/Bytes', 'method': 'stream', 'required': True},
            {'name': 'right_wrist', 'type': 'r2r_msgs/msg/Bytes', 'method': 'stream', 'required': True},
            {'name': 'joints', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': True},
            {'name': 'goal', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': True}],
 'outputs': [{'name': 'commands', 'type': 'r2r_msgs/msg/Json', 'method': 'stream'}],
 'waits': [{'name': 'start'}],
 'emits': []}, version="0.1.0", author="R2R Team")
class R2R_FC_VLA_Grasp(R2RPrimitiveBase):
    def execute(self):
        if self.params.get('execution_mode','joint_stream') == 'legacy_direct':
            return execute_guarded(self, action_execute, 'grasp')
        if self.params.get('execution_mode','joint_stream') != 'joint_stream':
            return self.create_result(False,'Unknown VLA execution mode')
        return execute_guarded(self, vla_execute, 'grasp')

UserPrimitive = R2R_FC_VLA_Grasp
