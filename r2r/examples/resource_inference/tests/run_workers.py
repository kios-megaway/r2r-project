#!/usr/bin/env python3
"""Pack/install Python and C++ examples and execute their real Worker protocols."""
import argparse
import json
import os
from pathlib import Path
import select
import shutil
import struct
import subprocess
import tempfile
import time

EXAMPLE = Path(__file__).resolve().parents[1]
PY_ID = "R2R.Example.ResourceInference__demo"
CPP_ID = "R2R.Example.NativeResourceInference__demo"


class Worker:
    def __init__(self, executable, directory, primitive, environment, log):
        incoming, self.write_fd = os.pipe()
        self.read_fd, outgoing = os.pipe()
        self.primitive = primitive
        self.process = subprocess.Popen([str(executable), "--in-fd", str(incoming),
            "--out-fd", str(outgoing), "--worker-id", "0", "--script-dir", str(directory)],
            env=environment, pass_fds=(incoming, outgoing), stdout=log, stderr=log)
        os.close(incoming)
        os.close(outgoing)

    def exact(self, size):
        data = bytearray()
        deadline = time.monotonic() + 20
        while len(data) < size:
            if not select.select([self.read_fd], [], [], max(0, deadline - time.monotonic()))[0]:
                raise TimeoutError("Worker response timed out")
            chunk = os.read(self.read_fd, size - len(data))
            if not chunk:
                raise EOFError("Worker exited")
            data.extend(chunk)
        return bytes(data)

    def call(self, model="general", *, budget=5, kind="execute"):
        request = {"request": kind, "primitive_id": self.primitive,
            "init_config": {"max_entries": 3, "budget": budget},
            "params_json": json.dumps({"model": model, "episode_id": "worker-episode", "feature": 0.4})}
        data = json.dumps(request).encode()
        packet = struct.pack("!III", 0x52325250, len(data), 0) + data
        while packet:
            packet = packet[os.write(self.write_fd, packet):]
        magic, size, count = struct.unpack("!III", self.exact(12))
        assert magic == 0x52325250 and count == 0
        return json.loads(self.exact(size))

    def close(self):
        os.close(self.write_fd)
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        os.close(self.read_fd)


def main(args):
    build = Path(args.build).resolve()
    environment = dict(os.environ, LD_LIBRARY_PATH=str(build / "lib") + ":" + os.environ.get("LD_LIBRARY_PATH", ""))
    if args.python_home:
        environment["PYTHONHOME"] = args.python_home
    for key in ("PYTHONPATH", "R2R_CPP_SDK", "R2R_PYTHON_RUNTIME_DIR", "R2R_PY_MODULE_DIR"):
        environment.pop(key, None)
    environment["R2R_ZENOH_CONFIG"] = json.dumps({"mode": "peer", "scouting": {"multicast": {"enabled": False}, "delay": 0}})
    with tempfile.TemporaryDirectory(prefix="r2r-resources-e2e-") as temporary:
        root = Path(temporary)
        with (root / "test.log").open("w+") as log:
            def run(*command):
                subprocess.run([str(arg) for arg in command], env=environment,
                               stdout=log, stderr=log, timeout=90, check=True)
            try:
                sdk = root / "detached-sdk"
                shutil.copytree(build / "sdk", sdk)
                cli = build / "bin/r2r_cli"
                native_source = root / "native-source"
                shutil.copytree(EXAMPLE / "native", native_source)
                run(cli, "build", native_source, "--sdk", sdk)
                run(cli, "pack", native_source, "--out", root / "native.tar.gz")
                run(cli, "install", root / "native.tar.gz", "--dir", root / "installed-native")
                run(cli, "pack", EXAMPLE / "primitives/python" / PY_ID.replace(".", "_"), "--out", root / "python.tar.gz")
                run(cli, "install", root / "python.tar.gz", "--dir", root / "installed-python")
                for primitive, executable, directory in (
                    (PY_ID, build / "bin/r2r_worker", root / "installed-python"),
                    (CPP_ID, build / "bin/r2r_native_worker", root / "installed-native" / CPP_ID.replace(".", "_")),
                ):
                    worker = Worker(executable, directory, primitive, environment, log)
                    try:
                        def invoke(model="general", budget=5):
                            result = worker.call(model, budget=budget)
                            assert result["success"], result
                            return result["data"]["inference"]
                        a = invoke()
                        b = invoke("precision")
                        again = invoke()
                        assert a["load_id"] == again["load_id"] != b["load_id"]
                        assert again["loads"] == 2 and again["unloads"] == 0
                        assert abs(a["action"] - 0.41) < 1e-9 and abs(b["action"] - 0.11) < 1e-9
                        assert not worker.call("missing")["success"]
                        assert invoke()["load_id"] == a["load_id"]
                        assert worker.call(kind="clear_instances")["success"]
                        cold = invoke()
                        assert cold["loads"] == 1
                        first = invoke(budget=3)
                        invoke("precision", budget=3)
                        returned = invoke(budget=3)
                        assert first["load_id"] != returned["load_id"]
                        assert returned["loads"] == 3 and returned["unloads"] == 2
                        print(primitive + ": build/pack/install, model reuse/switch, failure recovery, cleanup, budget eviction passed")
                    finally:
                        worker.close()
            except BaseException:
                log.flush()
                log.seek(0)
                print(log.read()[-20000:])
                raise


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", required=True)
    parser.add_argument("--python-home", default="")
    main(parser.parse_args())
