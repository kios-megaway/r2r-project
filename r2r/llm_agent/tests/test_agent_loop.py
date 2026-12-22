"""Offline regression: Models, daemon, GPU or third-party Python packages are not required."""
import asyncio
import copy
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace as NS
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from agent_loop import AgentLoop, AgentLoopConfig, compute_auto_reward, save_transcript
from daemon_client import DaemonError


SPEC = {"id": "Test.Marker", "spec_declared": True, "args": []}
PLAN = {"graph_version": 2, "steps": [{"step_id": "marker", "action": "Test.Marker"}]}

def auto_config(**kwargs):
    return AgentLoopConfig(execution_mode="auto", **kwargs)


def tool(name="submit_plan", args=None, call_id="call"):
    return NS(id=call_id, function=NS(name=name, arguments=json.dumps(PLAN if args is None else args)))


def response(*calls, content=None):
    return NS(choices=[NS(message=NS(content=content, tool_calls=list(calls)))])


class Model:
    def __init__(self, responses):
        self.responses = iter(responses)
        self.requests = []
        self.chat = NS(completions=self)

    def create(self, **kwargs):
        self.requests.append(copy.deepcopy(kwargs))
        answer = next(self.responses)
        if isinstance(answer, Exception):
            raise answer
        return answer


class Daemon:
    def __init__(self, statuses=("COMPLETED",), delayed=False, validation=None):
        self.statuses = statuses
        self.delayed = delayed
        self.validation = list(validation or [])
        self.plans = []
        self.validated = []
        self.discoveries = 0
        self.report_calls = []
        self.list_node_calls = 0
        self.cancel_calls = 0

    async def list_primitives(self, **kwargs):
        return {"primitives": [SPEC]}

    async def validate_plan(self, plan, **options):
        self.validated.append(copy.deepcopy(plan))
        result = self.validation.pop(0) if self.validation else {"valid": True}
        if options.get("review") and result.get("valid"):
            from agent_loop import _snapshot_id
            result.update(coverage={"contracts_complete": True}, review={
                "plan_digest": _snapshot_id(plan), "contracts_digest": "fixture-contract-v1", "steps": plan["steps"]})
        return result

    async def inject_plan(self, plan, **options):
        self.plans.append(copy.deepcopy(plan))
        self.discoveries = 0
        return {}

    async def list_sessions(self, **kwargs):
        self.discoveries += 1
        plans = self.plans
        if self.delayed and len(plans) > 1 and self.discoveries == 1:
            plans = plans[:-1]  # New distribution is not yet visible. Only last round of session can be seen.
        return {"sessions": [{"session_id": f"s{i}", "context_id": p["metadata"]["context_id"]}
                             for i, p in reversed(list(enumerate(plans)))]}

    async def session_report(self, session_id, include_events=True):
        self.report_calls.append((session_id, include_events))
        status = self.statuses[int(session_id[1:])]
        return {"summary": {"status": status,
                            "first_error_class": "PrimitiveError" if status == "FAILED" else "None",
                            "first_error_detail": "marker failed" if status == "FAILED" else ""},
                "events": [{"session_id": session_id, "status": status, "result": {"detail": "evidence"}}]}

    async def list_nodes(self):
        self.list_node_calls += 1
        return {"nodes": []}

    async def cancel(self):
        self.cancel_calls += 1
        raise AssertionError("观察失败不能全局取消其他任务")


