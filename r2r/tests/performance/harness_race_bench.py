#!/usr/bin/env python3
"""Experiment H2 (Fig. 7b): Optimistic concurrency arbitration & freshness tuple ablation.

Measures stale commit rate, false rejection rate, barge-in acceptance latency, and
re-arbitration convergence across four policies under real r2r_daemon + worker execution:
  - no_freshness      : disables b_s=(v_s, u_s, a_s) check
  - no_us             : checks (v_s, a_s) only; disables input revision u_s
  - pessimistic_lock  : blocks incoming events during LLM inference
  - full_optimistic   : full R2R Algorithm 2 checking b_s=(v_s, u_s, a_s)
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import datetime as dt
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import math
import os
from pathlib import Path
import platform
import random
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python_sdk"))
from r2r import SessionClient

POLICIES = ("no_freshness", "no_us", "pessimistic_lock", "full_optimistic")
POLICY_ENV = {
    "no_freshness": "no_freshness",
    "no_us": "no_us",
    "pessimistic_lock": "pessimistic_lock",
    "full_optimistic": "full",
}
DEFAULT_TAUS = [0.2, 0.5, 1.0, 2.0, 4.0]
DEFAULT_SEEDS = [42, 137, 2026]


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


class MockLLMServer:
    """Controlled-delay local OpenAI-compatible HTTP endpoint for H2."""

    def __init__(self):
        self.lock = threading.Lock()
        self.delay_s = 0.0
        self.trial_id = ""
        self.first_call_entered = threading.Event()
        self.first_call_id = ""
        self.first_call_t0 = 0.0
        self.calls: list[dict] = []
        self.first_armed = False
        server_ref = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args):
                return

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length)
                req = json.loads(raw)
                supplied = json.loads(req["messages"][1]["content"])
                event = supplied.get("event", {})
                ctx = supplied.get("context", {})
                source = event.get("source", "")
                text = str(event.get("data", {}).get("text", ""))
                event_id = event.get("event_id", "")

                sleep_s = 0.0
                is_first = False
                with server_ref.lock:
                    if source != "__lifecycle" and server_ref.first_armed:
                        server_ref.first_armed = False
                        is_first = True
                        sleep_s = server_ref.delay_s
                        server_ref.first_call_id = event_id
                        server_ref.first_call_t0 = time.monotonic()
                        server_ref.first_call_entered.set()

                if sleep_s > 0:
                    time.sleep(sleep_s)

                decision = server_ref._decide(event, ctx)
                body = json.dumps({
                    "choices": [{
                        "finish_reason": "stop",
                        "message": {"content": json.dumps(decision, ensure_ascii=False)},
                    }]
                }).encode("utf-8")

                with server_ref.lock:
                    server_ref.calls.append({
                        "trial_id": server_ref.trial_id,
                        "event_id": event_id,
                        "source": source,
                        "text": text,
                        "is_first": is_first,
                        "sleep_s": sleep_s,
                        "base": ctx.get("base", {}),
                        "decision": decision,
                        "finished_at": time.monotonic(),
                    })

                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                try:
                    self.wfile.write(body)
                except (BrokenPipeError, ConnectionResetError):
                    pass

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    @property
    def url(self) -> str:
        return f"http://127.0.0.1:{self.httpd.server_port}/v1/chat/completions"

    def arm_trial(self, trial_id: str, delay_s: float):
        with self.lock:
            self.trial_id = trial_id
            self.delay_s = delay_s
            self.first_armed = True
            self.first_call_id = ""
            self.first_call_t0 = 0.0
            self.first_call_entered.clear()

    def _decide(self, event: dict, ctx: dict) -> dict:
        source = event.get("source", "")
        if source == "__lifecycle":
            return {"decision": {"kind": "wait", "reason": "no_change"}}
        event_id = event.get("event_id", "")
        text = str(event.get("data", {}).get("text", ""))
        current = ctx.get("current") or {}
        inputs = [e for e in ctx.get("input_events", []) if e.get("source") != "__lifecycle"]
        # If this trigger event has already been superseded by a newer revision event in input_events,
        # acknowledge without executing so the newer revision event executes cleanly on its own turn.
        if text.startswith("drink:") and any(
            str(e.get("data", {}).get("text", "")).startswith("revise:") and e.get("event_id") != event_id
            for e in inputs
        ):
            return {"decision": {"kind": "wait", "reason": "no_change"}}
        if text.startswith("revise:"):
            bev = text.split(":", 1)[1]
            # Respect R2R runtime invariant: never issue in-place intent update on an already-running drink activity
            if current.get("intent") == "drink":
                return {"decision": {"kind": "wait", "reason": "no_change"}}
            return {"decision": {"kind": "intent", "intent": "drink", "slots": {"beverage": bev}}}
        if text.startswith("drink:"):
            bev = text.split(":", 1)[1]
            if current.get("intent") == "drink":
                return {"decision": {"kind": "wait", "reason": "no_change"}}
            return {"decision": {"kind": "intent", "intent": "drink", "slots": {"beverage": bev}}}
        if text.startswith("bg_work:"):
            dur = int(text.split(":", 1)[1])
            return {"decision": {"kind": "intent", "intent": "bg_work", "slots": {"duration_ms": dur}}}
        if text == "goodbye":
            return {"decision": {"kind": "intent", "intent": "goodbye", "slots": {}}}
        return {"decision": {"kind": "wait", "reason": "no_change"}}

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=3)


H2_CAPABILITY_PRIMITIVE = r'''"""Lightweight fast controllable robot primitive for H2 race benchmarks."""
import json
import os
from pathlib import Path
import time
import r2r

@r2r.primitive(name='R2R.Test.H2Robot', version='1.0.0', author='R2R', spec={
    'summary': 'H2 race test controllable robot executor',
    'args': [{'name': 'root', 'type': 'string', 'required': True}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': [],
    'resumption': {'checkpoint_version': '1', 'restartable': True}})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def _record(self, **value):
        value.update(monotonic_ns=time.monotonic_ns())
        raw = (json.dumps(value, ensure_ascii=False) + '\n').encode()
        fd = os.open(str(Path(self.params['root']) / 'exec.jsonl'), os.O_APPEND | os.O_CREAT | os.O_WRONLY, 0o600)
        try:
            os.write(fd, raw)
        finally:
            os.close(fd)

    def serve(self, request, context):
        root = Path(self.params['root'])
        op = request.get('operation', 'noop')
        slots = request.get('slots', {}) or {}
        dur_ms = int(slots.get('duration_ms', request.get('duration_ms', 5)))
        self._record(phase='start', op=op, intent=request.get('intent', ''), slots=slots,
                     request_id=context.request_id, has_grants=bool(context.device_grants))
        gate = root / f'hold_{op}'
        end = time.monotonic() + dur_ms / 1000.0
        while gate.exists() or time.monotonic() < end:
            if context.cancelled():
                data = {'ready': False, 'cancelled': True}
                if context.device_grants:
                    data.update(context.stopped(evidence={'mock': True, 'state': 'STOPPED'}))
                self._record(phase='cancelled', op=op, intent=request.get('intent', ''), slots=slots)
                return context.result(data, success=False, message='interrupted',
                                      checkpoint={'schema_version': 'h2.v1', 'done': False})
            time.sleep(0.002)
        data = {'ready': True, 'op': op, 'slots': slots}
        if context.device_grants:
            data.update(context.stopped(evidence={'mock': True, 'state': 'STOPPED'}))
        self._record(phase='completed', op=op, intent=request.get('intent', ''), slots=slots)
        return data
'''


def build_h2_plan(root: Path, llm_url: str, timeout_ms: int = 15000) -> dict:
    return {
        "id": "h2_optimistic_race",
        "name": "H2 Optimistic Concurrency Arbitration Benchmark",
        "event_sources": {
            "speech": {"kind": "event", "binding": "h2.speech", "type": "speech.final"},
            "arm_busy_trig": {"kind": "event", "binding": "h2.arm_busy", "type": "arm.occupy"},
        },
        "arbitration": {
            "primitive": "R2R.Core.ConversationalArbiter",
            "model": {
                "endpoint": llm_url,
                "model": "h2-mock-arbiter",
                "timeout_ms": timeout_ms,
                "max_context_bytes": 131072,
                "max_response_bytes": 65536,
                "max_output_tokens": 512,
                "policy": "H2 deterministic race test.",
            },
            "event_sources": ["speech"],
            "timeout_ms": timeout_ms,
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
        "finish_when": {"intent": "goodbye"},
        "services": {
            "barista": {
                "primitive": "R2R.Test.H2Robot",
                "params": {"root": str(root)},
                "on_event": {
                    "trigger": "arm_busy_trig",
                    "request": {
                        "operation": "ext_arm_hold",
                        "intent": "ext_arm",
                        "duration_ms": 10,
                    },
                },
            },
            "worker": {"primitive": "R2R.Test.H2Robot", "params": {"root": str(root)}},
        },
        "steps": [
            {
                "step_id": "drink",
                "name": "Serve beverage",
                "description": "Prepare and deliver beverage",
                "on_intent": ["drink"],
                "slots": {
                    "beverage": {
                        "type": "string",
                        "enum": ["latte", "americano", "water", "juice"],
                        "required": True,
                        "description": "beverage choice",
                    }
                },
                "transition": {"mode": "insert", "after_success": "resume", "after_failure": "hold"},
                "resume": {"mode": "after_step"},
                "steps": [{
                    "step_id": "make_drink",
                    "service": "barista",
                    "devices": ["robot01.arm"],
                    "request_timeout_ms": 10000,
                    "request": {
                        "operation": "drink",
                        "intent": "drink",
                        "duration_ms": 5,
                        "slots": {"from": "context.intent.slots"},
                    },
                }],
            },
            {
                "step_id": "bg_work",
                "name": "Background activity",
                "description": "Background non-device task to mutate state version v_s",
                "on_intent": ["bg_work"],
                "slots": {
                    "duration_ms": {"type": "integer", "required": True, "description": "duration ms"}
                },
                "transition": {"mode": "insert", "after_success": "resume", "after_failure": "hold"},
                "resume": {"mode": "after_step"},
                "steps": [{
                    "step_id": "run_bg",
                    "service": "worker",
                    "request_timeout_ms": 10000,
                    "request": {
                        "operation": "bg",
                        "intent": "bg_work",
                        "slots": {"from": "context.intent.slots"},
                    },
                }],
            },
            {
                "step_id": "goodbye",
                "name": "End session",
                "description": "Finish session",
                "on_intent": ["goodbye"],
                "slots": {},
                "transition": {"mode": "replace", "after_success": "resume", "after_failure": "hold"},
                "resume": {"mode": "after_step"},
                "steps": [{
                    "step_id": "bye",
                    "service": "worker",
                    "request_timeout_ms": 5000,
                    "request": {"operation": "bye", "intent": "goodbye", "duration_ms": 1},
                }],
            },
        ],
    }


def build_device_lease_plan(root: Path, duration_ms: int = 350) -> dict:
    """Standalone finite task that acquires robot01.arm independently to trigger Type-A (a_s drift) without changing target session's v_s."""
    return {
        "name": "h2_external_arm_occupier",
        "graph_version": 2,
        "services": {
            "ext_arm": {"primitive": "R2R.Test.H2Robot", "params": {"root": str(root)}}
        },
        "steps": [{
            "step_id": "occupy",
            "service": "ext_arm",
            "devices": ["robot01.arm"],
            "request_timeout_ms": 10000,
            "request": {"operation": "ext_arm_hold", "intent": "ext_arm", "duration_ms": duration_ms},
        }],
    }


