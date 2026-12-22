"""Use __blob_routes to map the primitive input port to the upstream output port and to read the corresponding blob."""
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.BlobPortConsumer3",
    cost=0.1,
    spec={
        "summary": "用自己的输入端口名取 blob（阶段3验证，端口翻译）",
        "args": [
            {"name": "marker_file", "type": "string",
             "default": "/tmp/r2r_blob_port3.json",
             "summary": "结果落盘路径"},
            {"name": "input_port", "type": "string", "default": "weights",
             "summary": "本原语的输入端口名（用它取 blob）"},
            {"name": "expect_source_port", "type": "string", "default": "config",
             "summary": "翻译后应命中的上游 source_port（判据）"},
        ],
        "inputs": [
            {"name": "weights", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "required": False,
             "summary": "输入端口，经路由表映射到上游某输出端口"}
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_BlobPortConsumer3(R2RPrimitiveBase):
    def execute(self):
        marker_file = self.params.get("marker_file", "/tmp/r2r_blob_port3.json")
        input_port = self.params.get("input_port", "weights")
        expect_source_port = self.params.get("expect_source_port", "config")

        n = self.blob_count()
        routes = getattr(self, "_blob_routes", {})

        # Based on its own input port name (internal route chart translated into upstream output port)
        meta = self.get_blob_meta(port=input_port)
        data = self.get_blob_data(port=input_port)

        got_source_port = (meta or {}).get("port")
        # Impact: weights obtained blob with input port name and did hit expect_source_port after translation
        hit = (meta is not None and data is not None
               and got_source_port == expect_source_port)

        all_ports = [(self.get_blob_meta(index=i) or {}).get("port") for i in range(n)]

        result = {
            "blob_count": n,
            "input_port": input_port,
            "blob_routes": routes,
            "expect_source_port": expect_source_port,
            "got_source_port": got_source_port,
            "got_size": (len(data) if data is not None else None),
            "translate_hit": hit,
            "all_ports": all_ports,
        }
        with open(marker_file, "w") as f:
            json.dump(result, f, indent=2)
        print(f"[BlobPortConsumer3] input_port={input_port!r} routes={routes} "
              f"got_source_port={got_source_port!r} expect={expect_source_port!r} "
              f"hit={hit} all_ports={all_ports}", flush=True)

        return self.create_result(
            hit,
            f"port-translate {'OK' if hit else 'FAIL'}: input '{input_port}' -> "
            f"source '{got_source_port}', expect '{expect_source_port}'")


UserPrimitive = R2R_Test_BlobPortConsumer3
