"""
R2R Primitive: Test.TypedConsumer
The function : receives flows from TypedProducer, records the number of bars received, and is used to verify the downstream of the test.

Enter the port "0" to state that type is aligned with the producer (Image or Custom). Read the end is not formatted.
(The static checker has ensured the same connection to both ends of type) and only counts and drops the disc here.
"""
import os
import time
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.TypedConsumer",
    cost=0.1,
    spec={
        "summary": "带数据格式声明的消费者（校验测试）",
        "args": [
            {"name": "port_type", "type": "string", "default": "Image",
             "summary": "输入端口声明的类型（仅用于连接兼容，读取端不校验）"},
            {"name": "duration", "type": "float", "default": 5.0,
             "summary": "接收时长（秒）"},
            {"name": "timeout_ms", "type": "int", "default": 200,
             "summary": "单次读取超时（毫秒）"},
            {"name": "output_file", "type": "string",
             "default": "/tmp/r2r_typed_consumer.json",
             "summary": "结果落盘路径"},
        ],
        "inputs": [
            {"name": "0", "summary": "输入流",
             "type": "sensor_msgs/msg/Image", "required": True}
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_TypedConsumer(R2RPrimitiveBase):
    """Receive and Count"""

    def execute(self):
        duration = float(self.params.get("duration", 5.0))
        timeout_ms = int(self.params.get("timeout_ms", 200))
        output_file = self.params.get("output_file", "/tmp/r2r_typed_consumer.json")

        print(f"[TypedConsumer] duration={duration}s", flush=True)

        inp = self.get_input_stream("0")
        received = 0
        kinds = {}
        start = time.time()
        last = start
        max_idle = 3.0

        if inp is not None:
            while time.time() - start < duration:
                if r2r.is_cancelled():
                    break
                data = inp.read(timeout_ms)
                if data is not None:
                    received += 1
                    kinds[type(data).__name__] = kinds.get(type(data).__name__, 0) + 1
                    last = time.time()
                elif received > 0 and time.time() - last > max_idle:
                    break

        try:
            with open(output_file, "w") as f:
                json.dump({
                    "received": received,
                    "kinds": kinds,
                    "rejected": getattr(inp, "rejected", 0),
                    "pid": os.getpid(),
                }, f, indent=2)
        except Exception:
            pass

        print(f"[TypedConsumer] 收到 {received} 条", flush=True)
        return self.create_result(True, f"received {received}")


# Worker Gender-compatible Names
UserPrimitive = R2R_Test_TypedConsumer
