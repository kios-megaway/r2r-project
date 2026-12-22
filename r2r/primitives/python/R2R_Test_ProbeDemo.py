"""
R2R Primitive: Test.ProbeDemo
The function : has a permanent task, which continues to output the heartbeat log with logger until it is cancelled.
     Specially designed to verify whether the `r2r_cli probe` command can see the original logger output in real time.
"""
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.ProbeDemo",
    cost=0.05,
    spec={
        "summary": "probe 验证用常驻原语：每秒打一条 logger 心跳，直到取消",
        "args": [
            {"name": "interval_ms", "type": "int", "default": 1000,
             "summary": "心跳间隔（毫秒）"}
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_ProbeDemo(R2RPrimitiveBase):
    """Permanent heart beat in primitive"""

    def execute(self):
        interval_ms = int(self.params.get("interval_ms", 1000))
        self.logger.info("ProbeDemo started")
        n = 0
        while not r2r.is_cancelled():
            n += 1
            self.logger.info(f"tick #{n}")
            if n % 5 == 0:
                self.logger.warning(f"every-5 warn at tick {n}")
            time.sleep(interval_ms / 1000.0)
        self.logger.info("ProbeDemo cancelled, cleaning up")
        return self.create_result(True, f"done after {n} ticks")


# Worker Gender-compatible Names
UserPrimitive = R2R_Test_ProbeDemo
