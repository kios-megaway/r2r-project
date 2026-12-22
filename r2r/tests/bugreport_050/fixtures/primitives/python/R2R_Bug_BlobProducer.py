"""Output size byte certainty data bound to the output port out; blob name = "<tag>:<sha256>" """
import hashlib, random
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(
    name="R2R.Bug.BlobProducer",
    cost=0.1,
    spec={
        "summary": "产出确定性 blob 到端口 out",
        "args": [{"name": "size", "type": "int", "default": 65536},
                 {"name": "tag", "type": "string", "default": "p"}],
        "inputs": [],
        "outputs": [{"name": "out", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "summary": "blob"}],
        "waits": [], "emits": [],
    }, version="0.1.0", author="R2R Team",
)
class R2R_Bug_BlobProducer(R2RPrimitiveBase):
    def execute(self):
        size = int(self.params.get("size", 65536))
        tag = str(self.params.get("tag", "p"))
        data = random.Random(tag).getrandbits(8 * size).to_bytes(size, "little")
        sha = hashlib.sha256(data).hexdigest()
        ok = self.add_return_blob(data, name=f"{tag}:{sha}", port="out")
        self.logger.info(f"[{tag}] add_return_blob size={size} sha={sha[:16]} ok={ok}")
        return self.create_result(True, f"produced {size} bytes")

UserPrimitive = R2R_Bug_BlobProducer
