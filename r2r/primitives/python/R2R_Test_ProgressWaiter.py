"""
R2R Primitive: Test.ProgressWaiter
The function : waits for the __progress__ system signal to verify that emit_progress() uses the correct signal name.

Select __progress__ as the judge: The dispatcher never automatically sends it, so the consumer receives the =>, which must come from upstream.
emit_progress() manually calls the => signal name fixer effective. wait_signal_async rounds, avoids
A single / blocker. Whether or not to write a tag file for E2E to determine.
"""
import time
import os
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.ProgressWaiter",
    cost=0.1,
    spec={
        "summary": "等待 __progress__ 系统信号（验证信号名修复）",
        "args": [
            {"name": "duration", "type": "float", "default": 5.0, "summary": "轮询时长（秒）"},
            {"name": "output_file", "type": "string",
             "default": "/tmp/r2r_progress_waiter.json", "summary": "结果落盘路径"},
        ],
        "inputs": [],
        "outputs": [],
        # The declaration will wait for __progress__.
        "waits": [{"name": "__progress__", "summary": "进度信号"}],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_ProgressWaiter(R2RPrimitiveBase):
    def execute(self):
        duration = float(self.params.get("duration", 5.0))
        output_file = self.params.get("output_file", "/tmp/r2r_progress_waiter.json")

        received = 0
        first_seq = None
        start = time.time()
        while time.time() - start < duration and not r2r.is_cancelled():
            # Unobstructed __progress__ (wait_signal_async internal timeout with 0ms)
            sig = self.wait_signal_async("__progress__")
            if sig is not None:
                received += 1
                if first_seq is None:
                    try:
                        first_seq = sig.get("data", {}).get("seq")
                    except Exception:
                        first_seq = -1
            else:
                time.sleep(0.1)

        with open(output_file, "w") as f:
            json.dump({"received": received, "first_seq": first_seq,
                       "pid": os.getpid()}, f)
        print(f"[ProgressWaiter] 收到 __progress__ 信号 {received} 次", flush=True)
        return self.create_result(True, f"received {received} progress signals")


UserPrimitive = R2R_Test_ProgressWaiter
