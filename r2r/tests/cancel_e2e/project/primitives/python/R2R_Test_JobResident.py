import json, os, time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Test.JobResident", cost=0.05, version="0.1.0", author="R2R Team", spec={
    "summary": "Job E2E 常驻探针：启动 / 退出各写一行标记，循环直到被取消",
    "args": [{"name": "name", "type": "string", "default": "svc"}],
    "inputs": [], "outputs": [], "waits": [], "emits": []})
class R2R_Test_JobResident(R2RPrimitiveBase):
    def execute(self):
        name = self.params.get("name", "svc")
        path = "/tmp/r2r_job_e2e_%s.log" % name
        def mark(ev):
            with open(path, "a") as f:
                f.write(json.dumps({"ev": ev, "pid": os.getpid(), "t": time.time()}) + "\n")
        mark("start")
        while not r2r.is_cancelled():
            time.sleep(0.1)
        mark("stop")
        return self.create_result(True, "stopped")

UserPrimitive = R2R_Test_JobResident
