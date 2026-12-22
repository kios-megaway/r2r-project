"""Repository-only integration test: real Daemon/Workers and local HTTP mocks."""
import json
import os
import shutil
import sys
import tempfile
import threading
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / "r2r_core/tests"))
import test_arbitration_e2e as fixture
sys.path.insert(0,str(HERE))
from external_order import submit_order
from r2r import InteractionClient, TaskClient
from r2r.interaction_gateway import Gateway, HTTPServer
RESULTS = Path(os.environ.get("R2R_TEST_OUTPUT", str(REPO / "build/test-results/schema-driven-arbitration")))
RESULTS.mkdir(parents=True, exist_ok=True)


class ExternalOrderE2E(fixture.ArbitrationE2E):
    def setUp(self):
        self.example_temp = tempfile.TemporaryDirectory(prefix="r2r-drinks-example-")
        self.addCleanup(self.example_temp.cleanup)
        original = fixture.EXAMPLE
        example_root = Path(self.example_temp.name)
        example = example_root / "examples/reception_arbitration"
        shutil.copytree(original, example)
        (example_root / "primitives").symlink_to(REPO / "primitives", target_is_directory=True)
        for filename, module in (("drink_order.py", "R2R_Acme_DrinkOrder.py"),
                                 ("reception_arbiter.py", "R2R_Acme_ReceptionArbiter.py")):
            (example / "primitives" / module).write_bytes((HERE / "primitives" / module).read_bytes())
        fixture.EXAMPLE = example
        try:
            super().setUp()
        finally:
            fixture.EXAMPLE = original

    def test_external_order_and_dialogue_share_service(self):
        self._exercise_task()

    def test_existing_service_owns_arbiter_model_params(self):
        self._exercise_task(shared_arbiter=True)

    def test_explicit_mapping_remains_compatible(self):
        self._exercise_task(explicit=True)

    def test_composed_service_shares_external_and_arbitrated_pipeline(self):
        self._exercise_task(composed=True)

    def _exercise_task(self, shared_arbiter=False, explicit=False, composed=False):
        import yaml

        prefix = "composed-" if composed else "explicit-" if explicit else "shared-" if shared_arbiter else ""

        def responder(event, context):
            if event["source"] == "dialogue":
                return {"decision": {"kind": "intent", "intent": "order_drink",
                                     "slots": {"beverage": "coffee", "quantity": 2}}}
            return {"decision": {"kind": "wait", "reason": "no_change"}}

        calls, _, _ = self.model_server(responder=responder)
        plan = yaml.safe_load((HERE / ("tasks.composed.yaml" if composed else "tasks.explicit.yaml" if explicit else "tasks.yaml")).read_text())["tasks"][0]
        binding = plan["arbitrators"]["reception"]
        self.assertEqual(binding["primitive"], "R2R.Acme.ReceptionArbiter@0.1.0")
        model_path = self.root / "profiles.json"
        binding["params"]["model"] = json.loads(model_path.read_text())["profiles"]["test"]
        binding["timeout_ms"] = 3000
        model_path.unlink()  # The primitive must use task params, not a deployment profile.
        arbiter_ref = binding["primitive"]
        if shared_arbiter:
            plan["services"]["brain"] = {"primitive": arbiter_ref, "params": binding["params"]}
            plan["arbitrators"]["reception"] = {"service": "brain", "timeout_ms": 3000}
        tasks = TaskClient(socket_path=str(self.root / "daemon.sock"))
        tasks.register(plan)
        grant = json.loads((HERE / "interaction.json").read_text())["permissions"]["drink_app"]
        gateway = Gateway(
            {"frontdesk": {"task_id": plan["id"]}}, {"drink_app": "example-app-token-00000000000000"},
            socket_path=str(self.root / "daemon.sock"), state_path=str(self.root / "example.db"),
            permissions={"drink_app": grant},
        )
        server = HTTPServer(("127.0.0.1", 0), gateway)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        client = InteractionClient(f"http://127.0.0.1:{server.server_port}/v1/agents/frontdesk",
                                   token="example-app-token-00000000000000")
        try:
            self.assertEqual(set(client.ports()["inputs"]), {"dialogue", "drink_orders"})
            first = submit_order(client, "coffee", message_id="example-order-001")
            receipt = first["receipt"]
            self.assertEqual(receipt["beverage"], "coffee")
            self.assertEqual(receipt["quantity"], 1)
            self.assertEqual(receipt["state"], "MOCK_ACCEPTED")
            sid = next(iter(gateway.threads.values()))["session_id"]
            duplicate = client.write("drink_orders", {"data": "coffee"},
                                     type="std_msgs/msg/String", message_id="example-order-001")
            self.assertTrue(duplicate["duplicate"])
            self.assertEqual(len(client.read("order_receipts")["messages"]), 1)
            self.assertEqual(len(calls), 0, "button orders must not invoke the language model")
            client.write("dialogue", {"text": "两杯咖啡"},
                         type="r2r_msgs/msg/Prompt", message_id="example-dialogue-001")

            def find_receipt(node):
                if isinstance(node, dict):
                    value = node.get("receipt")
                    if isinstance(value, dict) and value.get("quantity") == 2:
                        return value
                    for child in node.values():
                        result = find_receipt(child)
                        if result:
                            return result
                elif isinstance(node, list):
                    for child in node:
                        result = find_receipt(child)
                        if result:
                            return result
                return None

            dialogue_receipt = fixture.wait(lambda: find_receipt(self.report(sid)))
            self.assertEqual(receipt["load_id"], dialogue_receipt["load_id"])
            self.assertEqual(len(client.read("order_receipts")["messages"]), 1,
                             "ordinary step calls must not duplicate on_event publications")
            self.assertTrue(calls)
            self.assertEqual(calls[0]["context"]["arbiter"], "reception")
            contract = calls[0]["context"]["contract"]["intents"]["order_drink"]["slots_schema"]
            self.assertEqual(contract["required"], ["beverage"])
            self.assertEqual(contract["properties"]["quantity"]["default"], 1)
            self.assertEqual(contract["properties"]["quantity"]["maximum"], 3)
            self.assertFalse(any(c["event"]["source"] in {"drink_orders", "order_receipts"} for c in calls))
            self.assertEqual(self.report(sid)["summary"]["status"], "RUNNING")
            evidence = {"event_order": first, "dialogue_order": {"receipt": dialogue_receipt},
                        "input_deduplicated": bool(duplicate["duplicate"]),
                        "model_called_for_event_orders": False,
                        "shared_service_instance": True, "event_output_count": 1,
                        "arbiter_primitive": arbiter_ref, "model_from_task_params": True,
                        "arbiter_binding": "service" if shared_arbiter else "primitive",
                        "profile_file_present": model_path.exists()}
            client.write("drink_orders", {"data": "tea"},
                         type="std_msgs/msg/String", message_id="example-invalid-001")
            failure = self.expect(sid, "COMPOSITION_EVENT_FAILED")
            self.assertIn("outside enum" if composed else "failed", failure["result"]["detail"])
            if not composed:
                self.assertIn("outside enum", (self.root / "daemon.log").read_text())
            self.assertEqual(self.report(sid)["summary"]["status"], "RUNNING")
            recovered = submit_order(client, "water", message_id="example-recovery-001")
            self.assertEqual(recovered["receipt"]["load_id"], receipt["load_id"])
            self.assertEqual(recovered["receipt"]["quantity"], 1)
            evidence["invalid_request_isolated"] = True
            evidence["recovered_with_same_service_instance"] = True
            evidence["schema_inferred"] = not explicit
            (RESULTS / (prefix + "external-e2e-evidence.json")).write_text(json.dumps(evidence, ensure_ascii=False, indent=2) + "\n")
        finally:
            if "sid" in locals():
                (RESULTS / (prefix + "external-session-report.json")).write_text(json.dumps(self.report(sid), ensure_ascii=False, indent=2) + "\n")
            if (self.root / "daemon.log").exists():
                shutil.copy2(self.root / "daemon.log", RESULTS / (prefix + "external-daemon.log"))
            server.shutdown()
            server.server_close()
            gateway.close()
            thread.join(3)


def load_tests(loader, standard_tests, pattern):
    return unittest.TestSuite([
        ExternalOrderE2E("test_external_order_and_dialogue_share_service"),
        ExternalOrderE2E("test_existing_service_owns_arbiter_model_params"),
        ExternalOrderE2E("test_explicit_mapping_remains_compatible"),
        ExternalOrderE2E("test_composed_service_shares_external_and_arbitrated_pipeline"),
    ])


if __name__ == "__main__":
    raise SystemExit(not unittest.TextTestRunner(verbosity=2).run(load_tests(None, None, None)).wasSuccessful())
