"""Generates the blob that binds the output port name to verify that the source_port is consistent after transtask."""
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.BlobPortProducer",
    cost=0.1,
    spec={
        "summary": "产出带 source_port 的测试 blob（阶段1验证）",
        "args": [
            {"name": "port", "type": "string", "default": "model",
             "summary": "产出 blob 绑定的输出端口名"},
            {"name": "size", "type": "int", "default": 64,
             "summary": "blob 字节数"},
        ],
        "inputs": [],
        "outputs": [
            {"name": "model", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "required": False,
             "summary": "带 source_port 的产出 blob"}
        ],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_BlobPortProducer(R2RPrimitiveBase):
    def execute(self):
        port = self.params.get("port", "model")
        size = int(self.params.get("size", 64))
        data = bytes([(i * 7) & 0xFF for i in range(size)])

        # Key: bind blob to the output port name
        self.add_return_blob(data, name="port_test_blob", port=port)
        print(f"[BlobPortProducer] add_return_blob(port='{port}', size={size})", flush=True)

        r = self.create_result(True, f"produced blob on port '{port}'")
        r.add_data("port", port)
        r.add_data("size", size)
        return r


UserPrimitive = R2R_Test_BlobPortProducer
