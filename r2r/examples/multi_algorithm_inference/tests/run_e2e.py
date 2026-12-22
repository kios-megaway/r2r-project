#!/usr/bin/env python3
"""Pack/install round trip and real daemon/Worker calls, isolated from the user's node.

Run from any directory. Requires built R2R binaries and the client websockets dependency.
"""
import argparse
import asyncio
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

EXAMPLE = Path(__file__).resolve().parents[1]
R2R_ROOT = EXAMPLE.parents[1]
sys.path.insert(0, str(EXAMPLE))
from client import DaemonError, InferenceClient


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


async def exercise(url, token=None):
    async with InferenceClient(url, token=token) as client:
        session_id = await client.start()
        try:
            await client.wait_ready(session_id)

            async def invoke(request_id, payload):
                await client.submit(session_id, request_id, payload)
                return await client.wait_result(session_id, request_id)

            initial = await invoke("list_initial", {"action": "list_algorithms"})
            assert len(initial["algorithms"]) == 3
            assert all(item["inference_count"] == 0 for item in initial["algorithms"])
            payload = {"action": "infer", "algorithm_ids": ["vibration", "temperature", "pressure"],
                       "observation": {"schema_version": "r2r.features.v1", "features": {
                           "vibration_rms": 4.2, "temperature_c": 79.0, "pressure_bar": 5.1}},
                       "metadata": {"sample_id": "sample_e2e"}}
            first = await invoke("infer_first", payload)
            assert first["ok"] and first["algorithm_count"] == 3 and first["anomaly_count"] == 2
            assert [item["anomaly"] for item in first["results"]] == [True, True, False]
            assert all(item["evidence"]["sample_id"] == "sample_e2e" for item in first["results"])
            assert first["runtime"]["load_id"] == initial["runtime"]["load_id"]
            # Same request ID + same payload must replay, not execute again.
            replay = await invoke("infer_first", payload)
            assert replay == first
            try:
                conflict = await client.call("submit_goal", {"session_id": session_id,
                    "request_id": "infer_first", "payload": {"action": "list_algorithms"}})
            except DaemonError as error:
                # The public envelope translates accepted=false into a command error.
                assert str(error) == "submit_goal: goal response", str(error)
            else:
                assert not conflict["accepted"]
            bad = await invoke("invalid_input", {"algorithm_ids": ["unknown"]})
            assert bad["ok"] is False and bad["error"]["code"] == "INVALID_INPUT"
            selected = await invoke("infer_selected", dict(payload, algorithm_ids=["pressure"]))
            assert selected["algorithm_count"] == 1 and selected["anomaly_count"] == 0
            final = await invoke("list_final", {"action": "list_algorithms"})
            counts = {item["id"]: item["inference_count"] for item in final["algorithms"]}
            assert counts == {"vibration": 1, "temperature": 1, "pressure": 2}, counts
            assert final["runtime"]["load_id"] == first["runtime"]["load_id"]
            assert final["runtime"]["worker_pid"] == first["runtime"]["worker_pid"]
            assert final["runtime"]["load_count"] == 1
            return {"checks": ["pack/install", "READY", "all/subset inference", "correlated result read",
                                "duplicate replay", "request conflict", "invalid input then reuse",
                                "model reuse", "session cancellation"],
                    "sample_result": first, "final_counts": counts}
        finally:
            await client.stop(session_id)


async def run(args):
    build = args.build.resolve()
    cli = build / "bin/r2r_cli"
    daemon_bin = build / "bin/r2r_daemon"
    if not cli.is_file() or not daemon_bin.is_file():
        raise RuntimeError("build R2R first: %s/bin/r2r_cli and r2r_daemon are required" % build)
    with tempfile.TemporaryDirectory(prefix="r2r-inference-e2e-") as temp:
        root = Path(temp)
        archive = root / "R2R_Perception_Inference.tar.gz"
        subprocess.run([str(cli), "pack", str(EXAMPLE / "primitives/python/R2R_Perception_Inference"),
                        "--out", str(archive)], check=True)
        installed = root / "primitives"
        installed.mkdir()
        subprocess.run([str(cli), "install", str(archive), "--dir", str(installed)], check=True)
        ws_port, zenoh_port = free_port(), free_port()
        config = {
            "node": {"manifest_path": str(EXAMPLE / "config/manifest.yaml")},
            "network": {"interface_ip": "127.0.0.1", "visualization": {"port": ws_port},
                        "zenoh": {"mode": "peer", "connect": [], "listen_port": zenoh_port}},
            "tasks": {"config_path": str(EXAMPLE / "config/tasks.yaml"), "journal_dir": str(root / "sessions")},
            "extensions": {"python_primitive_dir": str(installed), "worker_pool_size": 2,
                           "worker_pool_min": 2, "worker_pool_max": 2},
            "collaboration": {"bidding_window_ms": 100, "silent_threshold": 0,
                              "safety": {"min_battery_soc": 0}},
            "time_sync": {"enabled": False}, "daemon": {"socket_path": str(root / "daemon.sock")},
        }
        config_path = root / "node.yaml"
        config_path.write_text(json.dumps(config), encoding="utf-8")
        env = dict(os.environ, R2R_STATE_FILE=str(root / "current.json"),
                   XDG_CONFIG_HOME=str(root / "config"), XDG_STATE_HOME=str(root / "state"),
                   R2R_OPERATION_AUDIT_DIR=str(root / "audit"),
                   R2R_ZENOH_ISOLATED="1", R2R_WEBSOCKET_HOST="127.0.0.1")
        for key in ("R2R_DAEMON_TOKEN", "R2R_PROCESS_POOL_SIZE", "R2R_WORKER_COUNT",
                    "R2R_WORKER_BIN", "R2R_WORKER_ZENOH_MODE"):
            env.pop(key, None)
        if args.python_home:
            env["PYTHONHOME"] = args.python_home
        log_path = root / "daemon.log"
        with log_path.open("w+") as log:
            proc = subprocess.Popen([str(daemon_bin), str(config_path)], cwd=str(R2R_ROOT),
                                    env=env, stdout=log, stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic() + 20
                while not (root / "daemon.sock").exists():
                    if proc.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError("isolated daemon did not start")
                    await asyncio.sleep(.1)
                tag = str(root / "daemon.sock").translate(str.maketrans('/@:.', '____'))
                token = (root / "config/r2r" / ("token_" + tag)).read_text()
                result = await exercise("ws://127.0.0.1:%d" % ws_port, token)
                args.report.parent.mkdir(parents=True, exist_ok=True)
                args.report.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
                print("E2E passed:", ", ".join(result["checks"]))
                print("Report:", args.report)
            except BaseException:
                log.flush()
                print(log_path.read_text(encoding="utf-8", errors="replace")[-16000:], file=sys.stderr)
                raise
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=3)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path(os.environ.get("R2R_TEST_BUILD", R2R_ROOT / "build")),
                        help="directory containing the matching Daemon, CLI and Worker build")
    parser.add_argument("--python-home", help="prefix of the CPython distribution matching the built Worker ABI")
    parser.add_argument("--report", type=Path, default=EXAMPLE / "logs/e2e-report.json")
    asyncio.run(run(parser.parse_args()))
