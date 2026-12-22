import json, os, time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Demo.PulseSink", cost=0.1, spec={
    "summary": "自定义类型 demo_msgs/Pulse 消费者", "args": [
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_pulse.json"}],
    "inputs": [{"name": "0", "type": "demo_msgs/msg/Pulse"}], "outputs": [],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_PulseSink(R2RPrimitiveBase):
    def execute(self):
        inp = self.get_input_stream("0")
        got, t0 = [], time.time()
        while time.time() - t0 < 4:
            m = inp.read(200)
            if m is not None:
                got.append({"cls": type(m).__name__, "type": getattr(m, "_type", ""), "seq": m.seq, "value": m.value})
        json.dump({"got": got, "pid": os.getpid()}, open(self.params.get("output_file"), "w"))
        return self.create_result(True, "got %d" % len(got))
