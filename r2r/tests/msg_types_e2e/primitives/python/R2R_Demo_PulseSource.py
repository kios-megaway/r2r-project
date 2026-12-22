import json, os, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import demo_msgs

@r2r.primitive(name="R2R.Demo.PulseSource", cost=0.1, spec={
    "summary": "自定义类型 demo_msgs/Pulse 生产者", "args": [
        {"name": "count", "type": "int", "default": 5},
        {"name": "bad_at", "type": "int", "default": -1, "summary": "第 n 条写越界值"}],
    "inputs": [], "outputs": [{"name": "0", "type": "demo_msgs/msg/Pulse"}],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_PulseSource(R2RPrimitiveBase):
    def execute(self):
        out = self.get_output_stream("0")
        n, bad = int(self.params.get("count", 5)), int(self.params.get("bad_at", -1))
        time.sleep(1.0)
        for i in range(n):
            out.write(demo_msgs.Pulse(seq=i, value=1000.0 if i == bad else float(i)))
            time.sleep(0.05)
        return self.create_result(True, "sent %d" % n)
