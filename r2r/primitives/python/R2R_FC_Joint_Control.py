"""Explicit simulation adapter for the fulfillment example; never drives hardware."""
import r2r
from r2r import R2RPrimitiveBase
from fc_simulation import execute_guarded, action_execute
from fc_joint_stream import controller_execute

@r2r.primitive(name='R2R.FC.Joint.Control', cost=.1, spec={'summary': 'SIMULATION ONLY: R2R.FC.Joint.Control; real device/model adapter not implemented',
 'args': [{'name': 'control_mode', 'type': 'string', 'default': 'pose', 'enum': ['pose','stream']},
          {'name': 'pose', 'type': 'string', 'default': ''},
          {'name': 'wait_for_goal', 'type': 'bool', 'default': False},
          {'name': 'goal_timeout_ms', 'type': 'int', 'default': 5000}],
 'inputs': [{'name': 'grasp_commands', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': False},
            {'name': 'pack_commands', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': False}, {'name': 'joints', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': True},
            {'name': 'goal', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': False}],
 'outputs': [{'name': 'feedback', 'type': 'r2r_msgs/msg/Json', 'method': 'stream'}],
 'waits': [{'name': 'start'}],
 'emits': []}, version="0.1.0", author="R2R Team")
class R2R_FC_Joint_Control(R2RPrimitiveBase):
    def execute(self):
        if self.params.get('control_mode','pose') == 'stream':
            return execute_guarded(self, controller_execute)
        if self.params.get('control_mode','pose') != 'pose':
            return self.create_result(False,'Unknown joint control mode')
        return execute_guarded(self, action_execute, 'control')

UserPrimitive = R2R_FC_Joint_Control
