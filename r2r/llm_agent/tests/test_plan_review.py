"""Draft review preserves author intent and prevents stale approvals from dispatching."""
import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from agent_loop import AgentLoop, AgentLoopConfig
from tool_schema import build_tools
from test_agent_loop import Daemon, Model, PLAN, SPEC, response, tool


class PlanReviewTests(unittest.IsolatedAsyncioTestCase):
    async def draft(self, proposal=None, daemon=None):
        daemon = daemon or Daemon()
        agent = AgentLoop(AgentLoopConfig(), daemon, Model([response(tool(args=proposal or PLAN))]))
        result = await agent.run("normalize and count")
        self.assertEqual(result.outcome["status"], "REVIEW_REQUIRED")
        self.assertEqual(daemon.plans, [])
        return agent, daemon, result.outcome["review_bundle"]

    async def test_default_review_preserves_complete_draft(self):
        proposal = copy.deepcopy(PLAN)
        proposal.update(input={"text": "001"}, services={"normalizer": {"primitive": "Test.Marker"}},
                        roles=[{"id": "worker", "requirements": {"type": "Humanoid"}}])
        agent, daemon, bundle = await self.draft(proposal)
        for key in ("graph_version", "input", "services", "roles", "steps"):
            self.assertEqual(bundle["plan"][key], proposal[key])
        outcome = await agent.approve_and_execute(bundle, approved_digest=bundle["review_digest"])
        self.assertEqual(outcome["status"], "COMPLETED")
        self.assertEqual(daemon.plans, [bundle["plan"]])
        with self.assertRaisesRegex(ValueError, "already dispatched"):
            await agent.approve_and_execute(bundle, approved_digest=bundle["review_digest"])

    async def test_edit_after_review_requires_new_approval(self):
        agent, daemon, bundle = await self.draft()
        bundle["plan"]["input"] = {"text": "changed"}
        with self.assertRaisesRegex(ValueError, "content changed"):
            await agent.approve_and_execute(bundle, approved_digest=bundle["review_digest"])
        self.assertEqual(daemon.plans, [])

    async def test_contract_changes_block_dispatch(self):
        agent, daemon, bundle = await self.draft()
        original = daemon.validate_plan
        async def changed(plan, **options):
            result = await original(plan, **options)
            result["review"]["contracts_digest"] = "fixture-contract-v2"
            return result
        daemon.validate_plan = changed
        with self.assertRaisesRegex(ValueError, "contracts changed"):
            await agent.approve_and_execute(bundle, approved_digest=bundle["review_digest"])
        self.assertEqual(daemon.plans, [])

    async def test_review_file_is_exclusive_and_does_not_dispatch(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "review.json"
            daemon = Daemon()
            agent = AgentLoop(AgentLoopConfig(review_path=str(path)), daemon, Model([response(tool())]))
            result = await agent.run("draft")
            self.assertEqual(json.loads(path.read_text()), result.outcome["review_bundle"])
            self.assertEqual(daemon.plans, [])
            before = path.read_bytes()
            again = AgentLoop(AgentLoopConfig(review_path=str(path)), daemon, Model([response(tool())]))
            result = await again.run("another draft")
            self.assertEqual(result.outcome["status"], "FAILED")
            self.assertEqual(path.read_bytes(), before)
            self.assertEqual(daemon.plans, [])

    async def test_unknown_dispatch_response_never_replays(self):
        agent, daemon, bundle = await self.draft()
        async def lost_response(plan, **options):
            daemon.plans.append(plan)
            raise TimeoutError("response lost")
        daemon.inject_plan = lost_response
        result = await agent.approve_and_execute(bundle, approved_digest=bundle["review_digest"])
        self.assertEqual(result["status"], "UNKNOWN")
        self.assertFalse(result["retryable"])
        with self.assertRaisesRegex(ValueError, "already dispatched"):
            await agent.approve_and_execute(bundle, approved_digest=bundle["review_digest"])
        self.assertEqual(len(daemon.plans), 1)


class AuthoringSchemaTests(unittest.TestCase):
    def test_tools_share_task_structure_and_canonical_dependencies(self):
        schema = build_tools([SPEC])[1]["function"]["parameters"]
        step = schema["properties"]["steps"]["items"]
        self.assertNotIn("signals", step["properties"])
        self.assertIn("depends_on", step["properties"])
        self.assertIn("services", schema["properties"])
        self.assertIn("input", schema["properties"])
        self.assertEqual(schema["properties"]["graph_version"]["enum"], [2])
        self.assertEqual(step["required"], ["step_id"])
        self.assertIn({"required": ["service"]}, step["oneOf"])
        self.assertFalse(schema["additionalProperties"])
        self.assertFalse(step["additionalProperties"])
        self.assertEqual(step["properties"]["arbiter"]["type"], "string")
        self.assertEqual(step["properties"]["arbiter"]["minLength"], 1)
        self.assertEqual(schema["$defs"]["step"], step)


if __name__ == "__main__":
    unittest.main()
