"""Finite mock policy requests over bound streams; no model or hardware required."""

import json
import math
import struct
import time

import r2r


MAX_PACKET = 4 * 1024 * 1024
MAX_HEADER = 16 * 1024


def _finite_vector(value, count):
    return (
        isinstance(value, list)
        and len(value) == count
        and all(type(v) in (int, float) and math.isfinite(v) for v in value)
    )


def decode_observation(packet, now_ns, max_age_ns):
    """Offsets address the binary payload AFTER the length-prefixed JSON header."""
    if not isinstance(packet, bytes) or not 4 < len(packet) <= MAX_PACKET:
        raise ValueError("invalid observation packet size")
    header_size = struct.unpack("!I", packet[:4])[0]
    if not 0 < header_size <= MAX_HEADER or 4 + header_size > len(packet):
        raise ValueError("invalid observation header size")
    header = json.loads(packet[4 : 4 + header_size])
    if not isinstance(header, dict):
        raise ValueError("observation header must be an object")
    if (
        header.get("schema") != "com.example.r2r.observation.v1"
        or header.get("clock_domain") != "local.monotonic"
    ):
        raise ValueError("unsupported observation schema or clock domain")
    if not isinstance(header.get("sample_id"), str) or not header["sample_id"]:
        raise ValueError("sample_id is required")
    captured = header.get("captured_ns")
    if type(captured) is not int or not 0 <= now_ns - captured <= max_age_ns:
        raise ValueError("observation is stale or has a future timestamp")
    if not _finite_vector(header.get("state"), 6):
        raise ValueError("state must contain six finite joint positions")
    image = header.get("image")
    if not isinstance(image, dict) or image.get("encoding") != "rgb8":
        raise ValueError("image must use rgb8")
    width, height, offset, length = (image.get(k) for k in ("width", "height", "offset", "length"))
    if any(type(v) is not int for v in (width, height, offset, length)):
        raise ValueError("image dimensions and range must be integers")
    payload = packet[4 + header_size :]
    if (
        not 0 < width <= 1024
        or not 0 < height <= 1024
        or offset < 0
        or length != width * height * 3
        or offset + length > len(payload)
    ):
        raise ValueError("image range is outside the binary payload")
    return header, payload[offset : offset + length]


class MockPolicy:
    def infer(self, observation, rgb, instruction, count):
        # A real adapter normalizes RGB/state and maps model outputs to this joint order.
        return [
            [value + 0.001 * (step + 1) for value in observation["state"]] for step in range(count)
        ]


