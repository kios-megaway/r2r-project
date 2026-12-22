"""Non-cooperation: Never check is_cancelled(), sleeps for sec seconds. Used to lock the hard ceiling to kill and KILLED."""
import json, os, time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Bug.NonCoop",
    cost=0.1,
    spec={
        "summary": "忽略取消的原语",
        "args": [{"name": "tag", "type": "string", "default": "noncoop"},
                 {"name": "sec", "type": "number", "default": 60}],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
    }, version="0.1.0", author="R2R Team",
)
class R2R_Bug_NonCoop(R2RPrimitiveBase):
    def execute(self):
        tag = self.params.get("tag", "noncoop")
        node = os.environ.get("R2R_NODE_UUID", "unknown").split("@")[0]
        os.makedirs("/tmp/r2r_bug", exist_ok=True)
        with open(f"/tmp/r2r_bug/{node}_{tag}.json", "w") as f:
            json.dump({"state": "running", "t": time.time()}, f)
        time.sleep(float(self.params.get("sec", 60)))
        with open(f"/tmp/r2r_bug/{node}_{tag}.json", "w") as f:
            json.dump({"state": "finished", "t": time.time()}, f)
        return self.create_result(True, "finished")

UserPrimitive = R2R_Bug_NonCoop
