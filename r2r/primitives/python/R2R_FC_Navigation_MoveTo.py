"""Explicit simulation adapter for the fulfillment example; never drives hardware."""
import r2r
from r2r import R2RPrimitiveBase
from fc_simulation import execute_guarded, action_execute

@r2r.primitive(name='R2R.FC.Navigation.MoveTo', cost=.1, spec={'summary': 'SIMULATION ONLY: R2R.FC.Navigation.MoveTo; real device/model adapter not implemented',
 'args': [{'name': 'target', 'type': 'string', 'default': ''},
          {'name': 'goal_mode', 'type': 'string', 'default': 'static'},
          {'name': 'goal_timeout_ms', 'type': 'int', 'default': 5000}],
 'inputs': [{'name': 'joints', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': True},
            {'name': 'goal', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': False}],
 'outputs': [],
 'waits': [{'name': 'start'}],
 'emits': []}, version="0.1.0", author="R2R Team")
class R2R_FC_Navigation_MoveTo(R2RPrimitiveBase):
    def execute(self):
        return execute_guarded(self, action_execute, 'navigate')

UserPrimitive = R2R_FC_Navigation_MoveTo
