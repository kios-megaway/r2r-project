import json, threading, time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Demo.TwistSub", cost=0.1, spec={
    "summary": "自由 topic 订阅 geometry_msgs/Twist", "args": [
        {"name": "topic", "type": "string", "default": "demo/cmd_vel"},
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_te_twist.json"}],
    "inputs": [], "outputs": [], "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_TwistSub(R2RPrimitiveBase):
    def execute(self):
        got, lock = [], threading.Lock()
        def cb(m):
            with lock:
                got.append({"type": getattr(m, "_type", type(m).__name__), "x": m.linear.x})
        self.subscribe(self.params.get("topic", "demo/cmd_vel"), cb, type="geometry_msgs/msg/Twist")
        time.sleep(4)
        with lock:
            json.dump({"got": got}, open(self.params["output_file"], "w"))
        return self.create_result(True, "got %d" % len(got))
