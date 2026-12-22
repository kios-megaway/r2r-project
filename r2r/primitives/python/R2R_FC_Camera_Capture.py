"""Explicit simulation adapter for the fulfillment example; never drives hardware."""
import r2r
from r2r import R2RPrimitiveBase
from fc_simulation import execute_guarded, camera_execute

@r2r.primitive(name='R2R.FC.Camera.Capture', cost=.1, spec={'summary': 'SIMULATION ONLY: R2R.FC.Camera.Capture; real device/model adapter not implemented',
 'args': [{'name': 'rig_id', 'type': 'string', 'required': True}],
 'inputs': [],
 'outputs': [{'name': 'head', 'type': 'r2r_msgs/msg/Bytes', 'method': 'stream', 'required': True},
             {'name': 'left_wrist', 'type': 'r2r_msgs/msg/Bytes', 'method': 'stream', 'required': True},
             {'name': 'right_wrist', 'type': 'r2r_msgs/msg/Bytes', 'method': 'stream', 'required': True}],
 'waits': [],
 'emits': []}, version="0.1.0", author="R2R Team")
class R2R_FC_Camera_Capture(R2RPrimitiveBase):
    def execute(self):
        return execute_guarded(self, camera_execute)

UserPrimitive = R2R_FC_Camera_Capture
