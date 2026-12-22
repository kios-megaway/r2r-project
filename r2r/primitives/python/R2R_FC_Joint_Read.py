"""Explicit simulation adapter for the fulfillment example; never drives hardware."""
import r2r
from r2r import R2RPrimitiveBase
from fc_simulation import execute_guarded, joints_execute

@r2r.primitive(name='R2R.FC.Joint.Read', cost=.1, spec={'summary': 'SIMULATION ONLY: R2R.FC.Joint.Read; real device/model adapter not implemented',
 'args': [{'name': 'robot_id', 'type': 'string', 'required': True},
          {'name': 'rate_hz', 'type': 'int', 'default': 50}],
 'inputs': [],
 'outputs': [{'name': 'state', 'type': 'r2r_msgs/msg/Json', 'method': 'stream', 'required': True}],
 'waits': [],
 'emits': []}, version="0.1.0", author="R2R Team")
class R2R_FC_Joint_Read(R2RPrimitiveBase):
    def execute(self):
        return execute_guarded(self, joints_execute)

UserPrimitive = R2R_FC_Joint_Read
