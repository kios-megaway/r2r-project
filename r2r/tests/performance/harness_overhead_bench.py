#!/usr/bin/env python3
"""Experiment H3 (Fig. 7c): Runtime orchestration & Harness control-plane latency breakdown.

Measures four end-to-end paths under real r2r_daemon + worker pinned to CPU affinity [4,6,8,10]
using CLOCK_MONOTONIC / perf_counter_ns (with R2R_HARNESS_TIMING=1):
  1. cold_first_task        : Fresh daemon first task (Worker spawn & init + admission + exec + observe)
  2. warm_reuse_polling     : Reused warm worker with 5 ms list_sessions polling (reproduces task-startup.json)
  3. warm_reuse_event       : Reused warm worker with WebSocket task_update push (eliminates 5 ms polling floor)
  4. harness_admission_guard: Complete live v2 arbitration control path (no-LLM network RTT), broken into:
                              (i) Event ingress & dedup
                              (ii) Context snapshot X_i & B_i freeze
                              (iii) Schema nu_{Q_p} & freshness tuple b_s check
                              (iv) Journal commit & dispatch (with k_i attribution)
"""
from __future__ import annotations

import argparse
import asyncio
import datetime as dt
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import uuid

import websockets

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python_sdk"))


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def git_commit(repo: Path) -> str:
    try:
        return subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
    except Exception:
        return "unknown"


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    xs = sorted(values)
    if len(xs) == 1:
        return xs[0]
    k = (len(xs) - 1) * (p / 100.0)
    lo = math.floor(k)
    hi = math.ceil(k)
    if lo == hi:
        return xs[lo]
    return xs[lo] * (hi - k) + xs[hi] * (k - lo)


def summarize_series(values: list[float]) -> dict:
    if not values:
        return {"n": 0, "p50": 0.0, "p95": 0.0, "p99": 0.0, "mean": 0.0, "min": 0.0, "max": 0.0}
    return {
        "n": len(values),
        "p50": round(percentile(values, 50), 4),
        "p95": round(percentile(values, 95), 4),
        "p99": round(percentile(values, 99), 4),
        "mean": round(statistics.fmean(values), 4),
        "min": round(min(values), 4),
        "max": round(max(values), 4),
    }


def rpc(sock_path: Path, command: str, params: dict | None = None, timeout: float = 15.0) -> dict:
    payload = json.dumps({"command": command, "params": params or {}}).encode()
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(timeout)
        sock.connect(str(sock_path))
        sock.sendall(struct.pack("!I", len(payload)) + payload)
        def read_exact(n: int) -> bytes:
            buf = bytearray()
            while len(buf) < n:
                part = sock.recv(n - len(buf))
                if not part:
                    raise EOFError(command)
                buf.extend(part)
            return bytes(buf)
        resp = json.loads(read_exact(struct.unpack("!I", read_exact(4))[0]))
    if not resp.get("success"):
        raise RuntimeError(f"{command} failed: {resp}")
    return resp.get("data") or {}


def await_cond(fn, timeout: float = 30.0, interval: float = 0.005):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        try:
            v = fn()
            if v:
                return v
        except (OSError, ConnectionError):
            pass
        time.sleep(interval)
    raise TimeoutError(f"Condition not met within {timeout}s")


STARTUP_PRIMITIVE = r'''import os
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name='R2R.Test.H3Probe', version='1.0.0', author='benchmark', spec={
    'summary': 'H3 minimal startup probe',
    'waits': [], 'emits': [], 'args': [], 'inputs': [], 'outputs': []})
class UserPrimitive(R2RPrimitiveBase):
    def execute(self):
        return {'success': True, 'data': {'pid': os.getpid()}}
'''

NO_LLM_ARBITER_PRIMITIVE = r'''"""Zero-network-RTT local v2 arbitrator for measuring pure Harness control-plane overhead."""
import r2r

@r2r.primitive(name='R2R.Test.H3FastArbiter', version='1.0.0', author='benchmark', spec={
    'summary': 'H3 zero-RTT local v2 arbitrator',
    'arbitration_protocol': 'r2r.arbitration.v2',
    'args': [], 'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def arbitrate(self, event, context):
        if event.get('source') == '__lifecycle':
            return {'decision': {'kind': 'wait', 'reason': 'no_change'}}
        text = str(event.get('data', {}).get('text', ''))
        if text == 'noop':
            return {'decision': {'kind': 'wait', 'reason': 'no_change'}}
        if text.startswith('drink:'):
            bev = text.split(':', 1)[1]
            return {
                'decision': {'kind': 'intent', 'intent': 'drink', 'slots': {'beverage': bev, 'count': 1}}
            }
        return {'decision': {'kind': 'wait', 'reason': 'no_change'}}
'''

