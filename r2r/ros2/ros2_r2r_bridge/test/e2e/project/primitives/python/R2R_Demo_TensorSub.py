import hashlib, json, threading, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import r2r_msgs

@r2r.primitive(name="R2R.Demo.TensorSub", cost=0.1, spec={
    "summary": "自由 topic 收 r2r_msgs/Tensor，记录 sha256", "args": [
        {"name": "topic", "type": "string", "default": "demo/tensor"},
        {"name": "duration", "type": "float", "default": 6.0},
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_br_tensor_sub.json"}],
    "inputs": [], "outputs": [], "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_TensorSub(R2RPrimitiveBase):
    def execute(self):
        got, lock = [], threading.Lock()
        def cb(m):
            with lock:
                got.append({"type": getattr(m, "_type", type(m).__name__), "len": len(m.data),
                            "sha": hashlib.sha256(bytes(m.data)).hexdigest()[:16]})
        self.subscribe(self.params.get("topic"), cb, type="r2r_msgs/msg/Tensor")
        time.sleep(float(self.params.get("duration", 6.0)))
        with lock:
            json.dump({"got": got}, open(self.params["output_file"], "w"))
        return self.create_result(True, "got %d" % len(got))
