"""
R2R Primitive: Test.TypedProducer
The function : tests to write to the end data format for mandatory validation.

Output port "0" states type="sensor_msgs/msg/Image", written by payload_mode:
- valid: sensor_msgs/Image source R2RM frame + CDR downstream.
- invalid: dict → write() Drop PortTypeError -> This step FAILED does not exist
- custom: Any byte, which does not match the type of declaration, is also blocked.
"""
import json
import os
import time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import sensor_msgs


@r2r.primitive(
    name="R2R.Test.TypedProducer",
    cost=0.1,
    spec={
        "summary": "带数据格式声明的生产者（校验测试）",
        "args": [
            {"name": "payload_mode", "type": "string", "default": "valid",
             "summary": "valid=合法Image / invalid=错字段dict / custom=任意字节"},
            {"name": "count", "type": "int", "default": 5,
             "summary": "发送条数"},
            {"name": "output_file", "type": "string",
             "default": "/tmp/r2r_typed_producer.json",
             "summary": "结果落盘路径"},
        ],
        "inputs": [],
        "outputs": [
            {"name": "0", "summary": "图像流（sensor_msgs/Image，CDR）",
             "type": "sensor_msgs/msg/Image", "required": False}
        ],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_TypedProducer(R2RPrimitiveBase):
    """Producers with type=Image declarations"""

    def _make_valid_image(self, i):
        # 8x8 rgb8
        t = time.time()
        img = sensor_msgs.Image(height=8, width=8, encoding="rgb8", step=24, data=bytes(8 * 8 * 3))
        img.header.stamp.sec = int(t)
        img.header.stamp.nanosec = int((t % 1) * 1e9)
        img.header.frame_id = "cam_%d" % i
        return img

    def execute(self):
        payload_mode = self.params.get("payload_mode", "valid")
        count = int(self.params.get("count", 5))
        output_file = self.params.get("output_file", "/tmp/r2r_typed_producer.json")

        print(f"[TypedProducer] mode={payload_mode} count={count}", flush=True)

        out = self.get_output_stream("0")
        if not out:
            return self.create_result(False, "无法获取输出流 0")

        sent = 0
        error = None
        try:
            for i in range(count):
                if r2r.is_cancelled():
                    break
                if payload_mode == "valid":
                    data = self._make_valid_image(i)
                elif payload_mode == "invalid":
                    # Illegal: Without Image required fields, they should be written to end-check and stopped and dropped abnormalities
                    data = {"garbage": i}
                else:  # Custom / Any
                    data = ("任意自定义数据 #%d \x00\x01" % i).encode("utf-8")

                # write() enforces the verification of illegal or abnormal ports that state their binding format.
                out.write(data)
                sent += 1
                time.sleep(0.02)
        except Exception as e:
            # Releasing after recording: allowing this step FAILED (direct evidence of validity)
            error = str(e)
            print(f"[TypedProducer] write 抛异常（校验拦截）: {error}", flush=True)
            self._dump(output_file, payload_mode, sent, error)
            raise
        finally:
            out.close()

        self._dump(output_file, payload_mode, sent, error)
        print(f"[TypedProducer] 发送 {sent} 条完成", flush=True)
        return self.create_result(True, f"sent {sent} ({payload_mode})")

    def _dump(self, output_file, mode, sent, error):
        try:
            with open(output_file, "w") as f:
                json.dump({
                    "mode": mode,
                    "sent": sent,
                    "error": error,
                    "pid": os.getpid(),
                }, f, indent=2)
        except Exception:
            pass


# Worker Gender-compatible Names
UserPrimitive = R2R_Test_TypedProducer
