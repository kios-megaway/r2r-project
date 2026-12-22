import json, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import geometry_msgs

@r2r.primitive(name="R2R.Demo.PoseJsonOut", cost=0.1, spec={
    "summary": "stream 端口以 encoding: json 发 geometry_msgs/Pose", "args": [{"name": "count", "type": "int", "default": 3}],
    "inputs": [], "outputs": [{"name": "0", "type": "geometry_msgs/msg/Pose", "method": "stream", "encoding": "json"}],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_PoseJsonOut(R2RPrimitiveBase):
    def execute(self):
        out = self.get_output_stream("0")
        time.sleep(1.0)
        for i in range(int(self.params.get("count", 3))):
            p = geometry_msgs.Pose()
            p.position.x = float(i); p.orientation.w = 1.0
            out.write(p if i % 2 == 0 else p.to_dict())  # Message Object Replaced with Dict
            time.sleep(0.05)
        return self.create_result(True, "ok")
