"""Simulation only: allocate a round identity before parallel sensor reads."""
import time
import uuid
import r2r


@r2r.primitive(name="R2R.Mock.Reception.Sample", version="0.1.0", author="R2R", spec={
    "summary": "采集轮次 Mock：在并行采集前生成共同的采样编号",
    "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
    "result_channels": [{"name": "sample_id", "type": "string"},
                        {"name": "started_ns", "type": "int"}],
})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        return {"sample_id": uuid.uuid4().hex, "started_ns": time.monotonic_ns()}
