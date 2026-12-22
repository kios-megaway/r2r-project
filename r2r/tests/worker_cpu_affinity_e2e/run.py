#!/usr/bin/env python3
"""Isolated daemon E2E: named/dynamic plans, warmup, preload, cached threads and rejection."""
import argparse
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import uuid

PRIMITIVE = '''
import json, os, uuid
from concurrent.futures import ThreadPoolExecutor
import r2r
from r2r import R2RPrimitiveBase
@r2r.primitive(name="R2R.Test.CpuAffinity", version="1.0.0", author="R2R Tests", cost=0.01, spec={
    "summary":"CPU policy integration probe",
    "args": [{"name":"report","type":"string","required":True}],
    "inputs":[],"outputs":[],"emits":[],"waits":[]})
class UserPrimitive(R2RPrimitiveBase):
    def init(self, config):
        self.load_id = uuid.uuid4().hex
        self.init_mask = sorted(os.sched_getaffinity(0))
        self.pool = ThreadPoolExecutor(max_workers=1)
        self.init_background = self.pool.submit(lambda:sorted(os.sched_getaffinity(0))).result()
    def execute(self):
        data = {"pid":os.getpid(),"load_id":self.load_id,"init":self.init_mask,
            "init_background":self.init_background,"owner":sorted(os.sched_getaffinity(0)),
            "background":self.pool.submit(lambda:sorted(os.sched_getaffinity(0))).result()}
        with open(self.params["report"],"w") as out:
            json.dump(data,out)
        return {"success":True,"data":data}
    def cleanup(self):
        self.pool.shutdown()
'''


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait(check, seconds=20):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        result = check()
        if result:
            return result
        time.sleep(.05)
    raise TimeoutError("condition not met")


