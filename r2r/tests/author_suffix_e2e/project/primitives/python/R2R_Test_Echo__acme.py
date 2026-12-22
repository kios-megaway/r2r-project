import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Test.Echo__acme", cost=0.05, version="0.1.0", author="acme", spec={
    "summary": "作者后缀 E2E：写标记文件，记下是哪个实现在跑",
    "args": [], "inputs": [], "outputs": [], "waits": [], "emits": []})
class Echo(R2RPrimitiveBase):
    def execute(self):
        with open("/tmp/r2r_author_e2e.log", "a") as f:
            f.write("acme\n")
        return self.create_result(True, "acme")

UserPrimitive = Echo
