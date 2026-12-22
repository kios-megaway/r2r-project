import hashlib, json, os, time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Demo.ImgIn", cost=0.1, spec={
    "summary": "stream 端口收 sensor_msgs/Image，记录类型/sha256/传输方式", "args": [
        {"name": "duration", "type": "float", "default": 6.0},
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_te_img_in.json"}],
    "inputs": [{"name": "0", "type": "sensor_msgs/msg/Image", "method": "stream"}], "outputs": [],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_ImgIn(R2RPrimitiveBase):
    def execute(self):
        import r2r_worker_stream as ws
        inp = self.get_input_stream("0")
        got, t0, last = [], time.time(), None
        while time.time() - t0 < float(self.params.get("duration", 6.0)):
            m = inp.read(200)
            if m is None:
                if last and time.time() - last > 2:
                    break
                continue
            last = time.time()
            got.append({"cls": type(m).__name__, "frame_id": m.header.frame_id, "w": m.width, "h": m.height,
                        "len": len(m.data), "sha": hashlib.sha256(bytes(m.data)).hexdigest()[:16]})
        json.dump({"got": got, "transport": ws.transport_of("0"), "rejected": inp.rejected},
                  open(self.params["output_file"], "w"), ensure_ascii=False)
        return self.create_result(True, "got %d" % len(got))