FAST_SERVICE_PRIMITIVE = r'''import os
import r2r

@r2r.primitive(name='R2R.Test.H3FastService', version='1.0.0', author='benchmark', spec={
    'summary': 'H3 minimal resident service',
    'args': [], 'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        data = {'ready': True, 'op': request.get('operation', 'ok'), 'slots': request.get('slots', {})}
        if context.device_grants:
            data.update(context.stopped(evidence={'ok': True}))
        return data
'''


def start_daemon(
    build_dir: Path,
    root: Path,
    primitives: dict[str, str],
    affinity: list[int],
    python_home: str,
    worker_pool_size: int = 1,
    timing: bool = True,
) -> tuple[subprocess.Popen, Path, int, object]:
    prim_dir = root / "primitives"
    prim_dir.mkdir(exist_ok=True)
    cap_ids = []
    for fname, code in primitives.items():
        (prim_dir / fname).write_text(code, encoding="utf-8")
        cap_ids.append(Path(fname).stem.replace("_", "."))
    manifest = {
        "uuid": "h3_" + uuid.uuid4().hex,
        "morphology": {"type": "Generic"},
        "capabilities": [
            {"id": cid, "implementations": [{"name": "default", "driver": "python",
                "profiles": [{"name": "default", "quality": 1.0,
                              "costs": {"latency": 0.01, "energy": 0, "compute": 0.01}}]}]}
            for cid in cap_ids
        ],
    }
    (root / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
    ws_port = free_port()
    sock_path = root / "daemon.sock"
    config = {
        "security": {"local_auth": False},
        "node": {"manifest_path": "manifest.json", "log_level": "warn"},
        "network": {
            "interface_ip": "127.0.0.1",
            "zenoh": {"mode": "peer", "connect": [], "listen_port": free_port()},
            "visualization": {"host": "127.0.0.1", "port": ws_port},
        },
        "tasks": {"config_path": "tasks.json", "journal_dir": str(root / "sessions")},
        "extensions": {
            "python_primitive_dir": str(prim_dir),
            "worker_pool_size": worker_pool_size,
            "worker_pool_min": worker_pool_size,
            "worker_pool_max": worker_pool_size,
        },
        "collaboration": {"bidding_window_ms": 20, "silent_threshold": 0, "safety": {"min_battery_soc": 0}},
        "time_sync": {"enabled": False},
        "daemon": {"socket_path": str(sock_path)},
    }
    (root / "node.json").write_text(json.dumps(config), encoding="utf-8")
    (root / "tasks.json").write_text('{"tasks": []}', encoding="utf-8")
    env = dict(
        os.environ,
        LD_LIBRARY_PATH=str(build_dir / "lib") + ":" + os.environ.get("LD_LIBRARY_PATH", ""),
        R2R_STATE_FILE=str(root / "state.json"),
        XDG_STATE_HOME=str(root / "state"),
        XDG_CONFIG_HOME=str(root / "config"),
        R2R_WEBSOCKET_HOST="127.0.0.1",
        PYTHONHOME=python_home,
    )
    if timing:
        env["R2R_HARNESS_TIMING"] = "1"
    for k in ("R2R_DAEMON_TOKEN", "R2R_PROCESS_POOL_SIZE", "R2R_WORKER_COUNT", "R2R_WORKER_BIN", "R2R_HARNESS_ABLATION_MODE"):
        env.pop(k, None)

    def preexec():
        os.setsid()
        if affinity:
            try:
                os.sched_setaffinity(0, set(affinity))
            except OSError:
                pass

    log = (root / "daemon.log").open("w")
    proc = subprocess.Popen(
        [str(build_dir / "bin/r2r_daemon"), str(root / "node.json")],
        cwd=root,
        env=env,
        stdout=log,
        stderr=subprocess.STDOUT,
        preexec_fn=preexec,
    )
    await_cond(lambda: sock_path.exists() and rpc(sock_path, "status").get("ready"))
    await_cond(lambda: all(
        any(p["id"] == cid for p in rpc(sock_path, "list_primitives")["primitives"])
        for cid in cap_ids
    ))
    return proc, sock_path, ws_port, log


def stop_daemon(proc: subprocess.Popen, log):
    try:
        os.killpg(proc.pid, signal.SIGTERM)
        proc.wait(timeout=8)
    except Exception:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait(timeout=5)
        except Exception:
            pass
    if log:
        log.close()


def measure_polling_once(sock_path: Path, run_idx: int, category: str) -> dict:
    old = {s["session_id"] for s in rpc(sock_path, "list_sessions", {"limit": 20})["sessions"]}
    ctx_id = f"h3_poll_{category}_{run_idx}_{uuid.uuid4().hex[:8]}"
    plan = {
        "type": "graph",
        "metadata": {"context_id": ctx_id},
        "steps": [{"step_id": "probe", "action": "R2R.Test.H3Probe", "params": {}}],
    }
    t0 = time.perf_counter_ns()
    rpc(sock_path, "inject_plan", {"plan": plan})
    t_accept = time.perf_counter_ns()
    result = await_cond(
        lambda: next(
            (
                s for s in rpc(sock_path, "list_sessions", {"limit": 20})["sessions"]
                if s["session_id"] not in old
                and s["status"] not in ("RUNNING", "PENDING", "ACCEPTED", "BIDDING")
            ),
            None,
        ),
        interval=0.005,
    )
    t_obs = time.perf_counter_ns()
    if result["status"] != "COMPLETED":
        raise RuntimeError(f"Probe failed: {result}")
    report = rpc(sock_path, "session_report", {"session_id": result["session_id"]})
    evs = report.get("events", [])
    start_us = next(
        (e["timestamp_us"] for e in evs if e.get("status") in ("SESSION_STARTED", "COMPILATION_COMPLETED")),
        evs[0]["timestamp_us"] if evs else None,
    )
    run_us = next((e["timestamp_us"] for e in evs if e.get("step_id") == "probe" and e.get("status") == "RUNNING"), None)
    comp_us = next((e["timestamp_us"] for e in evs if e.get("step_id") == "probe" and e.get("status") == "COMPLETED"), None)
    sess_end_us = next((e["timestamp_us"] for e in evs if e.get("status") == "SESSION_COMPLETED"), comp_us)

    total_ms = (t_obs - t0) / 1e6
    accept_ms = (t_accept - t0) / 1e6
    exec_ms = (comp_us - run_us) / 1000.0 if (comp_us is not None and run_us is not None) else 0.0
    schedule_to_run_ms = (run_us - start_us) / 1000.0 if (run_us is not None and start_us is not None) else 0.0
    kernel_e2e_ms = (sess_end_us - start_us) / 1000.0 if (sess_end_us is not None and start_us is not None) else exec_ms
    poll_observe_ms = max(0.0, total_ms - accept_ms - kernel_e2e_ms)
    return {
        "path": category,
        "run_idx": run_idx,
        "session_id": result["session_id"],
        "total_ms": round(total_ms, 4),
        "accept_ms": round(accept_ms, 4),
        "schedule_to_run_ms": round(schedule_to_run_ms, 4),
        "exec_ms": round(exec_ms, 4),
        "kernel_e2e_ms": round(kernel_e2e_ms, 4),
        "observe_poll_ms": round(poll_observe_ms, 4),
    }


async def run_event_driven_series(sock_path: Path, ws_port: int, n_warmup: int, n_samples: int) -> list[dict]:
    """Measure warm worker reuse via WebSocket task_update push (no 5 ms polling)."""
    url = f"ws://127.0.0.1:{ws_port}"
    records: list[dict] = []
    async with websockets.connect(url, subprotocols=["r2r-protocol"], max_size=4 * 1024 * 1024) as ws:
        await ws.send(json.dumps({"command": "status", "params": {}, "request_id": "init"}))
        while True:
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=5.0))
            if msg.get("request_id") == "init":
                break

        for i in range(n_warmup + n_samples):
            ctx_id = f"h3_ev_{i}_{uuid.uuid4().hex[:8]}"
            req_id = f"req_{i}"
            plan = {
                "type": "graph",
                "metadata": {"context_id": ctx_id},
                "steps": [{"step_id": "probe", "action": "R2R.Test.H3Probe", "params": {}}],
            }
            t0 = time.perf_counter_ns()
            await ws.send(json.dumps({"command": "inject_plan", "params": {"plan": plan}, "request_id": req_id}))
            t_accept = None
            t_obs = None
            sid = None
            while True:
                raw = await asyncio.wait_for(ws.recv(), timeout=15.0)
                msg = json.loads(raw)
                if msg.get("request_id") == req_id:
                    if not msg.get("success"):
                        raise RuntimeError(f"WS inject_plan failed: {msg}")
                    t_accept = time.perf_counter_ns()
                elif msg.get("type") == "event" and msg.get("event") == "task_update":
                    data = msg.get("data") or {}
                    if data.get("context_id") == ctx_id and data.get("session_id"):
                        sid = data["session_id"]
                    if sid and data.get("session_id") == sid:
                        if data.get("status") == "SESSION_COMPLETED":
                            t_obs = time.perf_counter_ns()
                            break
                        if data.get("status") in ("SESSION_FAILED", "SESSION_CANCELLED"):
                            raise RuntimeError(f"Event-driven probe failed: {data}")
            if t_accept is None:
                t_accept = t0
            report = rpc(sock_path, "session_report", {"session_id": sid})
            evs = report.get("events", [])
            start_us = next(
                (e["timestamp_us"] for e in evs if e.get("status") in ("SESSION_STARTED", "COMPILATION_COMPLETED")),
                evs[0]["timestamp_us"] if evs else None,
            )
            run_us = next((e["timestamp_us"] for e in evs if e.get("step_id") == "probe" and e.get("status") == "RUNNING"), None)
            comp_us = next((e["timestamp_us"] for e in evs if e.get("step_id") == "probe" and e.get("status") == "COMPLETED"), None)
            sess_end_us = next((e["timestamp_us"] for e in evs if e.get("status") == "SESSION_COMPLETED"), comp_us)

            total_ms = (t_obs - t0) / 1e6
            accept_ms = (t_accept - t0) / 1e6
            exec_ms = (comp_us - run_us) / 1000.0 if (comp_us is not None and run_us is not None) else 0.0
            schedule_to_run_ms = (run_us - start_us) / 1000.0 if (run_us is not None and start_us is not None) else 0.0
            kernel_e2e_ms = (sess_end_us - start_us) / 1000.0 if (sess_end_us is not None and start_us is not None) else exec_ms
            push_observe_ms = max(0.0, total_ms - accept_ms - kernel_e2e_ms)
            if i >= n_warmup:
                records.append({
                    "path": "warm_reuse_event",
                    "run_idx": i - n_warmup,
                    "session_id": sid,
                    "total_ms": round(total_ms, 4),
                    "accept_ms": round(accept_ms, 4),
                    "schedule_to_run_ms": round(schedule_to_run_ms, 4),
                    "exec_ms": round(exec_ms, 4),
                    "kernel_e2e_ms": round(kernel_e2e_ms, 4),
                    "observe_push_ms": round(push_observe_ms, 4),
                })
    return records


