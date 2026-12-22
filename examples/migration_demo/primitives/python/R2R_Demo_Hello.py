"""R2R Primitive: R2R.Demo.Hello (Default Environment . Pure Standard Bank)

Migration demonstration 1: Run in the default environment of distribution packages (no target Python required) using only the Python standard library.
Print "hostname + current time + environment tag" as a running fingerprint at the time of execution - once you move to the target machine, you will be able to use it as a working fingerprint.
When the host name in the log changes and the time is right, you can confirm that "the new machine is really running."
"""
import os
import socket
import platform
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Demo.Hello",
    cost=0.1,
    spec={
        "summary": "默认环境自检：打印主机/Python/时间指纹（纯标准库）",
        "args": [
            {"name": "who", "type": "string", "default": "world",
             "summary": "打招呼对象"},
        ],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
    },
)
class R2R_Demo_Hello(R2RPrimitiveBase):
    def execute(self):
        who = self.params.get("who", "world")
        host = socket.gethostname()
        pyver = platform.python_version()
        ts = self.time_s()  # Cluster alignment time

        # Fingerprints: The migration changes with the target machine, and is a direct proof that the new machine is actually running.
        self.logger.info(f"[Hello] 你好, {who}!")
        self.logger.info(f"[Hello] 主机名 = {host}")
        self.logger.info(f"[Hello] Python = {pyver}（默认环境=分发包自带解释器）")
        self.logger.info(f"[Hello] PID = {os.getpid()}  时间 = {ts:.3f}")

        return self.create_result(
            True, f"默认环境 OK @ {host} / py{pyver} / hello {who}")


UserPrimitive = R2R_Demo_Hello
