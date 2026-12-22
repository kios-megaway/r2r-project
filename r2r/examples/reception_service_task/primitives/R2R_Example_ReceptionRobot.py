"""Mock base/arm service with allowlisted actions and correlated stop receipts."""
import json
from pathlib import Path
import time
import uuid
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.ReceptionRobot', version='0.1.0', author='R2R', spec={
    "summary": "模拟迎宾移动与操作适配器，按调用授权返回停止确认",
    "args": [{"name": "report_path", "type": "string", "default": ""}],
    "request_schema": {
        "type": "object",
        "additionalProperties": False,
        "required": [],
        "properties": {
            "action": {"type": "string"},
            "command": {
                "type": "object",
                "additionalProperties": False,
                "required": [],
                "properties": {"action": {"type": "string"}, "visitor_id": {"type": "string"}},
            },
            "delay_ms": {"type": "integer", "minimum": 0, "maximum": 5000},
            "target": {"type": "string"},
            "visitor_id": {"type": "string"},
            "simulate_failure": {"type": "boolean"},
        },
    },
    "inputs": [],
    "outputs": [],
    "waits": [],
    "emits": [],
    "result_channels": [
        {"name": "status", "type": "string"},
        {"name": "action", "type": "string"},
        {"name": "target", "type": "string"},
        {"name": "visitor_id", "type": "string"},
        {"name": "stop_receipt", "type": "object"},
        {"name": "runtime", "type": "object"},
    ],
})
class UserPrimitive(R2RPrimitiveBase):
    ALLOWED = {'navigate', 'execute', 'tour', 'return_to_frontdesk'}

    def setup(self):
        self.controller = {'load_id': uuid.uuid4().hex, 'state': 'STOPPED'}
        self.calls = 0

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        if not context.device_grants:
            return context.result({'status': 'failed', 'reason': 'device grant required'},
                                  success=False, message='Device grant required')
        action = request.get('action', '')
        command = request.get('command', {})
        if action == 'execute':
            action = command.get('action', '') if isinstance(command, dict) else ''
        allowed = isinstance(action, str) and (action in self.ALLOWED or action in {
            'press_door_button', 'prepare_coffee', 'fetch_beverage'})
        raw_delay = request.get('delay_ms', 0)
        delay_ms = min(max(raw_delay, 0), 5000) if type(raw_delay) is int else 0
        deadline = time.monotonic() + delay_ms / 1000
        while time.monotonic() < deadline:
            if context.cancelled():
                stopped = context.stopped(
                    evidence={'controller_state': 'STOPPED', 'action': action})
                self._record(dict(status='cancelled', action=action,
                                  target=request.get('target', ''),
                                  visitor_id=request.get('visitor_id', ''), **stopped,
                                  request_id=context.request_id,
                                  grants=context.device_grants))
                return context.result(stopped, success=False,
                                      message='Action cancelled and stopped')
            time.sleep(0.005)
        self.calls += 1
        failed = not allowed or request.get('simulate_failure') is True
        self.controller['state'] = 'STOPPED'
        result = {
            'status': 'failed' if failed else 'done',
            'action': action,
            'target': request.get('target', ''),
            'visitor_id': request.get('visitor_id', command.get('visitor_id', '')
                                      if isinstance(command, dict) else ''),
            **context.stopped(evidence={'controller_state': 'STOPPED',
                                        'action': action, 'accepted': not failed}),
            'runtime': {'load_id': self.controller['load_id'], 'call_index': self.calls},
        }
        self._record(dict(result, request_id=context.request_id,
                          grants=context.device_grants))
        return result

    def _record(self, record):
        path = self.params.get('report_path', '')
        if path:
            target = Path(path)
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open('a') as stream:
                stream.write(json.dumps(record) + '\n')

    def teardown(self):
        self.controller = None
