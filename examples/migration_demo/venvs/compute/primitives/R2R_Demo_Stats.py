"""R2R Primitive: R2R.Demo.Stats (named environment compute with third-party package numpy)

Migration demonstration 2: Reliance on numpy, running in the name environment compute (Python 3.11). This is the core of the migration test --
numpy is not in the standard library, only if it's packed with a wheel for numpy, import-end offline reconstruction venv.
The whole chain is set up, and the primitive can run. If the migration results, it proves that third-party dependence has been completely displaced.

Put it under venvs/comput/primitives/, spec declare environment= "compute", daemon accordingly.
The path to py3.11 works (the worker's sys.path points to the site-packages of the compute environment).
"""
import socket
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Demo.Stats",
    cost=0.2,
    spec={
        "summary": "对一组数算均值/标准差（用 numpy，验证第三方包随工程迁移）",
        "environment": "compute",           # compute (py3.11 + numpy)
        "args": [
            {"name": "values", "type": "array", "default": [1, 2, 3, 4, 5],
             "summary": "要统计的一组数"},
        ],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
    },
)
class R2R_Demo_Stats(R2RPrimitiveBase):
    def execute(self):
        import numpy as np  # Third-party package: ImportError line when relocation is incomplete

        values = self.params.get("values", [1, 2, 3, 4, 5])
        arr = np.array(values, dtype=float)
        mean = float(arr.mean())
        std = float(arr.std())
        host = socket.gethostname()

        self.logger.info(f"[Stats] 主机名 = {host}  numpy = {np.__version__}")
        self.logger.info(f"[Stats] 输入 {values}")
        self.logger.info(f"[Stats] 均值 = {mean:.4f}  标准差 = {std:.4f}")

        return self.create_result(
            True, f"命名环境 OK @ {host} / numpy {np.__version__} / mean={mean:.4f} std={std:.4f}")


UserPrimitive = R2R_Demo_Stats
