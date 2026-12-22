"""Exercise the actual primitive loop and R2R OperationEndpoint over a test bus."""
import copy
import sys
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

EXAMPLE = Path(__file__).resolve().parents[1]
R2R_ROOT = EXAMPLE.parents[1]
sys.path.insert(0, str(R2R_ROOT / "r2r_core/python_runtime"))
sys.path.insert(0, str(EXAMPLE / "primitives/python"))
from R2R_Perception_Inference import UserPrimitive


class OperationServiceTests(unittest.TestCase):
    def setUp(self):
        self.cancelled = threading.Event()
        self.condition = threading.Condition()
        self.events, self.errors, self.subscriptions = [], [], {}
        self.primitive = UserPrimitive()
        self.primitive._session_id, self.primitive._step_id = "test_session", "inference"
        self.primitive.params = {"channel": "test", "simulation_delay_ms": 0, "algorithms": [{
            "id": "vibration", "description": "vibration test", "version": "1",
            "input_format": "r2r.features.v1", "output_format": "r2r.anomaly.v1",
            "weights_asset": "assets/vibration_mock_weights.json"}]}
        self.primitive.logger = SimpleNamespace(info=lambda *args, **kwargs: None)
        self.primitive.publish = self.publish
        self.primitive.subscribe = lambda topic, callback: self.subscriptions.update({topic: callback})
        self.primitive.unsubscribe = lambda topic: self.subscriptions.pop(topic, None)
        self.patch = patch("r2r.is_cancelled", self.cancelled.is_set)
        self.patch.start()
        self.thread = None

    def publish(self, topic, event):
        with self.condition:
            self.events.append(copy.deepcopy(event))
            self.condition.notify_all()
        return True

    def wait_event(self, status, operation_id=None, after=0):
        deadline = time.monotonic() + 3
        with self.condition:
            while True:
                for event in self.events[after:]:
                    if event["status"] == status and (operation_id is None or event.get("operation_id") == operation_id):
                        return event
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    self.fail("event missing: %s, events=%s, errors=%s" % (status, self.events, self.errors))
                self.condition.wait(remaining)

    def start(self):
        def run():
            try:
                self.primitive.execute()
            except Exception as exc:
                self.errors.append(exc)
        self.thread = threading.Thread(target=run, daemon=True)
        self.thread.start()

    def send(self, ready, operation_id, payload):
        request = {"schema_version": "r2r.operation.v1", "session_id": "test_session",
                   "service_id": "inference", "instance_id": ready["instance_id"],
                   "request_id": "req_" + operation_id, "operation_id": operation_id, "payload": payload}
        self.subscriptions["operations/test_session/test/command/inference"](request)
        return request

    def tearDown(self):
        self.cancelled.set()
        if self.thread:
            self.thread.join(3)
            self.assertFalse(self.thread.is_alive(), "resident primitive did not stop")
        self.patch.stop()

    def test_repeated_calls_reuse_models_and_duplicate_operation_does_not_infer_twice(self):
        self.start()
        ready = self.wait_event("READY")
        payload = {"observation": {"schema_version": "r2r.features.v1", "features": {"vibration_rms": 4.2}}}
        first_request = self.send(ready, "infer1", payload)
        result = self.wait_event("OPERATION_COMPLETED", "infer1")
        self.assertTrue(result["data"]["ok"])
        self.assertTrue(result["data"]["results"][0]["anomaly"])
        count = len(self.events)
        self.subscriptions["operations/test_session/test/command/inference"](first_request)
        replay = self.wait_event("OPERATION_COMPLETED", "infer1", after=count)
        self.assertEqual(result, replay)
        self.send(ready, "describe", {"action": "list_algorithms"})
        described = self.wait_event("OPERATION_COMPLETED", "describe")["data"]
        self.assertEqual(described["algorithms"][0]["inference_count"], 1)
        self.assertEqual(result["data"]["runtime"]["load_id"], described["runtime"]["load_id"])
        self.assertFalse(self.errors)

    def test_invalid_input_is_correlated_and_service_accepts_next_request(self):
        self.start()
        ready = self.wait_event("READY")
        self.send(ready, "bad", {"algorithm_ids": ["unknown"]})
        rejected = self.wait_event("OPERATION_COMPLETED", "bad")
        self.assertFalse(rejected["data"]["ok"])
        self.assertEqual(rejected["data"]["error"]["code"], "INVALID_INPUT")
        self.send(ready, "good", {"action": "list_algorithms"})
        self.assertTrue(self.wait_event("OPERATION_COMPLETED", "good")["data"]["ok"])
        self.assertFalse(self.errors)

    def test_initialization_failure_never_reports_ready(self):
        self.primitive.params["algorithms"][0]["weights_asset"] = "assets/missing.json"
        self.start()
        self.wait_event("FAULT")
        self.thread.join(1)
        self.assertFalse(any(e["status"] == "READY" for e in self.events))
        self.assertTrue(self.errors)
        self.assertFalse(self.subscriptions)

    def test_cancellation_during_simulation_returns_cancelled_and_cleans_subscription(self):
        self.primitive.params["simulation_delay_ms"] = 1000
        self.start()
        ready = self.wait_event("READY")
        self.send(ready, "slow", {"observation": {
            "schema_version": "r2r.features.v1", "features": {"vibration_rms": 4.2}}})
        self.wait_event("OPERATION_STARTED", "slow")
        self.cancelled.set()
        self.wait_event("OPERATION_CANCELLED", "slow")
        self.thread.join(1)
        self.assertFalse(self.subscriptions)
        self.assertFalse(self.errors)


if __name__ == "__main__":
    unittest.main()
