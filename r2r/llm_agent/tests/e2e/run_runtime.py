#!/usr/bin/env python3
"""Real daemon + Worker E2E, deterministic model only. Never kills unrelated processes.

Usage: python3 llm_agent/tests/e2e/run_runtime.py --build-dir build-e2e --report-dir /tmp/report
Requires websockets in the driver's environment; the Worker uses its compiled Python ABI.
"""
import argparse
import asyncio
import copy
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import sysconfig
import time
from types import SimpleNamespace as NS
import uuid

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "llm_agent"))
from agent_loop import AgentLoop, AgentLoopConfig
from daemon_client import DaemonClient
from export_dataset import load_dataset, split_dataset, write_jsonl
from training_data import annotation_templates, build_sft_samples, index_records, latest_annotations


class ScriptedModel:
    def __init__(self, plans):
        self.plans = iter(plans)
        self.requests = []
        self.chat = NS(completions=self)

    def create(self, **kwargs):
        self.requests.append(copy.deepcopy(kwargs))
        plan = next(self.plans)
        call = NS(id=f"call_{len(self.requests)}", function=NS(
            name="submit_plan", arguments=json.dumps(plan)))
        return NS(choices=[NS(message=NS(content=None, tool_calls=[call]))])


def port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2))


def evidence(folder, label):
    return [json.loads(p.read_text()) for p in folder.glob(f"{label}-*.json")]