class AgentLoopTests(unittest.IsolatedAsyncioTestCase):
    async def test_harness_trace_is_opt_in_and_uses_fixed_watermark(self):
        class TracedDaemon(Daemon):
            def __init__(self):
                super().__init__()
                self.trace_calls=[]
            async def session_trace(self, sid, **options):
                self.trace_calls.append(options)
                cursor=options['after']+1
                return {'schema_version':'r2r.harness.trace.v1', 'trace_id':sid,
                    'summary':{'status':'COMPLETED','stop_confirmation':'CONFIRMED' if cursor==1 else 'UNKNOWN'},
                    'page':{'events':[{'journal_cursor':cursor}], 'through':2,
                            'next_cursor':cursor,'has_more':cursor<2}}
        default=TracedDaemon()
        await AgentLoop(auto_config(),default,Model([response(tool())])).run('test')
        self.assertEqual(default.trace_calls,[])
        enabled=TracedDaemon()
        result=await AgentLoop(auto_config(collect_trace=True),enabled,Model([response(tool())])).run('test')
        self.assertNotIn('trace_error',result.outcome)
        self.assertTrue(result.outcome['trace']['complete'])
        self.assertEqual(enabled.trace_calls[1]['through'],2)
        self.assertEqual(result.outcome['trace']['summary']['stop_confirmation'],'CONFIRMED')

    async def test_uncertain_execution_does_not_replan(self):
        scenarios = [
            ({"first_error_class": error}, False, False)
            for error in ("TRANSPORT_ERROR", "TRANSPORT", "Transport", "NODE_LOST", "NodeLost", "TIMEOUT")
        ] + [({"stop_confirmation": state}, False, False) for state in ("PENDING", "UNKNOWN")]
        scenarios += [({}, True, False), ({}, False, True)]
        for fields, unconfirmed_event, missing_events in scenarios:
            with self.subTest(fields=fields, unconfirmed_event=unconfirmed_event, missing_events=missing_events):
                class UncertainDaemon(Daemon):
                    async def session_report(self, sid, include_events=True):
                        report = await super().session_report(sid, include_events)
                        report['summary'].update(fields)
                        if include_events and missing_events:
                            raise RuntimeError('terminal evidence unavailable')
                        if unconfirmed_event:
                            report['events'][0]['status'] = 'RESULT_UNCONFIRMED'
                        return report
                daemon = UncertainDaemon(statuses=("FAILED", "COMPLETED"))
                model = Model([response(tool()), response(tool())])
                result = await AgentLoop(auto_config(max_replans=2), daemon, model).run('act')
                self.assertEqual(result.outcome['status'], 'FAILED')
                self.assertTrue(result.outcome['execution_uncertain'])
                self.assertFalse(result.outcome['retryable'])
                self.assertIsNone(result.outcome['auto_reward'])
                self.assertEqual(len(daemon.plans), 1)
                self.assertEqual(len(model.requests), 1)

    async def test_trace_failure_does_not_override_task_outcome(self):
        class BrokenTrace(Daemon):
            async def session_trace(self,*args,**kwargs):raise RuntimeError('trace unavailable')
        result=await AgentLoop(auto_config(collect_trace=True),BrokenTrace(),Model([response(tool())])).run('test')
        self.assertEqual(result.outcome['status'],'COMPLETED')
        self.assertIn('trace unavailable',result.outcome['trace_error'])

    async def test_planner_uses_versioned_capability_contract(self):
        class CatalogDaemon(Daemon):
            async def capability_catalog(self,**options):
                return {'items':[{'schema_version':'r2r.capability.v1','id':'Test.Marker',
                    'primitive_reference':'Test.Marker@1.2.3','resolved':True,
                    'contract_sha256':'a'*64,'summary':'versioned marker','args':[]}], 'next_after':None}
        daemon=CatalogDaemon();model=Model([response(tool())])
        result=await AgentLoop(auto_config(),daemon,model).run('test')
        self.assertEqual(result.capability_contracts[0]['primitive_reference'],'Test.Marker@1.2.3')
        self.assertIn('Test.Marker@1.2.3',model.requests[0]['messages'][0]['content'])
        self.assertIn('Test.Marker@1.2.3',json.dumps(model.requests[0]['tools']))

    async def test_milestone_fail_does_not_implicitly_reexecute_actions(self):
        plan = copy.deepcopy(PLAN)
        plan["steps"][0]["milestone"] = {"enabled": True}
        d = Daemon(statuses=("FAILED",))
        result = await AgentLoop(auto_config(max_replans=2), d, Model([response(tool(args=plan))])).run("check")
        self.assertEqual(len(d.plans), 1)
        self.assertFalse(result.outcome["retryable"])
        self.assertIsNone(result.outcome["auto_reward"])

    async def test_milestone_completed_requires_review_not_automatic_positive(self):
        plan = copy.deepcopy(PLAN)
        plan["steps"][0]["milestone"] = {"enabled": True, "on_fail": "continue"}
        d = Daemon()
        result = await AgentLoop(auto_config(), d, Model([response(tool(args=plan))])).run("check")
        self.assertEqual(result.outcome["status"], "COMPLETED")
        self.assertIsNone(result.outcome["auto_reward"])
        self.assertTrue(result.outcome["milestone_review_required"])

    async def test_foreach_failure_does_not_replay_whole_batch(self):
        plan = {"steps": [{"step_id": "collect", "foreach": {"from": "goal", "steps": PLAN["steps"]}}]}
        d = Daemon(statuses=("FAILED",))
        result = await AgentLoop(auto_config(max_replans=2), d, Model([response(tool(args=plan))])).run("collect")
        self.assertEqual(len(d.plans), 1)
        self.assertFalse(result.outcome["retryable"])
        self.assertIsNone(result.outcome["auto_reward"])

    async def test_success_metadata_events_and_reward(self):
        d = Daemon()
        result = await AgentLoop(auto_config(), d, Model([response(tool())])).run("原始目标")
        self.assertEqual(d.plans[0]["metadata"]["description"], "原始目标")
        self.assertEqual(result.session_id, "s0")
        self.assertEqual(len(result.attempts), 1)
        self.assertEqual(result.to_transcript()["outcome"]["auto_reward"], 1)
        self.assertEqual(result.outcome["events"][0]["result"], {"detail": "evidence"})
        self.assertEqual(d.report_calls, [("s0", False), ("s0", True)])

    async def test_replan_delayed_session_unique_ids_and_snapshots(self):
        d = Daemon(("FAILED", "COMPLETED"), delayed=True)
        model = Model([response(tool(call_id="first")), response(tool(call_id="second"))])
        with tempfile.TemporaryDirectory() as tmp:
            path = str(Path(tmp) / "attempts.jsonl")
            result = await AgentLoop(auto_config(transcript_path=path), d, model).run("原始目标", "external")
            records = [json.loads(line) for line in Path(path).read_text().splitlines()]
        first, second = result.attempts
        self.assertNotEqual(first.context_id, second.context_id)
        self.assertEqual(first.parent_context_id, "external")
        self.assertEqual(second.parent_context_id, first.context_id)
        self.assertEqual(first.root_context_id, second.root_context_id)
        self.assertEqual([a.session_id for a in result.attempts], ["s0", "s1"])
        self.assertEqual([r["outcome"]["status"] for r in records], ["FAILED", "COMPLETED"])
        self.assertEqual([r["outcome"]["auto_reward"] for r in records], [-0.5, 1.0])
        self.assertLess(len(first.messages), len(second.messages))
        self.assertEqual(first.messages[-1]["tool_call_id"], "first")
        self.assertIn("evidence", str(model.requests[1]["messages"]))
        self.assertTrue(all(p["metadata"]["description"] == "原始目标" for p in d.plans))
        result.messages[0]["content"] = "mutated"
        self.assertNotEqual(first.messages[0]["content"], "mutated")
        exported = first.to_transcript()
        exported["messages"][0]["content"] = "changed"
        self.assertNotEqual(first.messages[0]["content"], "changed")

    async def test_failure_saved_before_next_model_call(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "attempts.jsonl"
            class CheckedModel(Model):
                def create(self, **kwargs):
                    if self.requests:
                        records = [json.loads(line) for line in path.read_text().splitlines()]
                        self_test.assertEqual(len(records), 1)
                        self_test.assertEqual(records[0]["outcome"]["status"], "FAILED")
                    return super().create(**kwargs)
            self_test = self
            model = CheckedModel([response(tool()), RuntimeError("model offline")])
            result = await AgentLoop(auto_config(transcript_path=str(path)), Daemon(("FAILED",)), model).run("goal")
            self.assertEqual(result.outcome["first_error_class"], "ModelError")
            self.assertIsNone(result.session_id)  # Do not inherit the failure of the previous round session
            self.assertEqual(len(path.read_text().splitlines()), 2)

    async def test_validation_repair_is_one_attempt(self):
        issue = {"field": "steps", "code": "bad"}
        d = Daemon(validation=[{"valid": False, "issues": [issue]}, {"valid": True}])
        m = Model([response(tool()), response(tool())])
        result = await AgentLoop(auto_config(), d, m).run("goal")
        self.assertEqual(len(result.attempts), 1)
        self.assertEqual(len(d.plans), 1)
        self.assertEqual(d.validated[0]["metadata"], d.validated[1]["metadata"])
        self.assertIn('"code": "bad"', m.requests[1]["messages"][-1]["content"])

    async def test_replan_limit(self):
        d = Daemon(("FAILED", "FAILED"))
        result = await AgentLoop(auto_config(max_replans=1), d,
                                 Model([response(tool()), response(tool())])).run("goal")
        self.assertEqual(len(d.plans), 2)
        self.assertEqual(len(result.attempts), 2)
        self.assertEqual(result.outcome["status"], "FAILED")

    async def test_cancelled_not_replanned(self):
        d = Daemon(("CANCELLED",))
        result = await AgentLoop(auto_config(), d, Model([response(tool())])).run("goal")
        self.assertEqual(len(d.plans), 1)
        self.assertIsNone(result.to_transcript()["outcome"]["auto_reward"])

    async def test_poll_timeout_does_not_duplicate_or_cancel(self):
        d = Daemon(("RUNNING",))
        cfg = auto_config(poll_interval_s=.001, session_wait_timeout_s=.004)
        result = await AgentLoop(cfg, d, Model([response(tool())])).run("goal")
        self.assertEqual(result.outcome["status"], "UNKNOWN")
        self.assertEqual(result.outcome["first_error_class"], "PollTimeout")
        self.assertEqual(result.session_id, "s0")
        self.assertIsNone(result.to_transcript()["outcome"]["auto_reward"])
        self.assertEqual(len(d.plans), 1)
        self.assertEqual(d.cancel_calls, 0)

    async def test_session_not_found_does_not_replan(self):
        d = Daemon()
        async def empty(**kwargs): return {"sessions": []}
        d.list_sessions = empty
        result = await AgentLoop(auto_config(session_discover_timeout_s=.001), d,
                                 Model([response(tool())])).run("goal")
        self.assertEqual(result.outcome["first_error_class"], "SessionNotFound")
        self.assertEqual(result.outcome["status"], "UNKNOWN")
        self.assertEqual(len(d.plans), 1)

    async def test_ambiguous_inject_timeout_does_not_replan(self):
        d = Daemon()
        async def inject(plan):
            d.plans.append(plan)
            raise TimeoutError("response lost after dispatch")
        d.inject_plan = inject
        result = await AgentLoop(auto_config(), d, Model([response(tool())])).run("goal")
        self.assertEqual(result.outcome["status"], "UNKNOWN")
        self.assertEqual(len(d.plans), 1)
        self.assertIsNone(result.to_transcript()["outcome"]["auto_reward"])

    async def test_report_connection_loss_keeps_session_id(self):
        d = Daemon()
        async def report(*args, **kwargs): raise ConnectionError("offline")
        d.session_report = report
        result = await AgentLoop(auto_config(), d, Model([response(tool())])).run("goal")
        self.assertEqual(result.session_id, "s0")
        self.assertEqual(result.outcome["status"], "UNKNOWN")
        self.assertEqual(len(result.attempts), 1)

    async def test_event_fetch_failure_does_not_overwrite_terminal_state(self):
        d = Daemon()
        original = d.session_report
        async def report(session_id, include_events=True):
            if include_events: raise ConnectionError("audit fetch unavailable")
            return await original(session_id, include_events=False)
        d.session_report = report
        result = await AgentLoop(auto_config(), d, Model([response(tool())])).run("goal")
        self.assertEqual(result.outcome["status"], "COMPLETED")
        self.assertIn("events_error", result.outcome)

    async def test_dispatch_rejection_is_recorded(self):
        d = Daemon()
        async def inject(plan): raise DaemonError("rejected", {"issues": ["invalid"]})
        d.inject_plan = inject
        result = await AgentLoop(auto_config(max_replans=0), d, Model([response(tool())])).run("goal")
        self.assertEqual(result.outcome["first_error_class"], "DispatchError")
        self.assertFalse(result.outcome["dispatched"])
        self.assertIsNone(result.session_id)

    async def test_multiple_tool_calls_all_answered_only_one_plan_dispatched(self):
        calls = [tool("list_nodes", {}, "nodes"), tool(call_id="submit"),
                 tool(call_id="extra"), tool("list_nodes", {}, "late_nodes")]
        d = Daemon()
        result = await AgentLoop(auto_config(), d, Model([response(*calls)])).run("goal")
        replies = [m for m in result.messages if m["role"] == "tool"]
        self.assertEqual([m["tool_call_id"] for m in replies], [c.id for c in calls])
        self.assertTrue(json.loads(replies[-1]["content"])["skipped"])
        self.assertEqual(len(d.plans), 1)
        self.assertEqual(d.list_node_calls, 1)

    async def test_invalid_json_and_nonobject_args_are_repairable(self):
        for args in ("{", "[]", "null"):
            with self.subTest(args=args):
                bad = tool()
                bad.function.arguments = args
                d = Daemon()
                result = await AgentLoop(auto_config(), d,
                                         Model([response(bad), response(tool())])).run("goal")
                self.assertEqual(result.outcome["status"], "COMPLETED")
                self.assertEqual(len(d.plans), 1)

    async def test_no_tool_call_stops_instead_of_retrying_refusal(self):
        d = Daemon()
        result = await AgentLoop(auto_config(), d, Model([response(content="cannot do that")])).run("goal")
        self.assertEqual(result.outcome["first_error_class"], "NoToolCall")
        self.assertEqual(len(result.attempts), 1)
        self.assertEqual(d.plans, [])

    async def test_async_model_supported(self):
        class AsyncModel(Model):
            async def create(self, **kwargs):
                await asyncio.sleep(0)
                return super().create(**kwargs)
        result = await AgentLoop(auto_config(), Daemon(), AsyncModel([response(tool())])).run("goal")
        self.assertEqual(result.outcome["status"], "COMPLETED")

    async def test_explicit_save_exports_all_attempts(self):
        result = await AgentLoop(auto_config(), Daemon(("FAILED", "COMPLETED")),
                                 Model([response(tool()), response(tool())])).run("goal")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "nested" / "run.jsonl"
            save_transcript(result, str(path))
            records = [json.loads(line) for line in path.read_text().splitlines()]
        self.assertEqual(len(records), 2)
        self.assertEqual(records[1]["parent_context_id"], records[0]["context_id"])
        self.assertNotIn("attempts", records[0])

    async def test_tool_iteration_limit(self):
        d = Daemon()
        result = await AgentLoop(auto_config(max_tool_iterations=2, max_replans=0), d,
                                 Model([response(tool("unknown", {})), response(tool("list_nodes", {}))])).run("goal")
        self.assertEqual(result.outcome["first_error_class"], "MaxToolIterations")
        self.assertEqual(d.plans, [])

    async def test_list_nodes_failure_is_saved_without_replanning(self):
        d = Daemon()
        async def fail(): raise ConnectionError("unavailable")
        d.list_nodes = fail
        result = await AgentLoop(auto_config(), d,
                                 Model([response(tool("list_nodes", {}), tool(call_id="skipped"))])).run("goal")
        self.assertEqual(result.outcome["first_error_class"], "DaemonCommunicationError")
        self.assertEqual(len(result.attempts), 1)
        self.assertTrue(json.loads(result.messages[-1]["content"])["skipped"])
        self.assertIsNone(result.to_transcript()["outcome"]["auto_reward"])

    async def test_sync_model_does_not_run_on_event_loop_thread(self):
        import threading
        main_thread = threading.get_ident()
        class ThreadCheckedModel(Model):
            def create(self, **kwargs):
                if threading.get_ident() == main_thread:
                    raise RuntimeError("model blocked event loop thread")
                return super().create(**kwargs)
        result = await AgentLoop(auto_config(), Daemon(), ThreadCheckedModel([response(tool())])).run("goal")
        self.assertEqual(result.outcome["status"], "COMPLETED")

    def test_failed_without_error_class_never_gets_success_reward(self):
        self.assertEqual(compute_auto_reward({"status": "FAILED", "first_error_class": "None"}), -.5)

    def test_daemon_wire_error_class_rewards(self):
        for name, reward in {"PRECONDITION": -.8, "TIMEOUT": .3, "PRIMITIVE_ERROR": -.5,
                             "NODE_LOST": 0, "RESOURCE_MISSING": 0, "CANCELLED": None,
                             "NONE": -.5, "Timeout": .3, "NodeLost": 0}.items():
            with self.subTest(error_class=name):
                self.assertEqual(compute_auto_reward({"status": "FAILED", "first_error_class": name}), reward)

    async def test_versioned_capture_has_stable_ids_and_no_credentials(self):
        from training_data import index_records
        model = Model([response(tool(call_id="first")), response(tool(call_id="second"))])
        config = auto_config(model="checkpoint-name", model_revision="commit-123",
                                 openai_api_key="do-not-record-key", daemon_token="do-not-record-token",
                                 generation_parameters={"temperature": .2, "seed": 7})
        result = await AgentLoop(config, Daemon(("FAILED", "COMPLETED")), model).run("goal")
        records = [a.to_transcript() for a in result.attempts]
        index_records(records)
        first, second = records
        self.assertEqual(first["schema_version"], "r2r.transcript.v2")
        self.assertEqual(first["model"]["revision"], "commit-123")
        self.assertEqual(first["tools"], model.requests[0]["tools"])
        self.assertEqual(first["messages"], second["messages"][:len(first["messages"])])
        self.assertEqual(len(first["decision_message_ids"]), 1)
        self.assertEqual(len(second["decision_message_ids"]), 1)
        self.assertNotEqual(first["decision_message_ids"], second["decision_message_ids"])
        self.assertNotIn("do-not-record", json.dumps(records))
        for request in model.requests:
            self.assertEqual(request["temperature"], .2)
            self.assertEqual(request["seed"], 7)
            self.assertTrue(all("message_id" not in message for message in request["messages"]))
        first["tools"][0]["function"]["name"] = "changed"
        self.assertNotEqual(result.attempts[0].tools[0]["function"]["name"], "changed")

    def test_generation_parameters_cannot_override_request_or_add_credentials(self):
        for parameters in ({"model": "other"}, {"api_key": "secret"}, {"extra_headers": {}},
                           {"temperature": float("nan")}, {"temperature": {"api_key": "secret"}}):
            with self.assertRaises(ValueError):
                auto_config(generation_parameters=parameters)

    def test_configuration_limits(self):
        for kwargs in ({"max_replans": -1}, {"max_tool_iterations": 0}, {"poll_interval_s": 0}):
            with self.assertRaises(ValueError):
                auto_config(**kwargs)


if __name__ == "__main__":
    unittest.main()
