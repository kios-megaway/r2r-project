"""Position R2R running time (r2r.msg) and Zenoh extension module (r2r_worker_zenoh), add sys.path

r2r_root may be a development tree (r2r/) or release a root directory:
  Development of tree: <root>/r2r_core/python_runtime   + <root>/build/bridge
  Release package: <root>/python_runtime            + <root>/bridge
R2R_BRIDGE_EXT_DIR specifies a separate directory of extended modules.
"""

import os
import sys


class BootstrapError(RuntimeError):
    pass


def setup_paths(r2r_root=None):
    root = r2r_root or os.environ.get("R2R_ROOT", "")
    if not root:
        raise BootstrapError("未指定 R2R 目录：设参数 r2r_root 或环境变量 R2R_ROOT")
    root = os.path.abspath(os.path.expanduser(root))
    runtime = next((p for p in (os.path.join(root, "python_runtime"),
                                os.path.join(root, "r2r_core", "python_runtime"))
                    if os.path.isdir(os.path.join(p, "r2r", "msg"))), None)
    if runtime is None:
        raise BootstrapError("%s 下找不到 R2R python_runtime（r2r/msg）" % root)
    ext_env = os.environ.get("R2R_BRIDGE_EXT_DIR", "")
    ext = next((p for p in (ext_env, os.path.join(root, "bridge"), os.path.join(root, "build", "bridge"))
                if p and os.path.isdir(p)), None)
    if ext is None:
        raise BootstrapError("%s 下找不到 r2r_worker_zenoh 扩展模块（bridge/ 或 build/bridge/）" % root)
    for p in (ext, runtime):
        if p not in sys.path:
            sys.path.insert(0, p)
    return root, runtime, ext