async def wait_until(predicate, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = await predicate()
        if result:
            return result
        await asyncio.sleep(.05)
    raise AssertionError("Timed out waiting for integration evidence")


async def exercise(daemon, report, daemon_pid):
    folder = report / "evidence"
    transcript = report / "transcripts.jsonl"
    catalog = await daemon.list_primitives(warm=True)
    write_json(report / "catalog.json", catalog)
    probe = next(p for p in catalog["primitives"] if p["id"] == "R2R.Test.AgentProbe")
    assert probe["spec_declared"], probe
    checks = []

    async def terminal(sid):
        data = await daemon.session_report(sid)
        if data["summary"]["status"] in {"COMPLETED", "FAILED", "CANCELLED"}:
            return data

    async def audit(name, result):
        for index, attempt in enumerate(result.attempts):
            assert attempt.session_id, attempt.to_transcript()
            actual = await daemon.session_report(attempt.session_id)
            write_json(report / f"{name}-{index}-session.json", actual)
            assert actual["summary"]["context_id"] == attempt.context_id, actual
            assert actual["summary"]["task_description"] == f"E2E {name}", actual
            assert actual["events"], actual
            disk_events = [json.loads(line) for line in
                           (report / "journal" / f"{attempt.session_id}.jsonl").read_text().splitlines()]
            assert any(e.get("context_id") == attempt.context_id
                       and e.get("task_description") == f"E2E {name}" for e in disk_events)
        assert len({a.context_id for a in result.attempts}) == len(result.attempts)
        assert len({a.session_id for a in result.attempts}) == len(result.attempts)

    def plan(label, **params):
        return {"steps": [{"step_id": "probe", "action": "R2R.Test.AgentProbe", "params": {
            "evidence_dir": str(folder), "label": label, **params}}]}

    async def run(name, plans, **config):
        model = ScriptedModel(plans)
        cfg = AgentLoopConfig(transcript_path=str(transcript), poll_interval_s=.05,
                              session_discover_timeout_s=15, **config)
        result = await AgentLoop(cfg, daemon, model).run(f"E2E {name}")
        await audit(name, result)
        return result, model

    # A static task loaded from disk independently validates the task registry/Worker path.
    await daemon.call("execute_task", {"task_name": "agent_e2e_static"})
    async def static_session():
        sessions = (await daemon.list_sessions(limit=100))["sessions"]
        for s in sessions:
            if s.get("task_name") == "agent_e2e_static":
                return await terminal(s["session_id"])
    static = await wait_until(static_session)
    write_json(report / "static-session.json", static)
    assert static["summary"]["status"] == "COMPLETED", static
    assert len(evidence(folder, "static")) == 1
    checks.append("static_task_real_worker")

    success, _ = await run("success", [plan("success")])
    assert success.outcome["status"] == "COMPLETED", success.outcome
    assert len(evidence(folder, "success")) == 1
    assert evidence(folder, "success")[0]["pid"] not in {os.getpid(), daemon_pid}
    checks.append("sidecar_success_metadata_events")

    invalid = plan("invalid")
    invalid["steps"][0]["action"] = "R2R.Test.DoesNotExist"
    repaired, model = await run("validation", [invalid, plan("repaired")])
    assert repaired.outcome["status"] == "COMPLETED", repaired.outcome
    assert len(repaired.attempts) == 1 and len(model.requests) == 2
    assert not evidence(folder, "invalid") and len(evidence(folder, "repaired")) == 1
    assert any('"validated": false' in m.get("content", "")
               for m in model.requests[1]["messages"] if m["role"] == "tool")
    checks.append("validation_repair_without_invalid_execution")

    replanned, model = await run("replan", [plan("failed", fail=True), plan("replanned")])
    assert replanned.outcome["status"] == "COMPLETED", replanned.outcome
    assert [a.outcome["status"] for a in replanned.attempts] == ["FAILED", "COMPLETED"]
    first, second = replanned.attempts
    assert first.outcome["first_error_class"] == "PRIMITIVE_ERROR", first.outcome
    assert first.to_transcript()["outcome"]["auto_reward"] == -.5
    assert second.parent_context_id == first.context_id
    assert first.root_context_id == second.root_context_id
    assert len(evidence(folder, "failed")) == len(evidence(folder, "replanned")) == 1
    assert not evidence(folder, "failed")[0]["success"]
    assert evidence(folder, "replanned")[0]["success"]
    assert "agent probe intentional failure" in str(model.requests[1]["messages"])
    checks.append("real_execution_failure_then_replan")

    limited, _ = await run("limit", [plan("limit", fail=True), plan("limit", fail=True)], max_replans=1)
    assert limited.outcome["status"] == "FAILED" and len(limited.attempts) == 2
    assert len(evidence(folder, "limit")) == 2
    checks.append("real_replan_limit")

    slow, _ = await run("timeout", [plan("slow", delay_s=2.0)], session_wait_timeout_s=.15)
    assert slow.outcome["status"] == "UNKNOWN", slow.outcome
    assert len(slow.attempts) == 1 and slow.outcome["first_error_class"] == "PollTimeout"
    completed = await wait_until(lambda: terminal(slow.session_id))
    write_json(report / "timeout-eventual-session.json", completed)
    assert completed["summary"]["status"] == "COMPLETED", completed
    assert len(evidence(folder, "slow")) == 1  # Never dispatched again or globally cancelled.
    checks.append("unknown_no_duplicate_eventual_completion")

    records = [json.loads(line) for line in transcript.read_text().splitlines()]
    assert len(records) == 7, len(records)
    assert records[-1]["outcome"]["auto_reward"] is None
    dataset = load_dataset(str(transcript))
    train, val = split_dataset(dataset, .5, 42)
    assert len(dataset) == 6
    assert not ({r["root_context_id"] for r in train} & {r["root_context_id"] for r in val})
    write_jsonl(train, str(report / "train.jsonl"))
    write_jsonl(val, str(report / "val.jsonl"))
    checks.append("per_attempt_transcript_and_chain_split")

    raw_before = transcript.read_bytes()
    indexed = index_records(records)
    reviews = annotation_templates(records)
    assert len(reviews) == 8  # validation repair has two decisions in one attempt
    for review in reviews:
        if review["source_execution"]["status"] == "COMPLETED":
            # Simulated review for schema testing, NOT expert human labels.
            review.update(review_status="approved", reviewer="e2e-simulated-review",
                          plan_quality="correct", goal_satisfied=True)
    write_jsonl(reviews, str(report / "annotations.jsonl"))
    assert len(latest_annotations(reviews, indexed)) == 8
    checks.append("versioned_trace_and_separate_review_validation")
    sft = build_sft_samples(records, reviews)
    assert len(sft) == 3  # success + repaired validation + final replanned decision
    sft_train, sft_val = split_dataset(sft, .34, 42)
    assert not ({r["root_context_id"] for r in sft_train} & {r["root_context_id"] for r in sft_val})
    write_jsonl(sft_train, str(report / "sft_train.jsonl"))
    write_jsonl(sft_val, str(report / "sft_val.jsonl"))
    for row in sft:
        source = indexed[row["context_id"]]
        index = next(i for i, message in enumerate(source["messages"])
                     if message["message_id"] == row["metadata"]["target_message_id"])
        assert len(row["prompt"]) == index and len(row["completion"]) == 1
        assert row["completion"][0]["role"] == "assistant"
        assert all("message_id" not in message for message in row["prompt"] + row["completion"])
    replan_row = next(row for row in sft if row["context_id"] == replanned.context_id)
    assert "agent probe intentional failure" in str(replan_row["prompt"])
    assert len(replan_row["completion"]) == 1
    checks.append("decision_sft_without_failed_targets_or_future_feedback")

    correction = copy.deepcopy(next(review for review in reviews
                                    if review["source_execution"]["status"] == "FAILED"))
    correction.update(review_status="approved", reviewer="e2e-simulated-correction", plan_quality="correct")
    correction["corrected_response"] = copy.deepcopy(correction["source_response"])
    correction["corrected_response"]["tool_calls"][0]["function"]["arguments"]["steps"][0]["params"]["fail"] = False
    corrected = build_sft_samples(records, [correction])
    assert len(corrected) == 1
    assert corrected[0]["metadata"]["target_execution"] == {
        "status": "UNVERIFIED", "session_id": None, "evidence_message_ids": []}
    write_json(report / "corrected_sample_fixture.json", corrected[0])
    assert transcript.read_bytes() == raw_before
    checks.append("human_correction_does_not_inherit_execution_evidence")
    return {"checks": checks, "transcripts": len(records), "dataset_records": len(dataset),
            "annotation_records": len(reviews), "sft_samples": len(sft),
            "worker_pids": sorted({r["pid"] for p in folder.glob("*.json") for r in [json.loads(p.read_text())]})}


async def main(args):
    build = args.build_dir.resolve()
    report = args.report_dir.resolve()
    report.mkdir(parents=True, exist_ok=False)  # Never reuse stale evidence.
    folder = report / "evidence"
    folder.mkdir()
    ws_port, zenoh_port = port(), port()
    unique = uuid.uuid4().hex[:10]
    sock = f"/tmp/r2r-agent-{unique}.sock"
    manifest = {"uuid": f"agent_e2e_{unique}", "morphology": {"type": "TestNode"},
                "capabilities": [{"id": "R2R.Test.AgentProbe", "implementations": [{
                    "name": "python", "profiles": [{"name": "default", "quality": 1.0,
                    "costs": {"latency": .01, "energy": .01}}]}]}]}
    write_json(report / "manifest.yaml", manifest)  # JSON is a YAML subset, no PyYAML needed.
    write_json(report / "tasks.yaml", {"tasks": [{"id": "agent_e2e_static", "type": "graph", "steps": [{
        "step_id": "probe", "action": "R2R.Test.AgentProbe", "params": {
            "evidence_dir": str(folder), "label": "static"}}]}]})
    # Isolated discovery directory contains only the standard-path test primitive.
    primitives = report / "primitives"
    primitives.mkdir()
    (primitives / "R2R_Test_AgentProbe.py").symlink_to(ROOT / "primitives/python/R2R_Test_AgentProbe.py")
    config = {"node": {"manifest_path": "manifest.yaml", "log_level": "info"},
              "network": {"interface_ip": "127.0.0.1", "zenoh": {
                  "mode": "peer", "listen_port": zenoh_port, "connect": []},
                  "visualization": {"port": ws_port}},
              "daemon": {"socket_path": sock},
              "tasks": {"config_path": "tasks.yaml", "journal_dir": "journal"},
              "extensions": {"python_primitive_dir": str(primitives)},
              "security": {"cluster_secret": unique, "local_auth": True},
              "time_sync": {"enabled": False}}
    write_json(report / "node.yaml", config)
    env = os.environ.copy()
    env.pop("PYTHONHOME", None)
    env.update(R2R_STATE_FILE=str(report / "current_project.json"),
               XDG_STATE_HOME=str(report / "state"), XDG_CONFIG_HOME=str(report / "config"),
               R2R_WORKER_BIN=str(build / "bin/r2r_worker"),
               R2R_PROCESS_POOL_SIZE="2", R2R_MULTIPROCESS="1", PYTHONNOUSERSITE="1",
               LD_LIBRARY_PATH=str(build / "lib") + ":" + str(args.python_library_dir.resolve()),
               PYTHONHOME=str(args.python_home.resolve()),
               PYTHONPATH=str(ROOT / "r2r_core/python_runtime") + ":" + str(build / "lib"))
    process = None
    summary = {"status": "FAILED", "report_dir": str(report), "model": "deterministic substitute",
               "runtime": "real daemon + Python Workers", "build_dir": str(build),
               "python_home": str(args.python_home.resolve()),
               "python_library_dir": str(args.python_library_dir.resolve()), "local_auth": True}
    try:
        with (report / "daemon.log").open("w") as log:
            process = subprocess.Popen([str(build / "bin/r2r_daemon"), str(report / "node.yaml")],
                                       cwd=report, env=env, stdout=log, stderr=subprocess.STDOUT,
                                       start_new_session=True)
            async def ready():
                if process.poll() is not None:
                    raise RuntimeError(f"daemon exited {process.returncode}; see {report / 'daemon.log'}")
                try:
                    async with DaemonClient(f"ws://127.0.0.1:{ws_port}", timeout=2) as client:
                        await client.list_nodes()
                    return True
                except (OSError, TimeoutError):
                    return False
            await wait_until(ready, 45)
            tag = sock.translate(str.maketrans({"/": "_", "@": "_", ":": "_", ".": "_"}))
            token = (report / "config/r2r" / f"token_{tag}").read_text().strip()
            async with DaemonClient(f"ws://127.0.0.1:{ws_port}", token=token, timeout=30) as daemon:
                summary.update(await exercise(daemon, report, process.pid))
            summary["status"] = "PASSED"
    except Exception as error:
        summary["error"] = repr(error)
        raise
    finally:
        if process is not None:
            try:
                os.killpg(process.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                summary["cleanup_forced"] = True
            # Clean up only the process group created by this runner (including lingering Workers).
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait()
        Path(sock).unlink(missing_ok=True)
        write_json(report / "summary.json", summary)
        print(json.dumps(summary, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build-e2e")
    parser.add_argument("--report-dir", type=Path, required=True)
    parser.add_argument("--python-home", type=Path, default=Path(sys.base_prefix),
                        help="Python prefix matching the compiled default Worker")
    parser.add_argument("--python-library-dir", type=Path, default=Path(sysconfig.get_config_var("LIBDIR")),
                        help="Directory containing the compiled Worker's libpython; precedes /usr/local")
    asyncio.run(main(parser.parse_args()))
