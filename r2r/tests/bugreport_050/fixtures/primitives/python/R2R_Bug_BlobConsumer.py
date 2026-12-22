"""Take blob from in_a/in_b and verify ssha256. Mode=all with get_blobs(), Mode=port with get_blob(port=...)"""
import hashlib, json, os
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Bug.BlobConsumer",
    cost=0.1,
    spec={
        "summary": "接收两个 blob 并校验",
        "args": [{"name": "mode", "type": "string", "default": "all"}],
        "inputs": [{"name": "in_a", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "summary": "blob a"},
                   {"name": "in_b", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "summary": "blob b"}],
        "outputs": [], "waits": [], "emits": [],
    }, version="0.1.0", author="R2R Team",
)
class R2R_Bug_BlobConsumer(R2RPrimitiveBase):
    def execute(self):
        mode = self.params.get("mode", "all")
        if mode == "port":
            got = {"in_a": self.get_blob(port="in_a"), "in_b": self.get_blob(port="in_b")}
        else:
            got = {f"blob[{i}]": b for i, b in enumerate(self.get_blobs() or [])}
        report = {}
        for k, b in got.items():
            if b is None:
                report[k] = None
                continue
            data = b.get("data") or b""
            tag, _, sha_expect = (b.get("name") or "").partition(":")
            report[k] = {"name_tag": tag, "meta_size": b.get("size"), "len_data": len(data),
                         "sha_ok": hashlib.sha256(data).hexdigest() == sha_expect}
        self.logger.info(f"[consumer mode={mode}] {json.dumps(report, ensure_ascii=False)}")
        os.makedirs("/tmp/r2r_bug", exist_ok=True)
        with open("/tmp/r2r_bug/consumer.json", "w") as f:
            json.dump({"mode": mode, "blobs": report}, f, indent=2, ensure_ascii=False)
        ok = len(report) == 2 and all(v and v["sha_ok"] for v in report.values())
        return self.create_result(ok, json.dumps(report, ensure_ascii=False))

UserPrimitive = R2R_Bug_BlobConsumer
