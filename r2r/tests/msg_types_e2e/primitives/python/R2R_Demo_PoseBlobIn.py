import json
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Demo.PoseBlobIn", cost=0.1, spec={
    "summary": "rpc 端口读取 geometry_msgs/Pose", "args": [
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_te_pose.json"}],
    "inputs": [{"name": "pose", "type": "geometry_msgs/msg/Pose", "method": "rpc"}], "outputs": [],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_PoseBlobIn(R2RPrimitiveBase):
    def execute(self):
        meta = self.get_blob_meta(port="pose") or {}
        m = self.get_blob_msg(port="pose")
        json.dump({"type": getattr(m, "_type", None), "x": m.position.x, "y": m.position.y,
                   "w": m.orientation.w, "mime": meta.get("mime_type")}, open(self.params["output_file"], "w"))
        return self.create_result(True, "ok")
