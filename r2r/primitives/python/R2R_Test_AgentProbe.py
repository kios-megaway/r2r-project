"""Deterministic, file-backed execution evidence for the LLM sidecar E2E suite."""
import json
import os
from pathlib import Path
import time

import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.AgentProbe",
    cost=0.1,
    spec={
        "summary": "Write execution evidence; optionally fail or delay for agent integration tests",
        "args": [
            {"name": "evidence_dir", "type": "string", "required": True},
            {"name": "label", "type": "string", "required": True},
            {"name": "fail", "type": "bool", "default": False},
            {"name": "delay_s", "type": "float", "default": 0.0},
        ],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
    }, version="0.1.0", author="R2R Team",
)
class R2R_Test_AgentProbe(R2RPrimitiveBase):
    def execute(self):
        folder = Path(self.params["evidence_dir"])
        folder.mkdir(parents=True, exist_ok=True)
        label = self.params["label"]
        record = {"label": label, "pid": os.getpid(), "started_ns": time.time_ns(),
                  "node": os.environ.get("R2R_NODE_UUID", "unknown")}
        path = folder / f"{label}-{record['pid']}-{record['started_ns']}.json"
        path.write_text(json.dumps(record))
        time.sleep(float(self.params.get("delay_s", 0)))
        failed = self.params.get("fail", False)
        record.update(finished_ns=time.time_ns(), success=not failed)
        path.write_text(json.dumps(record))
        return self.create_result(not failed, "agent probe intentional failure" if failed else "agent probe completed")


UserPrimitive = R2R_Test_AgentProbe
