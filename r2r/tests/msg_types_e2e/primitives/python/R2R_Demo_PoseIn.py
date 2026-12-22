import json, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import frame

@r2r.primitive(name="R2R.Demo.PoseIn", cost=0.1, spec={
    "summary": "read_raw 收 Pose 帧，记录线上编码后再解码", "args": [{"name": "output_file", "type": "string", "default": "/tmp/r2r_te_pose_json.json"}],
    "inputs": [{"name": "0", "type": "geometry_msgs/msg/Pose", "method": "stream"}], "outputs": [],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_PoseIn(R2RPrimitiveBase):
    def execute(self):
        from r2r.msg import port
        inp = self.get_input_stream("0")
        got, t0 = [], time.time()
        while time.time() - t0 < 4:
            raw = inp.read_raw(200)
            if raw is None:
                continue
            h = frame.parse(raw)
            m = port.decode_frame(h, raw)
            got.append({"enc": h.encoding, "type": h.type_name, "seq": h.seq, "x": m.position.x, "w": m.orientation.w,
                        "body": bytes(frame.payload(raw, h))[:80].decode("utf-8", "replace")})
        json.dump({"got": got}, open(self.params["output_file"], "w"), ensure_ascii=False)
        return self.create_result(True, "got %d" % len(got))
