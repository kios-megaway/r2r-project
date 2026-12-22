import hashlib, json, threading, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import r2r_msgs

@r2r.primitive(name="R2R.Demo.TensorPub", cost=0.1, spec={
    "summary": "自由 topic 发 r2r_msgs/Tensor（data 带 @r2r.blob，超阈值走旁路）", "args": [
        {"name": "topic", "type": "string", "default": "demo/tensor"},
        {"name": "count", "type": "int", "default": 3},
        {"name": "size", "type": "int", "default": 4194304},
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_br_tensor_pub.json"}],
    "inputs": [], "outputs": [], "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_TensorPub(R2RPrimitiveBase):
    def execute(self):
        topic, size = self.params.get("topic"), int(self.params.get("size", 4194304))
        sent = []
        time.sleep(1.5)
        for i in range(int(self.params.get("count", 3))):
            data = bytes([(i * 17 + k) & 0xFF for k in range(256)]) * (size // 256)
            self.publish(topic, r2r_msgs.Tensor(dtype="uint8", shape=[len(data)], strides=[1], data=data))
            sent.append(hashlib.sha256(data).hexdigest()[:16])
            time.sleep(0.3)
        json.dump({"sent": sent}, open(self.params["output_file"], "w"))
        return self.create_result(True, "sent %d" % len(sent))
