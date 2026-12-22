import time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Test.Refork", cost=0.05, version="0.1.0", author="R2R Team", spec={
    "summary": "进程池 refork 探针：短任务，只用来占一个 worker",
    "args": [], "inputs": [], "outputs": [], "waits": [], "emits": []})
class R2R_Test_Refork(R2RPrimitiveBase):
    def execute(self):
        time.sleep(0.2)
        return self.create_result(True, "ok")

UserPrimitive = R2R_Test_Refork
