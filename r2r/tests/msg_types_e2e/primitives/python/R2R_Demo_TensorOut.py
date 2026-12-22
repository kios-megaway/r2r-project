import hashlib, json, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import r2r_msgs

@r2r.primitive(name="R2R.Demo.TensorOut", cost=0.1, spec={
    "summary": "stream 端口发 r2r_msgs/Tensor（data 带 @r2r.blob）", "args": [
        {"name": "count", "type": "int", "default": 3},
        {"name": "size", "type": "int", "default": 8388608},
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_te_tensor_out.json"}],
    "inputs": [], "outputs": [{"name": "0", "type": "r2r_msgs/msg/Tensor", "method": "stream"}],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_TensorOut(R2RPrimitiveBase):
    def execute(self):
        import r2r_worker_stream as ws
        import r2r_worker_zenoh as wz
        n, size = int(self.params.get("count", 3)), int(self.params.get("size", 8388608))
        out = self.get_output_stream("0")
        sent, ok, err = [], [], None
        time.sleep(1.0)
        try:
            for i in range(n):
                data = bytes([(i * 31 + k) & 0xFF for k in range(256)]) * (size // 256)
                t = r2r_msgs.Tensor(dtype="uint8", shape=[len(data)], strides=[1], data=data)
                ok.append(bool(out.write(t)))
                sent.append(hashlib.sha256(data).hexdigest()[:16])
        except Exception as e:
            err = "%s: %s" % (type(e).__name__, e)
            raise
        finally:
            json.dump({"sent": sent, "write_ok": ok, "error": err, "transport": ws.transport_of("0"),
                       "served": wz.served_blob_count()}, open(self.params["output_file"], "w"), ensure_ascii=False)
        return self.create_result(True, "sent %d" % len(sent))
