"""SDK lifecycle tests with deterministic clocks and substituted transport only."""

import importlib.util
import json
import os
import re
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, os.environ.get("R2R_TEST_PYTHON_PACKAGE", str(ROOT / "python_sdk")))
sys.path.insert(0, str(Path(__file__).parent / "primitives"))
from r2r import InvocationContext
from r2r.testing import PrimitiveTest, invoke
from r2r.invocation import supports_service
from R2R_Example_StreamPolicy import UserPrimitive, MAX_HEADER


class Clock:
    def __init__(self):
        self.ns = 1_000_000_000

    def now(self):
        return self.ns

    def sleep(self, seconds):
        self.ns += max(1, round(seconds * 1e9))


def packet(clock, sample_id="sample", change=None, payload=b"\x20\x80\xff"):
    header = {
        "schema": "com.example.r2r.observation.v1",
        "clock_domain": "local.monotonic",
        "sample_id": sample_id,
        "captured_ns": clock.now(),
        "state": [0.0] * 6,
        "image": {"encoding": "rgb8", "width": 1, "height": 1, "offset": 0, "length": 3},
    }
    if change:
        change(header)
    raw = json.dumps(header).encode()
    return struct.pack("!I", len(raw)) + raw + payload


class Input:
    def __init__(self, clock, factory=None):
        self.clock, self.factory, self.calls = clock, factory, 0

    def read(self, timeout_ms):
        self.calls += 1
        if self.factory:
            value = self.factory(self.calls)
            if value is None:
                self.clock.sleep(timeout_ms / 1000)
            return value
        return packet(self.clock, str(self.calls))


class Output:
    def __init__(self):
        self.messages = []
        self.accept = True

    def write(self, data):
        if self.accept:
            self.messages.append(json.loads(data))
        return self.accept


