"""Deterministic VLA mock: validate a synchronized sample, return a joint command."""
import hashlib
import math
import os
from pathlib import Path
import time
import uuid
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.VLA', version='0.1.0', author='R2R', spec={
    "summary": "接收三路图像与关节通道的 VLA mock；两个模式使用同一份实现",
    "args": [
        {"name": "data_dir", "type": "string", "required": True},
        {"name": "weights", "type": "string", "default": "mock-grasp-v1"},
        {"name": "max_age_ms", "type": "int", "default": 5000},
        {"name": "max_skew_ms", "type": "int", "default": 100},
    ],
    "request_schema": {
        "type": "object",
        "additionalProperties": False,
        "required": [
            "front_image",
            "left_wrist_image",
            "right_wrist_image",
            "joints",
            "sample_id",
            "clock_domain",
            "instruction",
        ],
        "properties": {
            "front_image": {
                "type": "object",
                "additionalProperties": False,
                "required": ["sample_id", "captured_ns", "path", "sha256"],
                "properties": {
                    "sample_id": {"type": "string", "minLength": 1},
                    "captured_ns": {"type": "integer", "minimum": 0},
                    "path": {"type": "string", "minLength": 1},
                    "sha256": {"type": "string", "minLength": 64, "maxLength": 64},
                },
            },
            "left_wrist_image": {
                "type": "object",
                "additionalProperties": False,
                "required": ["sample_id", "captured_ns", "path", "sha256"],
                "properties": {
                    "sample_id": {"type": "string", "minLength": 1},
                    "captured_ns": {"type": "integer", "minimum": 0},
                    "path": {"type": "string", "minLength": 1},
                    "sha256": {"type": "string", "minLength": 64, "maxLength": 64},
                },
            },
            "right_wrist_image": {
                "type": "object",
                "additionalProperties": False,
                "required": ["sample_id", "captured_ns", "path", "sha256"],
                "properties": {
                    "sample_id": {"type": "string", "minLength": 1},
                    "captured_ns": {"type": "integer", "minimum": 0},
                    "path": {"type": "string", "minLength": 1},
                    "sha256": {"type": "string", "minLength": 64, "maxLength": 64},
                },
            },
            "joints": {
                "type": "object",
                "additionalProperties": False,
                "required": ["sample_id", "captured_ns", "positions"],
                "properties": {
                    "sample_id": {"type": "string", "minLength": 1},
                    "captured_ns": {"type": "integer", "minimum": 0},
                    "positions": {
                        "type": "array",
                        "items": {"type": "number"},
                        "minItems": 6,
                        "maxItems": 6,
                    },
                },
            },
            "sample_id": {"type": "string", "minLength": 1},
            "clock_domain": {"type": "string", "enum": ["local.monotonic"]},
            "instruction": {"type": "string", "minLength": 1},
            "sampler": {"type": "object"},
        },
    },
    "inputs": [],
    "outputs": [],
    "waits": [],
    "emits": [],
    "result_channels": [
        {"name": "command", "type": "object"},
        {"name": "runtime", "type": "object"},
        {"name": "request_id", "type": "string"},
    ],
})
class UserPrimitive(R2RPrimitiveBase):
    def setup(self):
        self.model = None
        self.root = Path(self.params['data_dir']).resolve()
        # Acquire weights through ResourceManager in a production implementation.
        self.model = dict(weights=self.params.get('weights', 'mock-grasp-v1'),
                          load_id=uuid.uuid4().hex)
        self.calls = 0

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        if context.cancelled():
            return context.result(success=False, message='Inference cancelled')
        try:
            if (request['clock_domain'] != 'local.monotonic'
                    or not isinstance(request.get('instruction'), str)
                    or not request['instruction'].strip()):
                raise ValueError('invalid observation/instruction')
            sample_id = request['sample_id']
            if not isinstance(sample_id, str) or not sample_id:
                raise ValueError('missing sample identity')
            frames = {'front': request['front_image'],
                      'left_wrist': request['left_wrist_image'],
                      'right_wrist': request['right_wrist_image']}
            joints = request['joints']
            samples = [*frames.values(), joints]
            now = time.monotonic_ns()
            stamps = []
            for sample in samples:
                stamp = sample['captured_ns']
                if (sample['sample_id'] != sample_id or type(stamp) is not int
                        or not 0 <= now - stamp <= self.params.get('max_age_ms', 5000) * 1000000):
                    raise ValueError('mixed, stale or future sample')
                stamps.append(stamp)
            if max(stamps) - min(stamps) > self.params.get('max_skew_ms', 100) * 1000000:
                raise ValueError('sample timestamp skew exceeded')
            for frame in frames.values():
                path = Path(frame['path']).resolve()
                if (not path.is_relative_to(self.root) or path.stat().st_size > 1024
                        or hashlib.sha256(path.read_bytes()).hexdigest() != frame['sha256']):
                    raise ValueError('invalid mock frame reference')
            positions = joints['positions']
            if (len(positions) != 6 or any(type(v) not in (int, float) or not math.isfinite(v)
                                           for v in positions)):
                raise ValueError('six finite joint positions required')
        except (KeyError, TypeError, ValueError, OSError):
            return context.result({'code': 'INVALID_OBSERVATION'}, success=False,
                                  message='Observation identity, freshness, alignment or reference invalid')
        self.calls += 1
        # Mock inference uses all three frames and the current joint state.
        # A real model consumes the decoded images and joint positions here.
        offset = sum(int(frame['sha256'][:2], 16) for frame in frames.values()) / 100000.0
        return dict(command=dict(sample_id=sample_id, observed_ns=min(stamps),
                                 targets=[round(v + offset, 6) for v in positions]),
                    runtime=dict(self.model, call_index=self.calls, pid=os.getpid()),
                    request_id=context.request_id)

    def teardown(self):
        self.model = None