async def run_harness_guard_series(
    build_dir: Path,
    affinity: list[int],
    python_home: str,
    n_warmup: int,
    n_samples: int,
) -> list[dict]:
    """Measure complete live Harness arbitration control path (no external LLM network RTT)."""
    records: list[dict] = []
    with tempfile.TemporaryDirectory(prefix="r2r-h3-guard-") as tmp:
        root = Path(tmp)
        proc, sock_path, ws_port, log = start_daemon(
            build_dir,
            root,
            {
                "R2R_Test_H3FastArbiter.py": NO_LLM_ARBITER_PRIMITIVE,
                "R2R_Test_H3FastService.py": FAST_SERVICE_PRIMITIVE,
            },
            affinity=affinity,
            python_home=python_home,
            worker_pool_size=4,
            timing=True,
        )
        try:
            plan = {
                "id": "h3_harness_guard",
                "name": "H3 Harness Control-Plane Benchmark",
                "event_sources": {
                    "speech": {"kind": "event", "binding": "h3.speech", "type": "speech.final"},
                },
                "arbitration": {
                    "primitive": "R2R.Test.H3FastArbiter",
                    "params": {},
                    "event_sources": ["speech"],
                    "timeout_ms": 5000,
                    "on_error": "hold",
                },
                "arbitration_limits": {
                    "pending_events": 64,
                    "queued_activities": 16,
                    "paused_depth": 8,
                    "stop_timeout_ms": 1000,
                    "session_timeout_ms": 600000,
                    "total_activations": 20000,
                },
                "services": {
                    "barista": {"primitive": "R2R.Test.H3FastService", "params": {}},
                },
                "steps": [{
                    "step_id": "drink",
                    "name": "Serve beverage",
                    "description": "Fast beverage service",
                    "on_intent": ["drink"],
                    "slots": {
                        "beverage": {"type": "string", "enum": ["latte", "americano", "water"], "required": True},
                        "count": {"type": "integer", "required": False, "schema": {"minimum": 1, "maximum": 3}},
                    },
                    "transition": {"mode": "insert", "after_success": "resume", "after_failure": "hold"},
                    "resume": {"mode": "after_step"},
                    "steps": [{
                        "step_id": "make_drink",
                        "service": "barista",
                        "devices": ["robot01.arm"],
                        "request_timeout_ms": 5000,
                        "request": {"operation": "drink", "slots": {"from": "context.intent.slots"}},
                    }],
                }],
            }
            before = {s["session_id"] for s in rpc(sock_path, "list_sessions", {"limit": 100})["sessions"]}
            rpc(sock_path, "inject_plan", {"plan": plan})
            sid = await_cond(
                lambda: next((s["session_id"] for s in rpc(sock_path, "list_sessions", {"limit": 100})["sessions"]
                              if s["session_id"] not in before), None)
            )
            await_cond(lambda: any(
                e.get("status") == "ARBITRATION_WAITING"
                for e in rpc(sock_path, "session_report", {"session_id": sid}).get("events", [])
            ))

            url = f"ws://127.0.0.1:{ws_port}"
            async with websockets.connect(url, subprotocols=["r2r-protocol"], max_size=4 * 1024 * 1024) as ws:
                await ws.send(json.dumps({"command": "status", "params": {}, "request_id": "init"}))
                while True:
                    msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=5.0))
                    if msg.get("request_id") == "init":
                        break

                for i in range(n_warmup + n_samples):
                    eid = f"h3_g_{i}_{uuid.uuid4().hex[:8]}"
                    req_id = f"ev_{i}"
                    t0 = time.perf_counter_ns()
                    await ws.send(json.dumps({
                        "command": "task_event",
                        "params": {
                            "session_id": sid,
                            "source": "speech",
                            "event": {"event_id": eid, "type": "speech.final", "data": {"text": "drink:latte"}},
                        },
                        "request_id": req_id,
                    }))
                    ingress_us = None
                    timing_data = None
                    admitted_t = None
                    completed_t = None
                    while True:
                        msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=15.0))
                        if msg.get("request_id") == req_id:
                            if not msg.get("success"):
                                raise RuntimeError(f"task_event failed: {msg}")
                            ingress_us = float(msg.get("data", {}).get("ingress_us", 0.0))
                        elif msg.get("type") == "event" and msg.get("event") == "task_update":
                            data = msg.get("data") or {}
                            if data.get("session_id") != sid:
                                continue
                            st = data.get("status")
                            res = data.get("result") or {}
                            if st == "ARBITRATION_TIMING" and res.get("event_id") == eid:
                                timing_data = res
                                admitted_t = time.perf_counter_ns()
                            elif st == "ACTIVITY_COMPLETED":
                                completed_t = time.perf_counter_ns()
                                if timing_data is not None:
                                    break
                            elif st in ("ARBITRATION_ERROR", "ARBITRATION_FAILED", "ACTIVITY_FAILED"):
                                raise RuntimeError(f"H3 guard failed: {data}")
                    # Wait for trailing __lifecycle turn to settle so next iteration starts cleanly IDLE
                    while True:
                        st = rpc(sock_path, "conversation_status", {"session_id": sid})
                        insp = rpc(sock_path, "session_inspect", {"session_id": sid})
                        arb = insp.get("arbitration") or {}
                        if st.get("state") == "IDLE" and st.get("pending_inputs", 0) == 0 and arb.get("pending_events", 0) == 0:
                            break
                        await asyncio.sleep(0.002)
                    # Drain any buffered WS lifecycle events before next sample
                    while True:
                        try:
                            await asyncio.wait_for(ws.recv(), timeout=0.005)
                        except asyncio.TimeoutError:
                            break

                    if i >= n_warmup:
                        ing_ms = (ingress_us or 0.0) / 1000.0
                        snap_ms = float(timing_data["snapshot_us"]) / 1000.0
                        chk_ms = float(timing_data["check_us"]) / 1000.0
                        com_ms = float(timing_data["commit_dispatch_us"]) / 1000.0
                        worker_ipc_ms = float(timing_data["worker_turn_us"]) / 1000.0
                        control_plane_ms = ing_ms + snap_ms + chk_ms + com_ms
                        full_turn_no_llm_ms = (admitted_t - t0) / 1e6
                        full_act_e2e_ms = (completed_t - t0) / 1e6 if completed_t else full_turn_no_llm_ms
                        records.append({
                            "path": "harness_admission_guard",
                            "run_idx": i - n_warmup,
                            "ingress_dedup_ms": round(ing_ms, 5),
                            "snapshot_freeze_ms": round(snap_ms, 5),
                            "schema_bs_check_ms": round(chk_ms, 5),
                            "journal_commit_dispatch_ms": round(com_ms, 5),
                            "control_plane_total_ms": round(control_plane_ms, 5),
                            "worker_local_rpc_ms": round(worker_ipc_ms, 5),
                            "e2e_admitted_no_llm_ms": round(full_turn_no_llm_ms, 4),
                            "e2e_activity_completed_ms": round(full_act_e2e_ms, 4),
                        })
            rpc(sock_path, "cancel", {"session_id": sid})
        finally:
            stop_daemon(proc, log)
    return records


