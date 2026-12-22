import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import geometry_msgs

@r2r.primitive(name="R2R.Demo.PoseBlobOut", cost=0.1, spec={
    "summary": "rpc 端口产出 geometry_msgs/Pose", "args": [
        {"name": "mode", "type": "string", "default": "msg", "summary": "msg=消息对象 / bad=错字段 dict"}],
    "inputs": [], "outputs": [{"name": "pose", "type": "geometry_msgs/msg/Pose", "method": "rpc"}],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_PoseBlobOut(R2RPrimitiveBase):
    def execute(self):
        if self.params.get("mode") == "bad":
            self.add_return_blob({"position": {"w": 1}}, name="pose", port="pose")
        else:
            p = geometry_msgs.Pose()
            p.position.x, p.position.y, p.orientation.w = 1.5, -2.0, 1.0
            self.add_return_blob(p, name="pose", port="pose")
        return self.create_result(True, "ok")
