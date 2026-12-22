"""Generates blob for the second output port to verify that the multi-upstream scene is read by port name."""
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.BlobPortProducer2",
    cost=0.1,
    spec={
        "summary": "产出带 source_port 的第二个测试 blob（阶段2多上游验证）",
        "args": [
            {"name": "port", "type": "string", "default": "config",
             "summary": "产出 blob 绑定的输出端口名"},
            {"name": "size", "type": "int", "default": 128,
             "summary": "blob 字节数"},
        ],
        "inputs": [],
        "outputs": [
            {"name": "config", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "required": False,
             "summary": "带 source_port 的产出 blob"}
        ],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_BlobPortProducer2(R2RPrimitiveBase):
    def execute(self):
        port = self.params.get("port", "config")
        size = int(self.params.get("size", 128))
        data = bytes([(i * 13) & 0xFF for i in range(size)])
        self.add_return_blob(data, name="port_test_blob2", port=port)
        print(f"[BlobPortProducer2] add_return_blob(port='{port}', size={size})", flush=True)
        r = self.create_result(True, f"produced blob on port '{port}'")
        r.add_data("port", port)
        r.add_data("size", size)
        return r


UserPrimitive = R2R_Test_BlobPortProducer2