def main(args):
    daemon = Path(args.daemon).resolve()
    with tempfile.TemporaryDirectory(prefix="r2r-cpu-e2e-") as temp:
        root = Path(temp)
        primitive = root / "primitives"
        primitive.mkdir()
        (primitive / "R2R_Test_CpuAffinity.py").write_text(PRIMITIVE, encoding="utf-8")
        sock_path = root / "daemon.sock"
        allowed = sorted(os.sched_getaffinity(0))[:2]
        def step(sid, cpus=None, preload=False, after=None):
            result = {"step_id":sid,"action":"R2R.Test.CpuAffinity","params":{"report":str(root / (sid+".json"))}}
            if cpus is not None:
                result["cpu_cores"] = cpus
            if preload:
                result["preload"] = {"name":sid}
            if after:
                result["depends_on"] = after
            return result
        named = {"id":"cpu_named","type":"graph","steps":[step("named", [allowed[-1]], True)]}
        invalid = {"id":"cpu_invalid","type":"graph","steps":[step("invalid", "0-3")]}
        (root / "tasks.json").write_text(json.dumps({"tasks":[named,invalid]}))
        manifest = {"uuid":"cpu_e2e_"+uuid.uuid4().hex,"morphology":{"type":"Generic"},"capabilities":[{
            "id":"R2R.Test.CpuAffinity","implementations":[{"name":"python","driver":"python",
                "profiles":[{"name":"default","quality":1.0,"costs":{"latency":.01,"energy":0,"compute":.01}}]}]}]}
        (root / "manifest.json").write_text(json.dumps(manifest))
        config = {'security': {'local_auth': False}, "node":{"manifest_path":"manifest.json","log_level":"info"},
            "network":{"interface_ip":"127.0.0.1","zenoh":{"mode":"peer","connect":[],"listen_port":free_port()},
                       "visualization":{"port":free_port()}},
            "tasks":{"config_path":"tasks.json","journal_dir":str(root / "sessions")},
            "extensions":{"python_primitive_dir":str(primitive),"worker_pool_size":1,"worker_pool_min":1,"worker_pool_max":1},
            "collaboration":{"bidding_window_ms":100,"silent_threshold":0,"safety":{"min_battery_soc":0}},
            "time_sync":{"enabled":False},"daemon":{"socket_path":str(sock_path)}}
        (root / "node.json").write_text(json.dumps(config))
        env = dict(os.environ, R2R_STATE_FILE=str(root/"state.json"), XDG_STATE_HOME=str(root/"state"),
            XDG_CONFIG_HOME=str(root/"config"), R2R_WEBSOCKET_HOST="127.0.0.1")
        for key in ("R2R_DAEMON_TOKEN","R2R_PROCESS_POOL_SIZE","R2R_WORKER_COUNT","R2R_WORKER_BIN"):
            env.pop(key, None)
        if args.python_home:
            env["PYTHONHOME"] = args.python_home
        env["LD_LIBRARY_PATH"] = str(daemon.parent.parent/"lib") + ":" + env.get("LD_LIBRARY_PATH", "")
        log = (root/"daemon.log").open("w+")
        inherited = os.sched_getaffinity(0)
        try:
            os.sched_setaffinity(0, allowed)
            process = subprocess.Popen([str(daemon),str(root/"node.json")],env=env,stdout=log,stderr=log)
        finally:
            os.sched_setaffinity(0, inherited)
        def call(command, params=None):
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(15)
                sock.connect(str(sock_path))
                payload = json.dumps({"command":command,"params":params or {}}).encode()
                sock.sendall(struct.pack("!I",len(payload))+payload)
                def read(size):
                    data = b""
                    while len(data) < size:
                        chunk = sock.recv(size-len(data))
                        if not chunk:
                            raise EOFError(command)
                        data += chunk
                    return data
                return json.loads(read(struct.unpack("!I",read(4))[0]))
        def success(command, params=None):
            result = call(command,params)
            assert result["success"], result
            return result.get("data",{})
        def sessions():
            return success("list_sessions",{"limit":100}).get("sessions",[])
        def finish(before):
            def terminal():
                new = [s for s in sessions() if s["session_id"] not in before]
                done = [s for s in new if s["status"] not in ("RUNNING","PENDING","ACCEPTED","BIDDING")]
                return done[0] if done else None
            result = wait(terminal)
            assert result["status"] == "COMPLETED", result
        def report(sid):
            data = json.loads((root/(sid+".json")).read_text())
            for thread in Path("/proc/%d/task"%data["pid"]).iterdir():
                try:
                    assert sorted(os.sched_getaffinity(int(thread.name))) == allowed
                except ProcessLookupError:
                    pass
            return data
        try:
            wait(lambda:sock_path.exists())
            good = {"steps":[step("ready")]}
            wait(lambda:success("validate_plan",{"plan":good}).get("valid"))
            validation = success("validate_plan",{"plan":invalid})
            assert not validation["valid"] and any(i["code"]=="invalid-cpu-affinity" for i in validation["issues"])
            rejected = call("execute_task",{"task_name":"cpu_invalid"})
            assert not rejected["success"], rejected
            assert not (root/"invalid.json").exists()
            before = {s["session_id"] for s in sessions()}
            plan = {"type":"graph","steps":[step("first",[allowed[0]],True),
                step("second",[allowed[-1]],after="first"),step("third",after="second")]}
            success("inject_plan",{"plan":plan})
            monitor = success("resource_snapshot")
            assert monitor["schema_version"] == "r2r.runtime.resources.v1", monitor
            assert monitor["daemon"]["resources"]["available"] is True, monitor
            assert all("resources" in worker for worker in monitor["workers"]), monitor
            finish(before)
            reports = [report(sid) for sid in ("first","second","third")]
            assert len({r["load_id"] for r in reports}) == 1, reports
            for result, mask in zip(reports,([allowed[0]],[allowed[-1]],allowed)):
                assert result["owner"] == mask and result["background"] == mask, reports
                assert result["init"] == [allowed[0]] and result["init_background"] == [allowed[0]], reports
            success("warmup_task",{"task_name":"cpu_named"})
            before = {s["session_id"] for s in sessions()}
            success("execute_task",{"task_name":"cpu_named"})
            finish(before)
            result = report("named")
            assert all(result[k]==[allowed[-1]] for k in ("init","init_background","owner","background")), result
            print("PASS: daemon validation, named rejection, dynamic preload, cached-thread mask switching, restoration, warmup and named execution")
        except BaseException:
            log.flush()
            log.seek(0)
            print(log.read()[-16000:])
            raise
        finally:
            process.terminate()
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=3)
            log.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--daemon",required=True)
    parser.add_argument("--python-home")
    main(parser.parse_args())
