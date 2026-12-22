import time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Test.JobTick", cost=0.05, version="0.1.0", author="R2R Team", spec={
    "summary": "Job E2E 周期探针：追加一行时间戳",
    "args": [], "inputs": [], "outputs": [], "waits": [], "emits": []})
class R2R_Test_JobTick(R2RPrimitiveBase):
    def execute(self):
        with open("/tmp/r2r_job_e2e_tick.log", "a") as f:
            f.write("%f\n" % time.time())
        return self.create_result(True, "tick")

UserPrimitive = R2R_Test_JobTick