class PolicyTests(unittest.TestCase):
    def setUp(self):
        self.clock, self.output = Clock(), Output()
        self.input = Input(self.clock)
        self.primitive = UserPrimitive()
        self.primitive._now_ns = self.clock.now
        self.primitive._sleep = self.clock.sleep
        self.primitive.get_input_stream = lambda name: self.input
        self.primitive.get_output_stream = lambda name: self.output
        self.request = {"instruction": "mock grasp", "max_steps": 6, "chunk_size": 4}

    def call(self, request=None, **kwargs):
        with PrimitiveTest(self.primitive, **kwargs) as service:
            return service.call(self.request if request is None else request)

    def test_exact_budget_and_spacing_across_chunk_boundary(self):
        result = self.call()
        self.assertTrue(result["success"], result)
        self.assertEqual(result["data"]["emitted_steps"], 6)
        self.assertEqual(result["data"]["chunks"], 2)
        messages = self.output.messages
        self.assertEqual([m["seq"] for m in messages], list(range(6)))
        self.assertEqual([m["chunk"] for m in messages], [0, 0, 0, 0, 1, 1])
        self.assertEqual(
            [m["emitted_ns"] for m in messages], [1_000_000_000 + i * 50_000_000 for i in range(6)]
        )

    def test_single_action_and_partial_final_chunk(self):
        for budget, chunk in [(1, 4), (3, 1), (7, 3)]:
            with self.subTest(budget=budget, chunk=chunk):
                self.output.messages.clear()
                result = self.call(dict(self.request, max_steps=budget, chunk_size=chunk))
                self.assertTrue(result["success"], result)
                self.assertEqual(len(self.output.messages), budget)

    def test_reuse_keeps_model_but_resets_request_budget_sequence_and_identity(self):
        with patch.object(self.primitive, "setup", wraps=self.primitive.setup) as setup:
            with PrimitiveTest(self.primitive) as service:
                for request_id in ["call-a", "call-b"]:
                    context = InvocationContext(session_id="session", request_id=request_id)
                    result = service.call(self.request, context=context)
                    self.assertTrue(result["success"], result)
                    self.assertEqual(result["data"]["request_id"], request_id)
                self.assertEqual(setup.call_count, 1)
                self.assertIsNotNone(self.primitive.model)
            self.assertIsNone(self.primitive.model)
        for index, request_id in enumerate(["call-a", "call-b"]):
            batch = self.output.messages[index * 6 : (index + 1) * 6]
            self.assertEqual([m["seq"] for m in batch], list(range(6)))
            self.assertEqual({m["session_id"] for m in batch}, {"session"})
            self.assertEqual({m["request_id"] for m in batch}, {request_id})
            self.assertEqual({m["invocation_id"] for m in batch}, {"session/" + request_id})

    def test_schema_rejects_bad_requests_before_setup(self):
        bad = [
            {},
            dict(self.request, max_steps="6"),
            dict(self.request, max_steps=True),
            dict(self.request, max_steps=0),
            dict(self.request, max_step=6),
            dict(self.request, session_id="spoofed"),
            dict(self.request, rate_hz=0),
        ]
        with patch.object(self.primitive, "setup", wraps=self.primitive.setup) as setup:
            with PrimitiveTest(self.primitive) as service:
                for request in bad:
                    with self.subTest(request=request), self.assertRaises(ValueError):
                        service.call(request)
                setup.assert_not_called()
                self.assertTrue(service.call(self.request)["success"])

    def test_initialization_default_is_separate_from_request(self):
        result = self.call({"instruction": "mock"}, params={"default_max_steps": 2})
        self.assertTrue(result["success"], result)
        self.assertEqual(len(self.output.messages), 2)

    def test_missing_port_is_explicit_failure(self):
        self.input = None
        result = self.call()
        self.assertFalse(result["success"])
        self.assertEqual(result["data"]["code"], "MISSING_PORT")
        self.assertEqual(self.output.messages, [])

    def test_cancel_mid_chunk_stops_next_publication(self):
        result = self.call(cancelled=lambda: len(self.output.messages) >= 2)
        self.assertFalse(result["success"])
        self.assertEqual(result["data"]["code"], "CANCELLED")
        self.assertEqual(len(self.output.messages), 2)

    def test_timeout_and_cancel_during_input_wait(self):
        for cancel_after, code in [(None, "OBSERVATION_TIMEOUT"), (20_000_000, "CANCELLED")]:
            with self.subTest(code=code):
                start = self.clock.now()
                self.input = Input(self.clock, lambda _: None)
                result = self.call(
                    cancelled=lambda: cancel_after is not None
                    and self.clock.now() - start >= cancel_after
                )
                self.assertFalse(result["success"])
                self.assertEqual(result["data"]["code"], code)
                self.assertLessEqual(self.clock.now() - start, 100_000_000)
                self.assertEqual(self.output.messages, [])

    def test_reject_invalid_framing_freshness_state_and_image(self):
        changes = [
            lambda h: h.update(schema="r2r.action.v1"),
            lambda h: h.update(clock_domain="remote.monotonic"),
            lambda h: h.update(captured_ns=self.clock.now() + 1),
            lambda h: h.update(captured_ns=0),
            lambda h: h.update(state=[float("nan")] * 6),
            lambda h: h.update(state=[True] * 6),
            lambda h: h["image"].update(offset=-1),
            lambda h: h["image"].update(offset=1),
            lambda h: h["image"].update(width=2),
            lambda h: h["image"].update(length=99),
        ]
        malformed = [
            b"",
            b"\x00\x00\x10\x00{}",
            struct.pack("!I", MAX_HEADER + 1) + b"{}",
            struct.pack("!I", 1) + b"\xff",
            struct.pack("!I", 1) + b"[",
        ]
        malformed += [packet(self.clock, change=change) for change in changes]
        for data in malformed:
            with self.subTest(data=data[:30]):
                self.input = Input(self.clock, lambda _, data=data: data)
                result = self.call()
                self.assertFalse(result["success"], result)
                self.assertEqual(result["data"]["code"], "INVALID_OBSERVATION_OR_ACTION")
                self.assertEqual(self.output.messages, [])

    def test_invalid_action_chunk_never_publishes_partial_chunk(self):
        for invalid in [[float("nan")] * 6, [0.0] * 5, [4.0] * 6, [True] * 6]:
            with self.subTest(action=invalid):
                with PrimitiveTest(self.primitive) as service:
                    # Lazy setup happens on first call; substitute only model inference.
                    from R2R_Example_StreamPolicy import MockPolicy

                    with patch.object(MockPolicy, "infer", return_value=[[0.0] * 6, invalid] * 2):
                        result = service.call(self.request)
                self.assertFalse(result["success"])
                self.assertEqual(self.output.messages, [])

    def test_duplicate_sample_and_expiry_during_replay(self):
        self.input = Input(self.clock, lambda _: packet(self.clock))
        result = self.call()
        self.assertFalse(result["success"])
        self.assertEqual(len(self.output.messages), 4)
        self.output.messages.clear()
        self.input = Input(self.clock)
        result = self.call(dict(self.request, max_age_ms=60))
        self.assertFalse(result["success"])
        self.assertEqual(result["data"]["code"], "STALE_OBSERVATION")
        self.assertEqual(len(self.output.messages), 2)

    def test_write_failure_is_not_counted_as_published(self):
        self.output.accept = False
        result = self.call()
        self.assertFalse(result["success"])
        self.assertEqual(result["data"]["emitted_steps"], 0)

    def test_late_model_does_not_trigger_catch_up_burst(self):
        from R2R_Example_StreamPolicy import MockPolicy

        original = MockPolicy.infer

        def slow(model, *args):
            self.clock.sleep(0.2)
            return original(model, *args)

        with patch.object(MockPolicy, "infer", slow):
            result = self.call()
        self.assertTrue(result["success"], result)
        times = [m["emitted_ns"] for m in self.output.messages]
        self.assertTrue(all(b - a >= 50_000_000 for a, b in zip(times, times[1:])))


