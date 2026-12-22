"""
R2R Primitive: Test.ProgressEmitter
: Validation System Signal Easy Method emit_progress() Use the correct signal name __progress__.

Select __progress__ instead of __success__/__start__: The latter two are automatically sent out by the dispatcher, using them.
__progress__ will be activated by an automatic signal.
The dispatcher never automatically sends, so it is received downstream = > necessarily from the primitive for manual call = > the signal name repair takes effect.
"""
import time
import os
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.ProgressEmitter",
    cost=0.1,
    spec={
        "summary": "发出 __progress__ 系统信号（验证信号名修复）",
        "args": [
            {"name": "output_file", "type": "string",
             "default": "/tmp/r2r_progress_emitter.json", "summary": "结果落盘路径"},
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_ProgressEmitter(R2RPrimitiveBase):
    def execute(self):
        output_file = self.params.get("output_file", "/tmp/r2r_progress_emitter.json")
        count = int(self.params.get("count", 20))
        # Easy method emit_progress -> emit_signal("__progress__")
        # Repeated: Consumers will be able to receive subscriptions later, eliminating single-run competition.
        emitted = 0
        for i in range(count):
            if r2r.is_cancelled():
                break
            self.emit_progress({"seq": i})
            emitted += 1
            time.sleep(0.2)
        with open(output_file, "w") as f:
            json.dump({"emitted": "__progress__", "count": emitted, "pid": os.getpid()}, f)
        print(f"[ProgressEmitter] emit_progress() 调用 {emitted} 次", flush=True)
        return self.create_result(True, f"progress emitted {emitted}")


UserPrimitive = R2R_Test_ProgressEmitter
