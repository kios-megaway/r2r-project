import hashlib, json, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import frame

@r2r.primitive(name="R2R.Demo.TensorIn", cost=0.1, spec={
    "summary": "收 r2r_msgs/Tensor：记录线上帧大小、引用表、拉回后的 sha256", "args": [
        {"name": "duration", "type": "float", "default": 8.0},
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_te_tensor_in.json"}],
    "inputs": [{"name": "0", "type": "r2r_msgs/msg/Tensor", "method": "stream"}], "outputs": [],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_TensorIn(R2RPrimitiveBase):
    def execute(self):
        import os
        import r2r_worker_stream as ws
        from r2r.msg import port
        inp = self.get_input_stream("0")
        got, t0, last = [], time.time(), None
        while time.time() - t0 < float(self.params.get("duration", 8.0)):
            raw = inp.read_raw(200)
            if raw is None:
                if last and time.time() - last > 2:
                    break
                continue
            last = time.time()
            h = frame.parse(raw)
            t1 = time.time()
            m = port.decode_frame(h, raw)
            got.append({"wire": len(raw), "refs": [r.path for r in h.blobrefs], "ver": raw[4],
                        "len": len(m.data), "sha": hashlib.sha256(bytes(m.data)).hexdigest()[:16],
                        "fetch_ms": int((time.time() - t1) * 1000)})
        json.dump({"got": got, "transport": ws.transport_of("0"), "pid": os.getpid()},
                  open(self.params["output_file"], "w"), ensure_ascii=False)
        return self.create_result(True, "got %d" % len(got))
