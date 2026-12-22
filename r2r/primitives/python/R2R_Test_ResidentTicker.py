"""
R2R Primitive: Test.ResidentTicker
The function : is permanent in the primitive - cyclically write the increment to the tag file , until it is cancelled.
     One Worker( permanently does not release ), in each of the primitive steps used to validate Worker pool capacity :N
     The Worker( tag file does not show / does not increase ) if the pool is large enough, all of which are in tick and not enough to go beyond the steps.

Tag Files (Evidentiary Priority): Each step to write its own document and then judge what by which documents are growing
Step really got Worker and ran.
"""
import os
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.ResidentTicker",
    cost=0.05,
    spec={
        "summary": "常驻计数原语:周期写标记文件,直到取消(验证池容量用)",
        "args": [
            {"name": "marker_file", "type": "string",
             "default": "/tmp/r2r_ticker.txt", "summary": "计数写入的标记文件"},
            {"name": "interval_ms", "type": "int", "default": 300,
             "summary": "tick 间隔(毫秒)"}
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_ResidentTicker(R2RPrimitiveBase):
    def execute(self):
        marker = str(self.params.get("marker_file", "/tmp/r2r_ticker.txt"))
        interval_ms = int(self.params.get("interval_ms", 300))
        self.logger.info(f"ResidentTicker started, marker={marker}")
        # Initial clean-up of , to avoid last remaining contamination.
        try:
            with open(marker, "w") as f:
                f.write("")
        except Exception as e:
            self.logger.warning(f"truncate failed: {e}")
        n = 0
        while not r2r.is_cancelled():
            n += 1
            try:
                with open(marker, "a") as f:
                    f.write(f"{n}\n")
                    f.flush()
                    os.fsync(f.fileno())
            except Exception as e:
                self.logger.error(f"write failed: {e}")
            self.logger.info(f"tick #{n}")
            time.sleep(interval_ms / 1000.0)
        self.logger.info(f"ResidentTicker cancelled after {n} ticks")
        return self.create_result(True, f"ticked {n}")


UserPrimitive = R2R_Test_ResidentTicker
