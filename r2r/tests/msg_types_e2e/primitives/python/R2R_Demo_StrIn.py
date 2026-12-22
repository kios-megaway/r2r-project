import json, time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Demo.StrIn", cost=0.1, spec={
    "summary": "read_msg 把旧格式 String 流解成 std_msgs/String", "args": [{"name": "output_file", "type": "string", "default": "/tmp/r2r_te_str.json"}],
    "inputs": [{"name": "0", "type": "std_msgs/msg/String", "method": "stream"}], "outputs": [],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_StrIn(R2RPrimitiveBase):
    def execute(self):
        inp = self.get_input_stream("0")
        got, t0 = [], time.time()
        while time.time() - t0 < 4:
            m = inp.read_msg(200)
            if m is not None:
                got.append({"cls": type(m).__name__, "type": m._type, "json_ok": isinstance(json.loads(m.data), dict)})
        json.dump({"got": got}, open(self.params["output_file"], "w"), ensure_ascii=False)
        return self.create_result(True, "got %d" % len(got))
