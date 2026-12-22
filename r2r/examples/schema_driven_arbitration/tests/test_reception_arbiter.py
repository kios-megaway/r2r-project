"""Verify the example's SDK delegation without network access."""
import unittest
from unittest.mock import patch

from r2r.spec_validation import require_valid_spec
from R2R_Acme_ReceptionArbiter import UserPrimitive


class ReceptionArbiterTests(unittest.TestCase):
    def test_declares_model_argument_and_inferred_capabilities(self):
        spec = UserPrimitive.__r2r_spec__
        require_valid_spec(spec)
        self.assertEqual(spec["args"][0]["name"], "model")
        self.assertTrue(spec["args"][0]["required"])
        self.assertTrue(spec["supports_arbitration"])
        self.assertEqual(spec["arbitration_protocol"], "r2r.arbitration.v2")
        self.assertTrue(spec["arbitration"]["model_config"])

    def test_model_params_context_decision_and_text_stream(self):
        primitive = UserPrimitive()
        config = {"endpoint": "http://127.0.0.1:1/v1/chat/completions", "model": "local-mock"}
        primitive.params = {"model": config}
        event = {"source": "dialogue", "data": {"text": "两杯咖啡"}}
        context = {"base": {"session_id": "session-test", "decision_id": "decision-test"}}
        decision = {"decision": {"kind": "wait", "reason": "test"}}

        def respond(current_event, current_context, *, on_text, cancelled):
            self.assertIs(current_event, event)
            self.assertIs(current_context, context)
            self.assertTrue(callable(cancelled))
            on_text("好的，")
            on_text("两杯咖啡。")
            return decision

        with patch("r2r.model_arbitration.ModelArbitrator") as adapter, patch.object(primitive, "publish") as publish:
            adapter.return_value.arbitrate.side_effect = respond
            primitive.setup()
            self.assertIs(primitive.arbitrate(event, context), decision)
            adapter.assert_called_once_with(config)
            self.assertEqual(publish.call_count, 2)
            self.assertEqual([call.args[1]["text"] for call in publish.call_args_list], ["好的，", "两杯咖啡。"])
            self.assertEqual([call.args[1]["sequence"] for call in publish.call_args_list], [1, 2])
            for call in publish.call_args_list:
                self.assertEqual(call.args[0], "arbitration_stream/session-test")
                self.assertEqual(call.args[1]["decision_id"], "decision-test")

    def test_reuses_initialized_model(self):
        primitive = UserPrimitive()
        primitive.params = {"model": {"endpoint": "http://127.0.0.1:1/chat", "model": "mock"}}
        with patch("r2r.model_arbitration.ModelArbitrator") as adapter:
            primitive.setup()
            primitive._model_adapter()
            primitive._model_adapter()
            adapter.assert_called_once()


if __name__ == "__main__":
    unittest.main(verbosity=2)
