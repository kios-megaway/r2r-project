"""Reads blob and drops the disc by source_port to verify that multiple upstream inputs do not depend on a fixed subscript."""
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.BlobPortConsumer",
    cost=0.1,
    spec={
        "summary": "按 source_port 取 blob 并落盘（阶段2验证）",
        "args": [
            {"name": "marker_file", "type": "string",
             "default": "/tmp/r2r_blob_port_consumer.json",
             "summary": "结果落盘路径"},
            {"name": "expect_port", "type": "string", "default": "model",
             "summary": "按此 source_port 取 blob"},
        ],
        "inputs": [
            {"name": "weights", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "required": False,
             "summary": "上游产出的 blob"}
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_BlobPortConsumer(R2RPrimitiveBase):
    def execute(self):
        marker_file = self.params.get("marker_file", "/tmp/r2r_blob_port_consumer.json")
        expect_port = self.params.get("expect_port", "model")

        n = self.blob_count()

        # By port, not by index
        meta = self.get_blob_meta(port=expect_port)
        data = self.get_blob_data(port=expect_port)

        got_port = (meta or {}).get("port")
        # blob (meta non-empty) has been obtained by expect_port and its port is indeed equivalent to expect_port
        port_hit = (meta is not None and got_port == expect_port and data is not None)

        # Recording of all port distributions of blob to facilitate the identification of multiple upstream scenarios such as 0" where the desired port of " is not a index
        all_ports = []
        for i in range(n):
            mi = self.get_blob_meta(index=i)
            all_ports.append((mi or {}).get("port"))

        result = {
            "blob_count": n,
            "expect_port": expect_port,
            "got_port": got_port,
            "got_size": (len(data) if data is not None else None),
            "port_hit": port_hit,
            "all_ports": all_ports,
        }
        with open(marker_file, "w") as f:
            json.dump(result, f, indent=2)
        print(f"[BlobPortConsumer] blob_count={n} all_ports={all_ports} "
              f"expect={expect_port!r} got={got_port!r} hit={port_hit}", flush=True)

        return self.create_result(
            port_hit,
            f"port-addressing {'OK' if port_hit else 'FAIL'}: "
            f"expect {expect_port!r}, got {got_port!r} among {all_ports}")


UserPrimitive = R2R_Test_BlobPortConsumer
