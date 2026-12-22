import json, time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import r2r_msgs

@r2r.primitive(name="R2R.Demo.ChunkOut", cost=0.1, spec={
    "summary": "输出 r2r_msgs/ActionChunk（@r2r.shape robot.joints）", "args": [
        {"name": "joints", "type": "array", "default": ["j1", "j2"]},
        {"name": "output_file", "type": "string", "default": "/tmp/r2r_te_chunk.json"}],
    "inputs": [], "outputs": [{"name": "0", "type": "r2r_msgs/msg/ActionChunk"}],
    "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_ChunkOut(R2RPrimitiveBase):
    def execute(self):
        names = list(self.params.get("joints", ["j1", "j2"]))
        out = self.get_output_stream("0")
        err = None
        try:
            time.sleep(1.0)
            out.write(r2r_msgs.ActionChunk(joint_names=names, horizon=1, dt=0.1, actions=[0.0] * len(names)))
        except Exception as e:
            err = "%s: %s" % (type(e).__name__, e)
            raise
        finally:
            json.dump({"error": err}, open(self.params["output_file"], "w"), ensure_ascii=False)
        return self.create_result(True, "ok")
