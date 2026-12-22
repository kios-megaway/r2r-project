import time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Demo.ChunkIn", cost=0.1, spec={
    "summary": "接收 r2r_msgs/ActionChunk", "args": [],
    "inputs": [{"name": "0", "type": "r2r_msgs/msg/ActionChunk"}], "outputs": [],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_ChunkIn(R2RPrimitiveBase):
    def execute(self):
        inp = self.get_input_stream("0")
        t0 = time.time()
        while time.time() - t0 < 3:
            if inp.read(200) is not None:
                break
        return self.create_result(True, "ok")