class RecommendedContractTests(unittest.TestCase):
    def test_recommended_service_contracts_are_explicit_and_disjoint(self):
        paths = list((ROOT / "examples/vla_task/primitives").glob("*.py"))
        paths += list((ROOT / "examples/reception_service_task/primitives").glob("*.py"))
        paths += [ROOT / "examples/shared_vlm_task/primitives/R2R_Example_SharedVLM.py"]
        for path in paths:
            with self.subTest(path=path.name):
                spec = importlib.util.spec_from_file_location(path.stem, path)
                module = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(module)
                if not supports_service(module.UserPrimitive):
                    continue
                contract = module.UserPrimitive.__r2r_spec__
                self.assertEqual(contract["request_schema"]["additionalProperties"], False)
                self.assertIn("result_channels", contract)
                self.assertFalse(
                    {a["name"] for a in contract["args"]}
                    & set(contract["request_schema"]["properties"])
                )

    def test_documented_observation_packets_match_the_decoder(self):
        from R2R_Example_StreamPolicy import decode_observation

        for name in ("README.md", "README.en.md"):
            path = Path(__file__).parent / name
            block = re.search(r"```python\n(.*?)\n```", path.read_text(), re.S).group(1)
            namespace = {}
            exec(compile(block, str(path), "exec"), namespace)
            with patch.object(namespace["time"], "monotonic_ns", return_value=1_000_000_000):
                data = namespace["make_observation"]()
            header, rgb = decode_observation(data, 1_000_000_000, 500_000_000)
            self.assertEqual(header["state"], [0.0] * 6)
            self.assertEqual(rgb, bytes([32, 128, 255]))

    def test_shared_vlm_readme_uses_the_declared_contract(self):
        path = ROOT / "examples/shared_vlm_task/README.md"
        block = re.search(r"```python\n(.*?)\n```", path.read_text(), re.S).group(1)
        sys.path.insert(0, str(path.parent / "primitives"))
        exec(compile(block, str(path), "exec"), {})

    def test_vla_direct_call_and_whole_result_service_call(self):
        import tempfile

        sys.path.insert(0, str(ROOT / "examples/vla_task/primitives"))
        from R2R_Example_Observation import UserPrimitive as Observation
        from R2R_Example_VLA import UserPrimitive as VLA

        with tempfile.TemporaryDirectory() as directory:
            sample = invoke(Observation, {"instruction": "grasp"}, params={"data_dir": directory})
            self.assertTrue(sample["success"], sample)
            with PrimitiveTest(VLA, params={"data_dir": directory}) as service:
                result = service.call(sample["data"])
                self.assertTrue(result["success"], result)
                with self.assertRaises(ValueError):
                    service.call(dict(sample["data"], typo=True))


if __name__ == "__main__":
    unittest.main()
