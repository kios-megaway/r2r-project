"""Mock joint write and stop acknowledgment. No physical robot is controlled."""
import json
import math
from pathlib import Path
import time
import uuid
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.JointWrite', version='0.1.0', author='R2R', spec={
    "summary": "写入模拟关节，完成后返回本次设备授权的停止确认",
    "args": [
        {"name": "data_dir", "type": "string", "required": True},
        {"name": "max_age_ms", "type": "int", "default": 5000},
    ],
    "request_schema": {
        "type": "object",
        "additionalProperties": False,
        "required": ["sample_id", "observed_ns", "targets"],
        "properties": {
            "sample_id": {"type": "string", "minLength": 1},
            "observed_ns": {"type": "integer", "minimum": 0},
            "targets": {"type": "array", "items": {"type": "number"}, "minItems": 6, "maxItems": 6},
        },
    },
    "inputs": [],
    "outputs": [],
    "waits": [],
    "emits": [],
    "result_channels": [
        {"name": "sample_id", "type": "string"},
        {"name": "positions", "type": "array"},
        {"name": "stop_receipt", "type": "object"},
    ],
})
class UserPrimitive(R2RPrimitiveBase):
    def setup(self):
        self.root = Path(self.params['data_dir']).resolve()
        self.root.mkdir(parents=True, exist_ok=True)
        self.controller = dict(state='STOPPED', load_id=uuid.uuid4().hex)

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        # The mock is synchronous: file write completion is its stop feedback.
        # Real drivers must enforce grants/fencing and await controller feedback.
        if not context.device_grants:
            return context.result(success=False, message='devices declaration required')
        if context.cancelled():
            return context.result(context.stopped(evidence=self.controller), success=False,
                                  message='Command cancelled before execution')
        try:
            targets = request['targets']
            if (not isinstance(request['sample_id'], str) or not request['sample_id']
                    or type(request['observed_ns']) is not int
                    or not 0 <= time.monotonic_ns() - request['observed_ns'] <= self.params.get('max_age_ms', 5000) * 1000000
                    or len(targets) != 6 or any(type(v) not in (int, float) or not math.isfinite(v) for v in targets)):
                raise ValueError('invalid command')
        except (KeyError, TypeError, ValueError):
            return context.result(dict(code='INVALID_COMMAND', **context.stopped(evidence=self.controller)),
                                  success=False, message='Stale or invalid joint command')
        # Only the Task's device grant holder writes this mock controller.
        path = self.root / 'joints.json'
        temporary = self.root / (uuid.uuid4().hex + '.tmp')
        temporary.write_text(json.dumps(targets))
        temporary.replace(path)
        with (self.root / 'commands.jsonl').open('a') as out:
            out.write(json.dumps(dict(sample_id=request['sample_id'], targets=targets,
                                      activation=context.activation)) + '\n')
        return dict(sample_id=request['sample_id'], positions=targets,
                    **context.stopped(evidence=self.controller))

    def teardown(self):
        self.controller = None
