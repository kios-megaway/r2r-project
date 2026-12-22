import hashlib, json, os, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import sensor_msgs

@r2r.primitive(name="R2R.Demo.ImgOut", cost=0.1, spec={
    "summary": "stream 端口发 sensor_msgs/Image（可设分辨率），记录每帧 sha256", "args": [
        {"name": "count", "type": "int", "default": 5},
        {"name": "width", "type": "int", "default": 640},
        {"name": "height", "type": "int", "default": 480},
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_te_img_out.json"}],
    "inputs": [], "outputs": [{"name": "0", "type": "sensor_msgs/msg/Image", "method": "stream"}],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_ImgOut(R2RPrimitiveBase):
    def execute(self):
        import r2r_worker_stream as ws
        n, w, h = int(self.params.get("count", 5)), int(self.params.get("width", 640)), int(self.params.get("height", 480))
        out = self.get_output_stream("0")
        sent, err, ok = [], None, []
        time.sleep(1.0)  # Waiting for consumption-end subscription (see legacy for Zenoh tunnel front frame)
        try:
            for i in range(n):
                data = bytes((i * 7 + k) & 0xFF for k in range(256)) * (w * h * 3 // 256) + bytes((w * h * 3) % 256)
                img = sensor_msgs.Image(height=h, width=w, encoding="rgb8", step=w * 3, data=data)
                img.header.frame_id = "f%d" % i
                ok.append(bool(out.write(img)))
                sent.append(hashlib.sha256(data).hexdigest()[:16])
                time.sleep(0.05)
        except Exception as e:
            err = "%s: %s" % (type(e).__name__, e)
            raise
        finally:
            json.dump({"sent": sent, "write_ok": ok, "error": err, "transport": ws.transport_of("0")},
                      open(self.params["output_file"], "w"), ensure_ascii=False)
        return self.create_result(True, "sent %d" % len(sent))