def load_h4_llm_median_ms(workspace: Path) -> float | None:
    path = workspace / "artifacts/r2r-technical-report/data/arbitration-scenarios.json"
    if not path.exists():
        return None
    data = json.loads(path.read_text(encoding="utf-8"))
    # Single-turn semantic scenarios give empirical LLM turn scale
    vals = [r["elapsed_s"] * 1000.0 for r in data.get("results", []) if r.get("mode") == "real" and r.get("passed")]
    return round(statistics.median(vals), 2) if vals else None


def render_report(summary: dict, args: argparse.Namespace, llm_ref_ms: float | None) -> str:
    lines = [
        "# H3: Runtime Orchestration & Harness Control-Plane Overhead Breakdown Report",
        "",
        f"- Generated: {dt.datetime.now(dt.timezone.utc).isoformat()}",
        f"- Build: `{args.build}` | CPU affinity: `{args.affinity}`",
        f"- Samples: cold={args.cold}, warm_poll={args.n}, warm_event={args.n}, harness_guard={args.n} (warmup={args.warmup})",
        "",
        "## Path Summary (ms)",
        "",
        "| Path | N | Total P50 | Total P95 | Total P99 | Stage Breakdown (P50 ms) |",
        "|---|---:|---:|---:|---:|---|",
    ]
    c = summary["cold_first_task"]
    lines.append(
        f"| `Cold first task` | {c['total_ms']['n']} | {c['total_ms']['p50']:.2f} | {c['total_ms']['p95']:.2f} | {c['total_ms']['p99']:.2f} | "
        f"accept/spawn={c['accept_ms']['p50']:.2f}, sched={c['schedule_to_run_ms']['p50']:.2f}, exec={c['exec_ms']['p50']:.2f}, obs={c['observe_poll_ms']['p50']:.2f} |"
    )
    wp = summary["warm_reuse_polling"]
    lines.append(
        f"| `Warm reuse (5ms poll)` | {wp['total_ms']['n']} | {wp['total_ms']['p50']:.2f} | {wp['total_ms']['p95']:.2f} | {wp['total_ms']['p99']:.2f} | "
        f"accept={wp['accept_ms']['p50']:.2f}, kernel={wp['kernel_e2e_ms']['p50']:.2f} (exec={wp['exec_ms']['p50']:.2f}), poll_wait={wp['observe_poll_ms']['p50']:.2f} |"
    )
    we = summary["warm_reuse_event"]
    lines.append(
        f"| `Warm reuse (WS event)` | {we['total_ms']['n']} | {we['total_ms']['p50']:.2f} | {we['total_ms']['p95']:.2f} | {we['total_ms']['p99']:.2f} | "
        f"accept={we['accept_ms']['p50']:.2f}, kernel={we['kernel_e2e_ms']['p50']:.2f} (exec={we['exec_ms']['p50']:.2f}), ws_push={we['observe_push_ms']['p50']:.2f} |"
    )
    hg = summary["harness_admission_guard"]
    lines.append(
        f"| `Harness guard (pure C++ control)` | {hg['control_plane_total_ms']['n']} | {hg['control_plane_total_ms']['p50']:.3f} | "
        f"{hg['control_plane_total_ms']['p95']:.3f} | {hg['control_plane_total_ms']['p99']:.3f} | "
        f"ingress={hg['ingress_dedup_ms']['p50']:.3f}, snap={hg['snapshot_freeze_ms']['p50']:.3f}, "
        f"check={hg['schema_bs_check_ms']['p50']:.3f}, commit={hg['journal_commit_dispatch_ms']['p50']:.3f} |"
    )
    lines.append(
        f"| `Harness guard (+local worker IPC, no-LLM)` | {hg['e2e_admitted_no_llm_ms']['n']} | {hg['e2e_admitted_no_llm_ms']['p50']:.2f} | "
        f"{hg['e2e_admitted_no_llm_ms']['p95']:.2f} | {hg['e2e_admitted_no_llm_ms']['p99']:.2f} | "
        f"control={hg['control_plane_total_ms']['p50']:.3f}, worker_ipc={hg['worker_local_rpc_ms']['p50']:.2f} |"
    )
    if llm_ref_ms:
        ctrl_share = 100.0 * hg["control_plane_total_ms"]["p50"] / llm_ref_ms
        e2e_share = 100.0 * hg["e2e_admitted_no_llm_ms"]["p50"] / llm_ref_ms
        lines += [
            "",
            "## Comparison vs. Real LLM Arbitration Turn (H4 Reference)",
            "",
            f"- H4 real LLM scenario median (DeepSeek-v4.1-flash): **{llm_ref_ms:.1f} ms**",
            f"- Pure Harness C++ control plane share: **{ctrl_share:.4f}%** (at 2,000 ms LLM turn: **{100.0*hg['control_plane_total_ms']['p50']/2000.0:.4f}%**)",
            f"- Full no-LLM arbitration roundtrip (incl. local worker IPC) share: **{e2e_share:.3f}%** (at 2,000 ms LLM turn: **{100.0*hg['e2e_admitted_no_llm_ms']['p50']/2000.0:.3f}%**)",
        ]
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=REPO / "build")
    parser.add_argument("--out", type=Path,
                        default=REPO.parent / "artifacts/r2r-technical-report/data/harness-benchmark/h3_control_overhead")
    parser.add_argument("--cold", type=int, default=15)
    parser.add_argument("--n", type=int, default=100)
    parser.add_argument("--warmup", type=int, default=10)
    parser.add_argument("--affinity", nargs="+", type=int, default=[4, 6, 8, 10])
    parser.add_argument("--python-home", default="/usr/local")
    args = parser.parse_args()

    args.build = args.build.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    if args.affinity:
        try:
            os.sched_setaffinity(0, set(args.affinity))
        except OSError:
            pass

    t0 = time.monotonic()
    all_records: list[dict] = []

    # 1. Cold first task (args.cold fresh daemons)
    print(f"[H3] 1/4 Measuring cold_first_task (n={args.cold})...", flush=True)
    cold_records: list[dict] = []
    for i in range(args.cold):
        with tempfile.TemporaryDirectory(prefix="r2r-h3-cold-") as tmp:
            proc, sock_path, ws_port, log = start_daemon(
                args.build, Path(tmp), {"R2R_Test_H3Probe.py": STARTUP_PRIMITIVE},
                affinity=args.affinity, python_home=args.python_home, worker_pool_size=1, timing=True,
            )
            try:
                rec = measure_polling_once(sock_path, i, "cold_first_task")
                cold_records.append(rec)
            finally:
                stop_daemon(proc, log)
    all_records.extend(cold_records)
    print(f"  cold_first_task P50={percentile([r['total_ms'] for r in cold_records], 50):.2f} ms", flush=True)

    # 2 & 3. Warm reuse (polling 5ms vs WS event-driven) on pinned daemon
    print(f"[H3] 2/4 Measuring warm_reuse_polling (warmup={args.warmup}, n={args.n})...", flush=True)
    warm_poll_records: list[dict] = []
    warm_event_records: list[dict] = []
    with tempfile.TemporaryDirectory(prefix="r2r-h3-warm-") as tmp:
        proc, sock_path, ws_port, log = start_daemon(
            args.build, Path(tmp), {"R2R_Test_H3Probe.py": STARTUP_PRIMITIVE},
            affinity=args.affinity, python_home=args.python_home, worker_pool_size=1, timing=True,
        )
        try:
            # Cold first task to warm up worker + warmup iterations
            measure_polling_once(sock_path, -1, "warmup_cold")
            for w in range(args.warmup):
                measure_polling_once(sock_path, w, "warmup_poll")
            for i in range(args.n):
                warm_poll_records.append(measure_polling_once(sock_path, i, "warm_reuse_polling"))
            print(f"  warm_reuse_polling P50={percentile([r['total_ms'] for r in warm_poll_records], 50):.2f} ms", flush=True)

            print(f"[H3] 3/4 Measuring warm_reuse_event (warmup={args.warmup}, n={args.n})...", flush=True)
            warm_event_records = asyncio.run(run_event_driven_series(sock_path, ws_port, args.warmup, args.n))
            print(f"  warm_reuse_event P50={percentile([r['total_ms'] for r in warm_event_records], 50):.2f} ms", flush=True)
        finally:
            stop_daemon(proc, log)
    all_records.extend(warm_poll_records)
    all_records.extend(warm_event_records)

    # 4. Harness admission guard (no-LLM)
    print(f"[H3] 4/4 Measuring harness_admission_guard (warmup={args.warmup}, n={args.n})...", flush=True)
    guard_records = asyncio.run(run_harness_guard_series(args.build, args.affinity, args.python_home, args.warmup, args.n))
    all_records.extend(guard_records)
    print(f"  harness_guard control P50={percentile([r['control_plane_total_ms'] for r in guard_records], 50):.3f} ms, "
          f"e2e_no_llm P50={percentile([r['e2e_admitted_no_llm_ms'] for r in guard_records], 50):.2f} ms", flush=True)

    # Save raw runs
    raw_path = args.out / "raw_runs.jsonl"
    with raw_path.open("w", encoding="utf-8") as f:
        for r in all_records:
            f.write(json.dumps(r, ensure_ascii=False) + "\n")

    llm_ref_ms = load_h4_llm_median_ms(REPO.parent)
    summary = {
        "cold_first_task": {
            k: summarize_series([r[k] for r in cold_records])
            for k in ("total_ms", "accept_ms", "schedule_to_run_ms", "exec_ms", "kernel_e2e_ms", "observe_poll_ms")
        },
        "warm_reuse_polling": {
            k: summarize_series([r[k] for r in warm_poll_records])
            for k in ("total_ms", "accept_ms", "schedule_to_run_ms", "exec_ms", "kernel_e2e_ms", "observe_poll_ms")
        },
        "warm_reuse_event": {
            k: summarize_series([r[k] for r in warm_event_records])
            for k in ("total_ms", "accept_ms", "schedule_to_run_ms", "exec_ms", "kernel_e2e_ms", "observe_push_ms")
        },
        "harness_admission_guard": {
            k: summarize_series([r[k] for r in guard_records])
            for k in (
                "ingress_dedup_ms", "snapshot_freeze_ms", "schema_bs_check_ms",
                "journal_commit_dispatch_ms", "control_plane_total_ms",
                "worker_local_rpc_ms", "e2e_admitted_no_llm_ms", "e2e_activity_completed_ms",
            )
        },
        "reference_llm_turn_ms": {
            "h4_scenario_median_ms": llm_ref_ms,
            "nominal_single_turn_ms": 2000.0,
            "control_plane_share_vs_2000ms_pct": round(
                100.0 * percentile([r["control_plane_total_ms"] for r in guard_records], 50) / 2000.0, 5
            ),
            "e2e_no_llm_share_vs_2000ms_pct": round(
                100.0 * percentile([r["e2e_admitted_no_llm_ms"] for r in guard_records], 50) / 2000.0, 4
            ),
        },
    }
    (args.out / "summary.json").write_text(json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    elapsed_s = round(time.monotonic() - t0, 2)
    manifest = {
        "experiment": "H3_control_overhead",
        "created_at": dt.datetime.now(dt.timezone.utc).isoformat(),
        "elapsed_s": elapsed_s,
        "host": platform.platform(),
        "python": sys.version,
        "affinity": sorted(os.sched_getaffinity(0)),
        "r2r_git_commit": git_commit(REPO),
        "workspace_git_commit": git_commit(REPO.parent),
        "daemon_binary": str(args.build / "bin/r2r_daemon"),
        "daemon_sha256": sha256_file(args.build / "bin/r2r_daemon"),
        "core_lib_sha256": sha256_file(args.build / "lib/libr2r_core.so"),
        "params": {
            "cold": args.cold,
            "n": args.n,
            "warmup": args.warmup,
            "affinity": args.affinity,
            "total_records": len(all_records),
        },
    }
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    report = render_report(summary, args, llm_ref_ms)
    (args.out / "REPORT.md").write_text(report, encoding="utf-8")
    print(f"[H3] Done in {elapsed_s}s. Saved to {args.out}", flush=True)
    print(report, flush=True)


if __name__ == "__main__":
    main()
