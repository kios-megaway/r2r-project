"""Allowlisted VLA plan mock; it proposes commands but never controls hardware."""
import json
from pathlib import Path
import uuid
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.ReceptionVLA', version='0.1.0', author='R2R', spec={
    "summary": "模拟 VLA 规划，输出受允许动作集合约束的机器人命令",
    "args": [
        {"name": "weights", "type": "string", "default": "mock-reception-v1"},
        {"name": "report_path", "type": "string", "default": ""},
    ],
    "request_schema": {
        "type": "object",
        "additionalProperties": False,
        "required": [],
        "properties": {
            "action": {"type": "string"},
            "allow": {"type": "boolean"},
            "visitor_id": {"type": "string"},
        },
    },
    "inputs": [],
    "outputs": [],
    "waits": [],
    "emits": [],
    "result_channels": [
        {"name": "status", "type": "string"},
        {"name": "command", "type": "object"},
        {"name": "runtime", "type": "object"},
        {"name": "request_id", "type": "string"},
    ],
})
class UserPrimitive(R2RPrimitiveBase):
    ALLOWED = {'press_door_button', 'prepare_coffee', 'fetch_beverage'}

    def setup(self):
        self.model = {'weights': self.params.get('weights', 'mock-reception-v1'),
                      'load_id': uuid.uuid4().hex}
        self.calls = 0

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        if context.cancelled():
            return context.result(success=False, message='VLA request cancelled')
        self.calls += 1
        action = request.get('action')
        allowed = isinstance(action, str) and action in self.ALLOWED and request.get('allow', True) is True
        result = {
            'status': 'planned' if allowed else 'rejected',
            'command': {'action': action, 'visitor_id': request.get('visitor_id')}
                       if allowed else {},
            'runtime': dict(self.model, call_index=self.calls),
            'request_id': context.request_id,
        }
        self._record(result)
        return result

    def _record(self, record):
        path = self.params.get('report_path', '')
        if path:
            target = Path(path)
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open('a') as stream:
                stream.write(json.dumps(record) + '\n')

    def teardown(self):
        self.model = None
