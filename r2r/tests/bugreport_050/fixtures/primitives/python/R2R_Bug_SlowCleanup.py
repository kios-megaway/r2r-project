"""Permanent: is_cancelled() is checked every interval second; write clean_mb MiB clean-up file after cancellation, and then stopped.
For locking up the "coordination cancellation cannot be killed by short-hours": marker must be complete and state=stopped."""
import hashlib, json, os, time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Bug.SlowCleanup",
    cost=0.1,
    spec={
        "summary": "检查间隔长、清理耗时的协作常驻原语",
        "args": [{"name": "tag", "type": "string", "default": "slow_cleanup"},
                 {"name": "interval", "type": "number", "default": 0.7},
                 {"name": "clean_mb", "type": "number", "default": 4}],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
    }, version="0.1.0", author="R2R Team",
)
class R2R_Bug_SlowCleanup(R2RPrimitiveBase):
    def execute(self):
        tag = self.params.get("tag", "slow_cleanup")
        interval = float(self.params.get("interval", 0.7))
        size = int(float(self.params.get("clean_mb", 4)) * 1024 * 1024)
        node = os.environ.get("R2R_NODE_UUID", "unknown").split("@")[0]
        os.makedirs("/tmp/r2r_bug", exist_ok=True)
        path = f"/tmp/r2r_bug/{node}_{tag}.json"
        with open(path, "w") as f:
            json.dump({"state": "running", "t": time.time()}, f)
        while not r2r.is_cancelled():
            time.sleep(interval)
        t0 = time.time()
        payload = os.urandom(size)
        with open(f"/tmp/r2r_bug/{node}_{tag}.bin", "wb") as f:
            f.write(payload)
            f.flush()
            os.fsync(f.fileno())
        with open(path, "w") as f:
            json.dump({"state": "stopped", "clean_bytes": size,
                       "sha256": hashlib.sha256(payload).hexdigest(),
                       "cleanup_s": round(time.time() - t0, 3), "t": time.time()}, f)
        return self.create_result(True, "cleaned up")

UserPrimitive = R2R_Bug_SlowCleanup
