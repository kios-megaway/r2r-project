"""Read the milestone result through RPC after both its verdict signal and completion."""
import json
import os
import time
from pathlib import Path
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name="R2R.Test.MilestoneSink", cost=.1, spec={
    "summary": "Write proof that the selected milestone signal and its result blob reached the consumer",
    "args": [{"name": "marker_file", "type": "string", "required": True},
             {"name": "expected_verdict", "type": "string", "required": True}],
    "inputs": [{"name": "report", "type": "r2r_msgs/msg/Json", "method": "rpc", "required": True}],
    "outputs": [], "waits": [{"name": "start", "summary": "Selected verdict and producer completion"}], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Test_MilestoneSink(R2RPrimitiveBase):
    def execute(self):
        blob = self.get_blob_data(port="report")
        if not blob:
            return self.create_result(False, "No evaluation blob on report port")
        evaluation = json.loads(blob)
        ok = evaluation["verdict"] == self.params["expected_verdict"]
        marker = {"pid": os.getpid(), "started_at_unix_ms": time.time_ns() // 1_000_000,
                  "evaluation": evaluation, "blob_routes": getattr(self, "_blob_routes", {}), "ok": ok}
        path = Path(self.params["marker_file"])
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(marker, indent=2))
        return self.create_result(ok, "Milestone downstream executed" if ok else "Unexpected verdict")


UserPrimitive = R2R_Test_MilestoneSink
