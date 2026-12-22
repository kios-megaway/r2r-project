"""Register a simulated drink order; no physical dispensing or movement."""
import uuid
import json
from r2r.msg import message_class
import r2r


@r2r.primitive(
    name="R2R.Demo.ReceptionOrder", version="0.1.0", author="R2R",
    spec={
        "summary": "登记饮品订单，返回模拟订单回执，不控制真实设备",
        "args": [], "inputs": [], "outputs": [{"name": "receipts", "method": "stream", "type": "r2r_msgs/msg/Json"}], "waits": [], "emits": [],
        "request_schema": {
            "type": "object",
            "properties": {
                "beverage": {
                    "type": "string", "enum": ["water", "coffee"],
                    "description": "饮品种类：water 为水，coffee 为咖啡",
                },
                "quantity": {
                    "type": "integer", "minimum": 1, "maximum": 3,
                    "default": 1, "description": "饮品数量，单位：杯；未指定时为一杯",
                },
            },
            "required": ["beverage"], "additionalProperties": False,
        },
        "result_channels": [{"name": "receipt", "type": "object"}],
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex

    def serve(self, request, context):
        if context.cancelled():
            return context.result({}, success=False, message="订单请求已取消")
        beverage = request["beverage"]
        quantity = request["quantity"]  # The request contract has filled the default.
        receipt = {
            "order_id": uuid.uuid4().hex,
            "beverage": beverage,
            "quantity": quantity,
            "state": "MOCK_ACCEPTED",
            "mock": True,
            "load_id": self.load_id,
        }
        output = self.get_output_stream("receipts")
        if output is not None:
            output.write(message_class("r2r_msgs/msg/Json")(json=json.dumps(receipt, ensure_ascii=False)))
        return {"receipt": receipt}