class DaemonHarness:
    def __init__(self, build_dir: Path, policy: str, python_home: str):
        self.build_dir = build_dir
        self.policy = policy
        self.python_home = python_home
        self.temp = tempfile.TemporaryDirectory(prefix=f"r2r-h2-{policy}-")
        self.root = Path(self.temp.name)
        self.sock = self.root / "daemon.sock"
        self.llm = MockLLMServer()
        self.proc: subprocess.Popen | None = None
        self.log = None
        self.sid: str | None = None
        self.client = SessionClient(socket_path=str(self.sock))

    def start(self):
        prim_dir = self.root / "primitives"
        prim_dir.mkdir()
        (prim_dir / "R2R_Test_H2Robot.py").write_text(H2_CAPABILITY_PRIMITIVE, encoding="utf-8")
        shutil.copy2(REPO / "primitives/python/R2R_Core_ConversationalArbiter.py",
                     prim_dir / "R2R_Core_ConversationalArbiter.py")
        names = ["R2R.Test.H2Robot", "R2R.Core.ConversationalArbiter"]
        manifest = {
            "uuid": "h2_" + uuid.uuid4().hex,
            "morphology": {"type": "Generic"},
            "capabilities": [
                {"id": name, "implementations": [{"name": "python", "driver": "python",
                    "profiles": [{"name": "default", "quality": 1.0,
                                  "costs": {"latency": 0.01, "energy": 0, "compute": 0.01}}]}]}
                for name in names
            ],
        }
        (self.root / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
        config = {
            "security": {"local_auth": False},
            "node": {"manifest_path": "manifest.json", "log_level": "warn"},
            "network": {
                "interface_ip": "127.0.0.1",
                "zenoh": {"mode": "peer", "connect": [], "listen_port": free_port()},
                "visualization": {"port": free_port()},
            },
            "tasks": {"config_path": "tasks.json", "journal_dir": str(self.root / "sessions")},
            "extensions": {
                "python_primitive_dir": str(prim_dir),
                "worker_pool_size": 4,
                "worker_pool_min": 4,
                "worker_pool_max": 4,
            },
            "collaboration": {"bidding_window_ms": 20, "silent_threshold": 0, "safety": {"min_battery_soc": 0}},
            "time_sync": {"enabled": False},
            "daemon": {"socket_path": str(self.sock)},
        }
        (self.root / "node.json").write_text(json.dumps(config), encoding="utf-8")
        (self.root / "tasks.json").write_text('{"tasks": []}', encoding="utf-8")
        env = dict(
            os.environ,
            LD_LIBRARY_PATH=str(self.build_dir / "lib") + ":" + os.environ.get("LD_LIBRARY_PATH", ""),
            R2R_STATE_FILE=str(self.root / "state.json"),
            XDG_STATE_HOME=str(self.root / "state"),
            XDG_CONFIG_HOME=str(self.root / "config"),
            R2R_WEBSOCKET_HOST="127.0.0.1",
            PYTHONHOME=self.python_home,
            R2R_HARNESS_ABLATION_MODE=POLICY_ENV[self.policy],
        )
        for k in ("R2R_DAEMON_TOKEN", "R2R_PROCESS_POOL_SIZE", "R2R_WORKER_COUNT", "R2R_WORKER_BIN"):
            env.pop(k, None)
        self.log = (self.root / "daemon.log").open("w")
        self.proc = subprocess.Popen(
            [str(self.build_dir / "bin/r2r_daemon"), str(self.root / "node.json")],
            cwd=self.root,
            env=env,
            stdout=self.log,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        self._wait_ready()
        self.start_session()

    def start_session(self):
        plan = build_h2_plan(self.root, self.llm.url, timeout_ms=20000)
        before = {s["session_id"] for s in self.call("list_sessions", {"limit": 100})["sessions"]}
        self.call("inject_plan", {"plan": plan})
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            sessions = self.call("list_sessions", {"limit": 100})["sessions"]
            new_sids = [s["session_id"] for s in sessions if s["session_id"] not in before]
            if new_sids:
                self.sid = new_sids[0]
                break
            time.sleep(0.02)
        if not self.sid:
            raise RuntimeError("Failed to create H2 session")
        # Wait for ARBITRATION_WAITING
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            events = self.events()
            if any(e.get("status") == "ARBITRATION_WAITING" for e in events):
                break
            time.sleep(0.02)
        else:
            raise RuntimeError("Session did not reach ARBITRATION_WAITING")

        # Warm up resident services (barista & worker) so availability_revision a_s stabilizes at AVAILABLE
        # before trial 0 begins (prevents cold UNKNOWN->AVAILABLE transition artifacts).
        self.llm.arm_trial("session_warmup", 0.0)
        self.send_speech("drink:water", event_id=f"warmup_{uuid.uuid4().hex[:8]}")
        w_dead = time.monotonic() + 15
        while time.monotonic() < w_dead:
            if any(e.get("status") == "ACTIVITY_COMPLETED" for e in self.events()):
                break
            time.sleep(0.02)
        self.wait_idle(timeout=10.0, min_quiet_s=0.06)

    def reset_session(self):
        if self.sid:
            try:
                self.call("cancel", {"session_id": self.sid})
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline:
                    st = self.call("session_report", {"session_id": self.sid, "include_events": False})["summary"]["status"]
                    if st in ("COMPLETED", "FAILED", "CANCELLED"):
                        break
                    time.sleep(0.02)
            except Exception:
                pass
            self.sid = None
        self.start_session()

    def _wait_ready(self):
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"Daemon exited early:\n{(self.root / 'daemon.log').read_text()[-4000:]}")
            try:
                if self.call("status").get("ready"):
                    return
            except OSError:
                pass
            time.sleep(0.05)
        raise RuntimeError("Daemon startup timed out")

    def call(self, command: str, params: dict | None = None, timeout: float = 20.0) -> dict:
        payload = json.dumps({"command": command, "params": params or {}}).encode()
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(timeout)
            sock.connect(str(self.sock))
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
        return resp.get("data", {})

    def send_speech(self, text: str, event_id: str | None = None) -> tuple[dict, float]:
        eid = event_id or ("e_" + uuid.uuid4().hex[:16])
        t0 = time.perf_counter_ns()
        res = self.call("task_event", {
            "session_id": self.sid,
            "source": "speech",
            "event": {"event_id": eid, "type": "speech.final", "data": {"text": text}},
        }, timeout=30.0)
        elapsed_ms = (time.perf_counter_ns() - t0) / 1e6
        return res, elapsed_ms

    def events(self, after_cursor: int = 0) -> list[dict]:
        all_ev: list[dict] = []
        cursor = after_cursor
        while True:
            page = self.call("session_events", {"session_id": self.sid, "after": cursor, "limit": 200})
            evs = page.get("events", [])
            if not evs:
                break
            all_ev.extend(evs)
            cursor = evs[-1]["journal_cursor"]
            if not page.get("has_more"):
                break
        return all_ev

    def current_cursor(self) -> int:
        page = self.call("session_events", {"session_id": self.sid, "after": 0, "limit": 1})
        # Fast way: session_report summary or full scan if small; use inspect or cursor paging
        evs = self.events(0)
        return evs[-1]["journal_cursor"] if evs else 0

    def wait_idle(self, timeout: float = 12.0, min_quiet_s: float = 0.05):
        deadline = time.monotonic() + timeout
        quiet_since = None
        while time.monotonic() < deadline:
            st = self.call("conversation_status", {"session_id": self.sid})
            insp = self.call("session_inspect", {"session_id": self.sid})
            arb = insp.get("arbitration") or {}
            ctx = arb.get("context") or {}
            is_idle = (
                st.get("state") == "IDLE"
                and st.get("pending_inputs", 0) == 0
                and arb.get("pending_events", 0) == 0
                and ctx.get("current") is None
                and not ctx.get("paused")
                and not ctx.get("queued")
            )
            if is_idle:
                if quiet_since is None:
                    quiet_since = time.monotonic()
                elif time.monotonic() - quiet_since >= min_quiet_s:
                    return
            else:
                quiet_since = None
            time.sleep(0.01)
        raise TimeoutError(f"Session {self.sid} did not become IDLE")

    def close(self):
        if self.proc:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
                self.proc.wait(timeout=8)
            except Exception:
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                    self.proc.wait(timeout=5)
                except Exception:
                    pass
        if self.log:
            self.log.close()
        self.llm.close()
        self.temp.cleanup()


def run_single_trial(
    harness: DaemonHarness,
    trial_idx: int,
    tau_s: float,
    perturbation_kind: str,
    pert_offset_s: float | None,
    cursor_hint: int,
) -> tuple[dict, int]:
    """Execute one race trial against a live R2R session and return (record, next_cursor)."""
    trial_id = f"{harness.policy}_tau{tau_s}_t{trial_idx}_{perturbation_kind}"
    # Wait for any external device holds to clear before starting trial
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        if not harness.call("task_devices").get("actions"):
            break
        time.sleep(0.01)
    harness.wait_idle(timeout=10.0, min_quiet_s=0.06)

    # For Type-V, start a background activity first whose completion fires during the LLM window.
    bg_gate = harness.root / "hold_bg"
    ext_arm_gate = harness.root / "hold_ext_arm_hold"
    bg_gate.unlink(missing_ok=True)
    ext_arm_gate.unlink(missing_ok=True)

    if perturbation_kind == "type_v":
        bg_gate.touch()
        harness.llm.arm_trial(trial_id + "_prep_v", 0.0)
        harness.send_speech("bg_work:5", event_id=f"prep_v_{trial_idx}")
        # Wait until bg_work is actually running (hold_bg keeps it active) and its decision settled
        t_dead = time.monotonic() + 8.0
        while time.monotonic() < t_dead:
            st = harness.call("conversation_status", {"session_id": harness.sid})
            insp = harness.call("session_inspect", {"session_id": harness.sid})
            arb = insp.get("arbitration") or {}
            if st.get("state") == "RUNNING" and st.get("pending_inputs", 0) == 0 and arb.get("pending_events", 0) == 0:
                break
            time.sleep(0.005)
        time.sleep(0.03)

    # Record starting journal cursor
    evs_before = harness.events(cursor_hint)
    start_cursor = evs_before[-1]["journal_cursor"] if evs_before else cursor_hint

    # Arm mock LLM with target tau_s
    harness.llm.arm_trial(trial_id, tau_s)
    orig_eid = f"orig_{trial_idx}_{uuid.uuid4().hex[:8]}"
    rev_eid = f"rev_{trial_idx}_{uuid.uuid4().hex[:8]}"
    harness.send_speech("drink:latte", event_id=orig_eid)

    # Wait until mock LLM actually receives the first request (t_g frozen)
    if not harness.llm.first_call_entered.wait(timeout=10.0):
        raise RuntimeError(f"Mock LLM did not receive first request in {trial_id}")

    barge_in_accept_ms = None
    perturbation_injected = False
    perturbation_before_commit = False

    if perturbation_kind != "none" and pert_offset_s is not None and pert_offset_s < tau_s:
        perturbation_before_commit = True
        if pert_offset_s > 0:
            time.sleep(pert_offset_s)
        perturbation_injected = True
        if perturbation_kind == "type_u":
            # User changes mind from latte -> americano while LLM is still thinking
            _, barge_in_accept_ms = harness.send_speech("revise:americano", event_id=rev_eid)
        elif perturbation_kind == "type_v":
            # Release background activity so it completes mid-inference, mutating v_s
            bg_gate.unlink(missing_ok=True)
        elif perturbation_kind == "type_a":
            # Trigger barista service via non-arbitration event source arm_busy_trig:
            # occupies barista (service_availability -> WAITING) without touching u_s or v_s!
            ext_arm_gate.touch()
            arm_eid = f"arm_{trial_idx}_{uuid.uuid4().hex[:8]}"
            harness.call("task_event", {
                "session_id": harness.sid,
                "source": "arm_busy_trig",
                "event": {"event_id": arm_eid, "type": "arm.occupy", "data": {}},
            }, timeout=15.0)
            # Wait briefly until barista starts running ext_arm_hold so availability_revision a_s changes before commit
            exec_log = harness.root / "exec.jsonl"
            d_dead = time.monotonic() + min(1.5, max(0.08, tau_s - pert_offset_s))
            while time.monotonic() < d_dead:
                if exec_log.exists() and f'"op": "ext_arm_hold"' in exec_log.read_text()[-1000:]:
                    break
                time.sleep(0.005)

    # Wait for first decision outcome specifically tied to orig_eid (ignoring any trailing __lifecycle events)
    def poll_events():
        return harness.events(start_cursor)

    def orig_outcomes(evs: list[dict]) -> list[dict]:
        matched = []
        for e in evs:
            st = e.get("status")
            res = e.get("result") or {}
            if st == "ARBITRATION_STALE_DECISION" and res.get("event_id") == orig_eid:
                matched.append(e)
            elif st == "ARBITRATION_ADMITTED":
                base = res.get("base") or {}
                if orig_eid in (base.get("event_ids") or []):
                    matched.append(e)
            elif st == "ARBITRATION_ERROR":
                matched.append(e)
        return matched

    deadline = time.monotonic() + max(12.0, tau_s + 8.0)
    first_outcome = None
    while time.monotonic() < deadline:
        evs = poll_events()
        outs = orig_outcomes(evs)
        if outs:
            first_outcome = outs[0]
            break
        time.sleep(0.01)

    # Release gates so everything can settle cleanly
    bg_gate.unlink(missing_ok=True)
    ext_arm_gate.unlink(missing_ok=True)

    # Also ensure any Type-A barista occupation completes before finishing trial
    time.sleep(0.02)

    # Check if an ARBITRATION_ERROR happened (e.g. under no_freshness when stale commit collides with active state)
    # Wait for session to finish processing (including re-arbitration if stale was caught) and settle completely
    try:
        harness.wait_idle(timeout=10.0, min_quiet_s=0.05)
    except TimeoutError:
        pass

    # If a drink activity is still executing or just finished, wait briefly for ACTIVITY_COMPLETED
    trial_evs = poll_events()
    next_cursor = trial_evs[-1]["journal_cursor"] if trial_evs else start_cursor

    orig_outs = orig_outcomes(trial_evs)
    stale_events = [e for e in orig_outs if e["status"] == "ARBITRATION_STALE_DECISION"]
    completed_drinks = [
        e for e in trial_evs
        if e["status"] == "ACTIVITY_COMPLETED"
        and e.get("result", {}).get("activity", {}).get("intent") == "drink"
    ]
    rejected_events = [e for e in trial_evs if e["status"] == "ARBITRATION_REJECTED"]

    # Determine stale commit vs false rejection vs convergence using the FIRST outcome of orig_eid
    stale_committed = False
    stale_bypass_flags = {"v_s": False, "u_s": False, "a_s": False}
    first_was_stale = bool(orig_outs and orig_outs[0]["status"] == "ARBITRATION_STALE_DECISION")
    if orig_outs and orig_outs[0]["status"] == "ARBITRATION_ADMITTED":
        first_admit = orig_outs[0].get("result", {})
        bypass = first_admit.get("stale_bypassed") or {}
        stale_bypass_flags = {
            "v_s": bool(bypass.get("v_s", False)),
            "u_s": bool(bypass.get("u_s", False)),
            "a_s": bool(bypass.get("a_s", False)),
        }
        if any(stale_bypass_flags.values()):
            stale_committed = True

    false_rejected = (perturbation_kind == "none") and first_was_stale

    # Did final executed drink match latest user intent?
    final_beverage = None
    if completed_drinks:
        final_beverage = completed_drinks[-1].get("result", {}).get("activity", {}).get("slots", {}).get("beverage")
    expected_final_beverage = "americano" if (perturbation_kind == "type_u" and perturbation_injected) else "latte"
    rearb_converged = (final_beverage == expected_final_beverage)
    executed_beverages = [
        e.get("result", {}).get("activity", {}).get("slots", {}).get("beverage")
        for e in completed_drinks
    ]
    # Also note for pessimistic_lock whether old latte was wrongly executed before revision was even accepted
    old_executed_before_revision = (
        perturbation_kind == "type_u" and perturbation_injected and ("latte" in executed_beverages)
    )

    rec = {
        "trial_idx": trial_idx,
        "policy": harness.policy,
        "tau_s": tau_s,
        "perturbation_kind": perturbation_kind,
        "pert_offset_s": round(pert_offset_s, 4) if pert_offset_s is not None else None,
        "perturbation_before_commit": perturbation_before_commit,
        "stale_detected": len(stale_events) > 0,
        "stale_detected_count": len(stale_events),
        "stale_committed": stale_committed,
        "stale_bypassed": stale_bypass_flags,
        "false_rejected": false_rejected,
        "barge_in_accept_ms": round(barge_in_accept_ms, 3) if barge_in_accept_ms is not None else None,
        "executed_beverages": executed_beverages,
        "final_beverage": final_beverage,
        "expected_final_beverage": expected_final_beverage,
        "rearb_converged": rearb_converged,
        "old_executed_before_revision": old_executed_before_revision,
        "resource_busy_rejected": len(rejected_events) > 0,
    }
    return rec, next_cursor


def build_trial_schedule(
    tau_s: float,
    seed: int,
    n_perturbed: int,
    n_clean: int,
    lambda_pert: float,
) -> list[tuple[str, float | None]]:
    """Build deterministic Poisson-arrival perturbation schedule for one (tau, seed).

    Matches HARNESS-BENCHMARK-PLAN.md Sec. 4.2:
    - n_perturbed trials drawn from Poisson arrival rate lambda_pert (events/s) over [0, tau_s]:
      first arrival t ~ Exp(lambda_pert). If t < tau_s (with 35 ms safety margin before commit
      so daemon RPC completes inside the window), perturbation fires at offset t; otherwise no
      perturbation arrives before commit.
      Perturbation type is balanced equally across Type-U, Type-V, Type-A.
    - n_clean trials strictly unperturbed (to measure False Rejection Rate).
    """
    rng = random.Random(seed * 10007 + int(round(tau_s * 1000)))
    schedule: list[tuple[str, float | None]] = []
    kinds = ["type_u", "type_v", "type_a"]
    margin = 0.045  # ensure perturbation IPC arrives cleanly before mock LLM returns
    for i in range(n_perturbed):
        kind = kinds[i % 3]
        arrival = rng.expovariate(lambda_pert)
        if arrival < max(0.01, tau_s - margin):
            schedule.append((kind, arrival))
        else:
            # Poisson process yielded 0 arrivals inside [0, tau_s]
            schedule.append(("none_poisson", None))
    for _ in range(n_clean):
        schedule.append(("none", None))
    rng.shuffle(schedule)
    return schedule


def run_worker_slice(
    build_dir: Path,
    python_home: str,
    policy: str,
    tau_s: float,
    seed: int,
    n_perturbed: int,
    n_clean: int,
    lambda_pert: float,
) -> list[dict]:
    schedule = build_trial_schedule(tau_s, seed, n_perturbed, n_clean, lambda_pert)
    harness = DaemonHarness(build_dir, policy, python_home)
    records: list[dict] = []
    try:
        harness.start()
        cursor = 0
        for idx, (kind, offset) in enumerate(schedule):
            # Periodically refresh session to avoid journal/seen bloat
            if idx > 0 and idx % 50 == 0:
                harness.reset_session()
                cursor = 0
            try:
                rec, cursor = run_single_trial(harness, idx, tau_s, kind, offset, cursor)
            except Exception as exc:
                # Recover cleanly on transient timing hiccup and retry once
                harness.reset_session()
                cursor = 0
                rec, cursor = run_single_trial(harness, idx, tau_s, kind, offset, cursor)
                rec["recovered_after"] = str(exc)
            rec["seed"] = seed
            records.append(rec)
    finally:
        harness.close()
    return records


def summarize(records: list[dict]) -> dict:
    # Group by (policy, tau_s, seed) first -> compute per-seed metrics -> aggregate across seeds (no pooling across seeds)
    by_pts: dict[tuple[str, float, int], list[dict]] = {}
    for r in records:
        key = (r["policy"], float(r["tau_s"]), int(r["seed"]))
        by_pts.setdefault(key, []).append(r)

    per_seed_stats: dict[tuple[str, float], list[dict]] = {}
    for (policy, tau_s, seed), rows in sorted(by_pts.items()):
        # Perturbed-window trials (the 150 Poisson trials, including those where Poisson had 0 arrivals)
        poisson_rows = [r for r in rows if r["perturbation_kind"] != "none"]
        clean_rows = [r for r in rows if r["perturbation_kind"] == "none"]
        hit_rows = [r for r in poisson_rows if r["perturbation_before_commit"]]
        hit_u = [r for r in hit_rows if r["perturbation_kind"] == "type_u"]
        hit_v = [r for r in hit_rows if r["perturbation_kind"] == "type_v"]
        hit_a = [r for r in hit_rows if r["perturbation_kind"] == "type_a"]

        # Stale commit rate across the Poisson workload (all 150 trials, and conditional on perturbation arrival)
        stale_all_pct = 100.0 * sum(1 for r in poisson_rows if r["stale_committed"]) / max(1, len(poisson_rows))
        stale_cond_pct = 100.0 * sum(1 for r in hit_rows if r["stale_committed"]) / max(1, len(hit_rows))
        stale_u_pct = 100.0 * sum(1 for r in hit_u if r["stale_committed"]) / max(1, len(hit_u)) if hit_u else 0.0
        stale_v_pct = 100.0 * sum(1 for r in hit_v if r["stale_committed"]) / max(1, len(hit_v)) if hit_v else 0.0
        stale_a_pct = 100.0 * sum(1 for r in hit_a if r["stale_committed"]) / max(1, len(hit_a)) if hit_a else 0.0
        # For pessimistic lock, also track old-intent-executed-before-revision rate on Type-U
        old_u_pct = 100.0 * sum(1 for r in hit_u if r["old_executed_before_revision"]) / max(1, len(hit_u)) if hit_u else 0.0

        false_rej_pct = 100.0 * sum(1 for r in clean_rows if r["false_rejected"]) / max(1, len(clean_rows))
        barge_ms = [r["barge_in_accept_ms"] for r in hit_u if r["barge_in_accept_ms"] is not None]
        rearb_rows = [r for r in hit_u if r["stale_detected"]]
        rearb_conv_pct = (
            100.0 * sum(1 for r in rearb_rows if r["rearb_converged"]) / len(rearb_rows)
            if rearb_rows else None
        )
        type_u_conv_pct = (
            100.0 * sum(1 for r in hit_u if r["rearb_converged"]) / len(hit_u)
            if hit_u else None
        )

        per_seed_stats.setdefault((policy, tau_s), []).append({
            "seed": seed,
            "n_total": len(rows),
            "n_poisson": len(poisson_rows),
            "n_clean": len(clean_rows),
            "n_perturbed_hit": len(hit_rows),
            "n_hit_u": len(hit_u),
            "n_hit_v": len(hit_v),
            "n_hit_a": len(hit_a),
            "stale_commit_rate_all_pct": round(stale_all_pct, 3),
            "stale_commit_rate_cond_pct": round(stale_cond_pct, 3),
            "stale_u_cond_pct": round(stale_u_pct, 3),
            "stale_v_cond_pct": round(stale_v_pct, 3),
            "stale_a_cond_pct": round(stale_a_pct, 3),
            "old_u_exec_pct": round(old_u_pct, 3),
            "false_rejection_rate_pct": round(false_rej_pct, 3),
            "barge_in_p50_ms": round(percentile(barge_ms, 50), 3) if barge_ms else None,
            "barge_in_p95_ms": round(percentile(barge_ms, 95), 3) if barge_ms else None,
            "rearb_convergence_pct": round(rearb_conv_pct, 3) if rearb_conv_pct is not None else None,
            "type_u_final_convergence_pct": round(type_u_conv_pct, 3) if type_u_conv_pct is not None else None,
        })

    aggregated = {}
    for (policy, tau_s), seed_list in sorted(per_seed_stats.items()):
        def med(field):
            vals = [s[field] for s in seed_list if s[field] is not None]
            return round(statistics.median(vals), 3) if vals else None
        def rng_pair(field):
            vals = [s[field] for s in seed_list if s[field] is not None]
            return [round(min(vals), 3), round(max(vals), 3)] if vals else None

        aggregated.setdefault(policy, {})[str(tau_s)] = {
            "seeds": seed_list,
            "median_stale_commit_rate_all_pct": med("stale_commit_rate_all_pct"),
            "range_stale_commit_rate_all_pct": rng_pair("stale_commit_rate_all_pct"),
            "median_stale_commit_rate_cond_pct": med("stale_commit_rate_cond_pct"),
            "median_stale_u_cond_pct": med("stale_u_cond_pct"),
            "median_stale_v_cond_pct": med("stale_v_cond_pct"),
            "median_stale_a_cond_pct": med("stale_a_cond_pct"),
            "median_old_u_exec_pct": med("old_u_exec_pct"),
            "median_false_rejection_rate_pct": med("false_rejection_rate_pct"),
            "median_barge_in_p50_ms": med("barge_in_p50_ms"),
            "median_barge_in_p95_ms": med("barge_in_p95_ms"),
            "median_rearb_convergence_pct": med("rearb_convergence_pct"),
            "median_type_u_final_convergence_pct": med("type_u_final_convergence_pct"),
        }
    return aggregated


def render_report(summary: dict, taus: list[float], args: argparse.Namespace) -> str:
    lines = [
        "# H2: Optimistic Concurrency Arbitration & Freshness Tuple Ablation Report",
        "",
        f"- Generated: {dt.datetime.now(dt.timezone.utc).isoformat()}",
        f"- Build: `{args.build}`",
        f"- Policies: {', '.join(args.policies)}",
        f"- $\\tau_{{\\mathrm{{llm}}}}$ grid (s): {taus}",
        f"- Seeds: {args.seeds} | Per-(policy, tau, seed): {args.n_perturbed} Poisson ($\\lambda={args.lambda_pert}$/s) + {args.n_clean} clean",
        "",
        "## Stale Commit Rate (% of Poisson-workload trials, median across seeds)",
        "",
        "| Policy | " + " | ".join(f"tau={t}s" for t in taus) + " | False Rej. | Barge-in P50 / P95 (tau=2.0s) |",
        "|---|" + "|".join("---:" for _ in taus) + "|---:|---:|",
    ]
    for policy in args.policies:
        if policy not in summary:
            continue
        cells = []
        for t in taus:
            st = summary[policy].get(str(t), {})
            val = st.get("median_stale_commit_rate_all_pct")
            cells.append(f"{val:.2f}%" if val is not None else "-")
        fr_vals = [summary[policy][str(t)]["median_false_rejection_rate_pct"] for t in taus if str(t) in summary[policy]]
        fr_max = max(fr_vals) if fr_vals else 0.0
        st2 = summary[policy].get("2.0") or summary[policy].get(str(taus[-1])) or {}
        b50, b95 = st2.get("median_barge_in_p50_ms"), st2.get("median_barge_in_p95_ms")
        b_str = f"{b50:.1f} / {b95:.1f} ms" if b50 is not None else "-"
        lines.append(f"| `{policy}` | " + " | ".join(cells) + f" | {fr_max:.2f}% | {b_str} |")

    lines += [
        "",
        "## Conditional Stale Commit Rate (% given perturbation arrived before commit)",
        "",
        "| Policy | tau (s) | Overall Cond. | Type-U ($u_s$) | Type-V ($v_s$) | Type-A ($a_s$) | Type-U Re-arb Conv. | Barge-in P50 (ms) |",
        "|---|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for policy in args.policies:
        if policy not in summary:
            continue
        for t in taus:
            st = summary[policy].get(str(t))
            if not st:
                continue
            conv = st.get("median_type_u_final_convergence_pct")
            b50 = st.get("median_barge_in_p50_ms")
            lines.append(
                f"| `{policy}` | {t:.1f} | {st['median_stale_commit_rate_cond_pct']:.2f}% | "
                f"{st['median_stale_u_cond_pct']:.2f}% | {st['median_stale_v_cond_pct']:.2f}% | "
                f"{st['median_stale_a_cond_pct']:.2f}% | "
                f"{f'{conv:.1f}%' if conv is not None else '-'} | "
                f"{f'{b50:.2f}' if b50 is not None else '-'} |"
            )
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=REPO / "build")
    parser.add_argument("--out", type=Path,
                        default=REPO.parent / "artifacts/r2r-technical-report/data/harness-benchmark/h2_optimistic_race")
    parser.add_argument("--policies", nargs="+", default=list(POLICIES), choices=POLICIES)
    parser.add_argument("--taus", nargs="+", type=float, default=DEFAULT_TAUS)
    parser.add_argument("--seeds", nargs="+", type=int, default=DEFAULT_SEEDS)
    parser.add_argument("--n-perturbed", type=int, default=150)
    parser.add_argument("--n-clean", type=int, default=50)
    parser.add_argument("--lambda-pert", type=float, default=0.5)
    parser.add_argument("--workers", type=int, default=8)
    parser.add_argument("--python-home", default="/usr/local")
    args = parser.parse_args()

    args.build = args.build.resolve()
    args.out.mkdir(parents=True, exist_ok=True)

    jobs = [(p, t, s) for t in sorted(args.taus, reverse=True) for p in args.policies for s in args.seeds]
    print(f"[H2] Launching {len(jobs)} independent daemon slices ({len(jobs)*(args.n_perturbed+args.n_clean)} trials) "
          f"with workers={args.workers}...", flush=True)
    t0 = time.monotonic()

    all_records: list[dict] = []
    raw_path = args.out / "raw_runs.jsonl"
    with raw_path.open("w", encoding="utf-8") as raw_out:
        with ThreadPoolExecutor(max_workers=args.workers) as pool:
            futs = {
                pool.submit(
                    run_worker_slice, args.build, args.python_home, p, t, s,
                    args.n_perturbed, args.n_clean, args.lambda_pert
                ): (p, t, s)
                for (p, t, s) in jobs
            }
            done = 0
            for fut in as_completed(futs):
                p, t, s = futs[fut]
                recs = fut.result()
                done += 1
                for r in recs:
                    raw_out.write(json.dumps(r, ensure_ascii=False) + "\n")
                raw_out.flush()
                all_records.extend(recs)
                stale_cnt = sum(1 for r in recs if r["stale_committed"])
                hit_cnt = sum(1 for r in recs if r["perturbation_before_commit"])
                fr_cnt = sum(1 for r in recs if r["false_rejected"])
                print(f"  [{done:02d}/{len(jobs)}] {p:16s} tau={t:.1f}s seed={s} | "
                      f"hits={hit_cnt:3d} stale_committed={stale_cnt:3d} false_rej={fr_cnt}", flush=True)

    elapsed_s = round(time.monotonic() - t0, 2)
    summary = summarize(all_records)
    (args.out / "summary.json").write_text(json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    manifest = {
        "experiment": "H2_optimistic_race",
        "created_at": dt.datetime.now(dt.timezone.utc).isoformat(),
        "elapsed_s": elapsed_s,
        "host": platform.platform(),
        "python": sys.version,
        "r2r_git_commit": git_commit(REPO),
        "workspace_git_commit": git_commit(REPO.parent),
        "daemon_binary": str(args.build / "bin/r2r_daemon"),
        "daemon_sha256": sha256_file(args.build / "bin/r2r_daemon"),
        "core_lib_sha256": sha256_file(args.build / "lib/libr2r_core.so"),
        "params": {
            "policies": args.policies,
            "taus_s": args.taus,
            "seeds": args.seeds,
            "n_perturbed": args.n_perturbed,
            "n_clean": args.n_clean,
            "lambda_pert": args.lambda_pert,
            "workers": args.workers,
            "total_trials": len(all_records),
        },
    }
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    report = render_report(summary, args.taus, args)
    (args.out / "REPORT.md").write_text(report, encoding="utf-8")
    print(f"[H2] Done in {elapsed_s}s. Saved to {args.out}", flush=True)
    print(report, flush=True)


if __name__ == "__main__":
    main()
