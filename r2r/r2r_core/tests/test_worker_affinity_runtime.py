"""Exercise real Worker task isolation using its binary pipe protocol (no daemon)."""
import json
import os
from pathlib import Path
import select
import struct
import subprocess
import sys
import tempfile
import time
import unittest

WORKER = os.environ.get("R2R_TEST_WORKER")
HOME = os.environ.get("R2R_TEST_PYTHON_HOME")


@unittest.skipUnless(WORKER, "R2R_TEST_WORKER must name a built Worker")
class WorkerRuntimeTests(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory(prefix="r2r-worker-runtime-")
        root = Path(self.folder.name)
        (root / "Review_Runtime.py").write_text('''
import os
import threading
from concurrent.futures import ThreadPoolExecutor
from r2r import R2RPrimitiveBase
class UserPrimitive(R2RPrimitiveBase):
    def init(self, config):
        self.weights = config.get("weights", "default")
        self.count = 0
        self.stop = threading.Event()
        self.helpers = []
        self.init_affinity = sorted(os.sched_getaffinity(0))
        self.pool = ThreadPoolExecutor(max_workers=1)
        self.init_background_affinity = self.pool.submit(lambda: sorted(os.sched_getaffinity(0))).result()
        if config.get("fail_init"):
            raise RuntimeError("intentional init failure")
    def cleanup(self):
        self.stop.set()
        for helper in self.helpers:
            helper.join(timeout=1)
        self.pool.shutdown()
    def execute(self):
        self.count += 1
        if self.params.get("fail"):
            raise RuntimeError("intentional task failure")
        for _ in range(self.params.get("spawn", 0)):
            ready = threading.Event()
            def hold(ready=ready):
                ready.set()
                self.stop.wait()
            helper = threading.Thread(target=hold)
            helper.start()
            ready.wait()
            self.helpers.append(helper)
        return {"success": True, "message": "probe", "data": {
            "weights": self.weights, "count": self.count,
            "pid": os.getpid(), "affinity": sorted(os.sched_getaffinity(0)),
            "background": self.pool.submit(lambda: sorted(os.sched_getaffinity(0))).result(),
            "helpers": [sorted(os.sched_getaffinity(t.native_id)) for t in self.helpers],
            "init_affinity": self.init_affinity, "init_background": self.init_background_affinity}}
''', encoding="utf-8")
        child_read, self.write_fd = os.pipe()
        self.read_fd, child_write = os.pipe()
        env = dict(os.environ)
        if HOME:
            env["PYTHONHOME"] = HOME
        env.pop("PYTHONPATH", None)
        env["R2R_ZENOH_CONFIG"] = json.dumps({"mode": "peer", "scouting": {
            "multicast": {"enabled": False}, "delay": 0}})
        self.log = (root / "worker.log").open("w+")
        inherited = os.sched_getaffinity(0)
        startup = set(sorted(inherited)[:2])
        try:
            os.sched_setaffinity(0, startup)
            self.worker = subprocess.Popen([WORKER, "--in-fd", str(child_read),
                "--out-fd", str(child_write), "--worker-id", "0", "--script-dir", str(root)],
                env=env, pass_fds=(child_read, child_write), stdout=self.log, stderr=self.log)
        finally:
            os.sched_setaffinity(0, inherited)
            os.close(child_read)
            os.close(child_write)

    def tearDown(self):
        os.close(self.write_fd)
        try:
            self.worker.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.worker.kill()
            self.worker.wait(timeout=3)
        os.close(self.read_fd)
        self.log.close()
        self.folder.cleanup()

    def read_exact(self, size):
        chunks = bytearray()
        end = time.monotonic() + 10
        while len(chunks) < size:
            if not select.select([self.read_fd], [], [], max(0, end - time.monotonic()))[0]:
                self.fail("Worker response timed out")
            chunk = os.read(self.read_fd, size - len(chunks))
            if not chunk:
                self.log.flush()
                self.log.seek(0)
                self.fail("Worker exited: " + self.log.read())
            chunks.extend(chunk)
        return bytes(chunks)

    def call(self, **fields):
        request = {"primitive_id": "Review.Runtime", "params_json": "{}", **fields}
        data = json.dumps(request).encode()
        packet = struct.pack("!III", 0x52325250, len(data), 0) + data
        while packet:
            packet = packet[os.write(self.write_fd, packet):]
        magic, length, blobs = struct.unpack("!III", self.read_exact(12))
        self.assertEqual(magic, 0x52325250)
        self.assertEqual(blobs, 0)
        return json.loads(self.read_exact(length))

    def test_cpu_mask_restored_after_success_failure_and_invalid_request(self):
        baseline = self.call()["data"]["affinity"]
        self.assertTrue(baseline)
        pinned = self.call(cpu_cores=[baseline[0]])
        self.assertTrue(pinned["success"])
        self.assertEqual(pinned["data"]["affinity"], [baseline[0]])
        failed = self.call(cpu_cores=[baseline[0]], params_json='{"fail":true}')
        self.assertFalse(failed["success"])
        self.assertEqual(self.call()["data"]["affinity"], baseline)
        self.assertFalse(self.call(cpu_cores=[100000])["success"])
        self.assertEqual(self.call()["data"]["affinity"], baseline)

    def assert_all_threads(self, expected):
        for path in Path("/proc/%d/task" % self.worker.pid).iterdir():
            try:
                self.assertEqual(sorted(os.sched_getaffinity(int(path.name))), expected, "thread " + path.name)
            except ProcessLookupError:
                pass

    def test_cached_background_threads_follow_each_task_and_restore(self):
        baseline = self.call()["data"]["affinity"]
        for core in baseline:
            pinned = self.call(cpu_cores=[core])
            self.assertTrue(pinned["success"])
            self.assertEqual(pinned["data"]["affinity"], [core])
            self.assertEqual(pinned["data"]["background"], [core])
            self.assert_all_threads(baseline)
        failed = self.call(cpu_cores=[baseline[0]], params_json='{"fail":true}')
        self.assertFalse(failed["success"])
        self.assert_all_threads(baseline)
        unpinned = self.call()["data"]
        self.assertEqual(unpinned["background"], baseline)
        self.assertEqual(unpinned["affinity"], baseline)

    def test_threads_born_during_a_task_restore_and_follow_the_next_policy(self):
        baseline = self.call()["data"]["affinity"]
        born = self.call(cpu_cores=[baseline[0]], params_json='{"spawn":8}')["data"]
        self.assertEqual(born["helpers"], [[baseline[0]]] * 8)
        self.assert_all_threads(baseline)
        next_task = self.call(cpu_cores=[baseline[-1]])["data"]
        self.assertEqual(next_task["helpers"], [[baseline[-1]]] * 8)
        self.assert_all_threads(baseline)
        self.assertEqual(self.call()["data"]["helpers"], [baseline] * 8)

    def test_preload_binds_initializer_and_its_threads_and_restores_on_failure(self):
        baseline = self.call()["data"]["affinity"]
        core = baseline[0]
        self.assertTrue(self.call(request="preload", cpu_cores=[core], init_config={"weights": "pinned"})["success"])
        self.assert_all_threads(baseline)
        reused = self.call(cpu_cores=[baseline[-1]])["data"]
        self.assertEqual(reused["init_affinity"], [core])
        self.assertEqual(reused["init_background"], [core])
        self.assertEqual(reused["background"], [baseline[-1]])
        failed = self.call(request="preload", cpu_cores=[core], init_config={"fail_init": True})
        self.assertFalse(failed["success"])
        self.assert_all_threads(baseline)
        self.assertTrue(self.call()["success"])

    def test_cpu_fields_strictly_reject_malformed_values_without_poisoning_worker(self):
        baseline = self.call()["data"]["affinity"]
        for field in ("cpu_cores", "cpu_exclude"):
            for value in ("0-3", None, True, [True], [0.5], [-1], [1024], [0, 0], [2**64 - 1]):
                with self.subTest(field=field, value=value):
                    self.assertFalse(self.call(**{field: value})["success"])
                    self.assert_all_threads(baseline)
        self.assertFalse(self.call(request="preload", cpu_cores="0-3")["success"])
        self.assertTrue(self.call()["success"])

    def test_exclusion_empty_policy_precedence_and_startup_allocation(self):
        baseline = self.call()["data"]["affinity"]
        self.assertFalse(self.call(cpu_exclude=baseline)["success"])
        self.assertEqual(self.call(cpu_cores=[], cpu_exclude=[])["data"]["background"], baseline)
        both = self.call(cpu_cores=[baseline[0]], cpu_exclude=baseline)
        self.assertTrue(both["success"])
        self.assertEqual(both["data"]["background"], [baseline[0]])
        if len(baseline) > 1:
            excluded = self.call(cpu_exclude=[baseline[0]])["data"]
            self.assertEqual(excluded["affinity"], baseline[1:])
            self.assertEqual(excluded["background"], baseline[1:])
        outside = set(os.sched_getaffinity(0)) - set(baseline)
        if outside:
            self.assertFalse(self.call(cpu_cores=[min(outside)])["success"])
            self.assertFalse(self.call(cpu_cores=[baseline[0], min(outside)])["success"])
        self.assert_all_threads(baseline)

    def test_preload_reuse_then_configuration_change(self):
        self.assertTrue(self.call(request="preload", init_config={"weights": "A"})["success"])
        first = self.call()
        second = self.call()
        self.assertEqual(first["data"]["weights"], "A")
        self.assertEqual(second["data"]["count"], 2)
        changed = self.call(init_config={"weights": "B"})
        self.assertTrue(changed["success"])
        self.assertEqual(changed["data"]["weights"], "B")
        self.assertEqual(changed["data"]["count"], 1)
        self.assertEqual(changed["data"]["pid"], first["data"]["pid"])


if __name__ == "__main__":
    unittest.main()