@r2r.primitive(
    name="R2R.Example.StreamPolicy",
    version="0.1.0",
    author="R2R",
    spec={
        "summary": "有界连续推理示例，验证同步观测、请求总预算和控制输出节拍",
        "args": [
            {"name": "default_max_steps", "type": "int", "default": 6},
            {"name": "joint_limit", "type": "float", "default": 3.14},
        ],
        "request_schema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["instruction"],
            "properties": {
                "instruction": {"type": "string", "minLength": 1},
                "max_steps": {"type": "integer", "minimum": 1, "maximum": 1000},
                "chunk_size": {"type": "integer", "minimum": 1, "maximum": 64, "default": 4},
                "rate_hz": {"type": "number", "minimum": 1, "maximum": 100, "default": 20},
                "observation_timeout_ms": {
                    "type": "integer",
                    "minimum": 1,
                    "maximum": 5000,
                    "default": 100,
                },
                "max_age_ms": {"type": "integer", "minimum": 1, "maximum": 1000, "default": 500},
            },
        },
        "result_channels": [
            {"name": "emitted_steps", "type": "int"},
            {"name": "chunks", "type": "int"},
            {"name": "request_id", "type": "string"},
        ],
        "inputs": [{"name": "observations", "method": "stream", "type": "r2r_msgs/msg/Bytes"}],
        "outputs": [{"name": "actions", "method": "stream", "type": "r2r_msgs/msg/Json"}],
        "waits": [],
        "emits": [],
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    _now_ns = staticmethod(time.monotonic_ns)
    _sleep = staticmethod(time.sleep)

    def setup(self):
        self.default_max_steps = self.params.get("default_max_steps", 6)
        self.joint_limit = self.params.get("joint_limit", 3.14)
        if type(self.default_max_steps) is not int or not 1 <= self.default_max_steps <= 1000:
            raise ValueError("default_max_steps must be an integer between 1 and 1000")
        if (
            type(self.joint_limit) not in (int, float)
            or not math.isfinite(self.joint_limit)
            or self.joint_limit <= 0
        ):
            raise ValueError("joint_limit must be positive and finite")
        self.model = MockPolicy()
        self.observations = self.get_input_stream("observations")
        self.actions = self.get_output_stream("actions")

    def _wait_until(self, deadline_ns, context):
        while self._now_ns() < deadline_ns:
            if context.cancelled():
                return False
            self._sleep(min((deadline_ns - self._now_ns()) / 1e9, 0.01))
        return not context.cancelled()

    def _read_observation(self, request, context):
        deadline = self._now_ns() + request["observation_timeout_ms"] * 1_000_000
        while self._now_ns() < deadline and not context.cancelled():
            # Short reads keep cancellation responsive while preserving one total timeout.
            timeout = max(1, min(10, (deadline - self._now_ns()) // 1_000_000))
            packet = self.observations.read(timeout_ms=timeout)
            if packet is not None:
                return packet
        return None

    def serve(self, request, context):
        emitted = chunks = 0

        def fail(code, message):
            return context.result(
                {"code": code, "emitted_steps": emitted, "chunks": chunks},
                success=False,
                message=message,
            )

        if self.observations is None or self.actions is None:
            return fail("MISSING_PORT", "Bind observations and actions before calling")
        budget = request.get("max_steps", self.default_max_steps)
        period_ns = round(1e9 / request["rate_hz"])
        max_age_ns = request["max_age_ms"] * 1_000_000
        next_deadline = self._now_ns()
        seen_samples = set()
        while emitted < budget:
            if context.cancelled():
                return fail("CANCELLED", "Request cancelled")
            packet = self._read_observation(request, context)
            if context.cancelled():
                return fail("CANCELLED", "Request cancelled")
            if packet is None:
                return fail("OBSERVATION_TIMEOUT", "No observation before the deadline")
            try:
                observation, rgb = decode_observation(packet, self._now_ns(), max_age_ns)
                if observation["sample_id"] in seen_samples:
                    raise ValueError("each chunk needs a new sample_id")
                seen_samples.add(observation["sample_id"])
                count = min(request["chunk_size"], budget - emitted)
                actions = self.model.infer(observation, rgb, request["instruction"], count)
                # Validate the whole chunk before submitting its first action.
                if (
                    not isinstance(actions, list)
                    or len(actions) != count
                    or any(
                        not _finite_vector(a, 6) or any(abs(v) > self.joint_limit for v in a)
                        for a in actions
                    )
                ):
                    raise ValueError(
                        "model must return count finite six-joint actions within limits"
                    )
            except (ValueError, TypeError, UnicodeError, OverflowError) as error:
                return fail("INVALID_OBSERVATION_OR_ACTION", str(error))
            chunks += 1
            for positions in actions:
                # Wait BEFORE publication; a late chunk starts a new interval without catch-up bursts.
                if not self._wait_until(next_deadline, context):
                    return fail("CANCELLED", "Request cancelled")
                now = self._now_ns()
                if not 0 <= now - observation["captured_ns"] <= max_age_ns:
                    return fail("STALE_OBSERVATION", "Observation expired during replay")
                message = {
                    "schema": "com.example.r2r.action.v1",
                    "action_group": "arm",
                    "joint_names": ["joint1", "joint2", "joint3", "joint4", "joint5", "joint6"],
                    "positions": positions,
                    "session_id": context.session_id,
                    "request_id": context.request_id,
                    "invocation_id": context.invocation_id,
                    "seq": emitted,
                    "chunk": chunks - 1,
                    "sample_id": observation["sample_id"],
                    "emitted_ns": now,
                    "clock_domain": "local.monotonic",
                }
                if not self.actions.write(json.dumps(message, allow_nan=False).encode("utf-8")):
                    return fail("WRITE_FAILED", "Action stream rejected the publication")
                emitted += 1
                next_deadline = self._now_ns() + period_ns
        return {"emitted_steps": emitted, "chunks": chunks, "request_id": context.request_id}

    def teardown(self):
        self.model = None
        self.observations = self.actions = None
