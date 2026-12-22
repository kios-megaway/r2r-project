"""Permanent: 100ms to write >_<tag>.json to /tmp/r2r_bug/< node once until is_cancelled()"""
import json, os, time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Bug.Resident",
    cost=0.1,
    spec={
        "summary": "常驻计数器，被取消才退出",
        "args": [{"name": "tag", "type": "string", "default": "resident"}],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
    }, version="0.1.0", author="R2R Team",
)
class R2R_Bug_Resident(R2RPrimitiveBase):
    def execute(self):
        tag = self.params.get("tag", "resident")
        node = os.environ.get("R2R_NODE_UUID", "unknown").split("@")[0]
        os.makedirs("/tmp/r2r_bug", exist_ok=True)
        path = f"/tmp/r2r_bug/{node}_{tag}.json"
        n = 0
        self.logger.info(f"[{tag}] resident start")
        while not r2r.is_cancelled():
            n += 1
            with open(path, "w") as f:
                json.dump({"state": "running", "ticks": n, "t": time.time()}, f)
            time.sleep(0.1)
        with open(path, "w") as f:
            json.dump({"state": "stopped", "ticks": n, "t": time.time()}, f)
        self.logger.info(f"[{tag}] resident stopped after {n} ticks")
        return self.create_result(True, f"{n} ticks")

UserPrimitive = R2R_Bug_Resident
