"""Simulation only: Robotic Command Validation Mock: Limit the executionability of the command and retain . No physical device/model is used. for this action"""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.Command', version='0.1.0', author='R2R', spec={'summary': '机器人指令校验 Mock：限制可执行指令并保留本次动作参数',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object',
 'properties': {'command': {'type': 'any'},
                'delay_ms': {'type': 'integer', 'default': 0},
                'fail': {'type': 'boolean', 'default': False}},
 'required': ['command'],
 'additionalProperties': False},
 'result_channels': [{'name': 'command', 'type': 'object'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.Command', load_id=self.load_id), ensure_ascii=False) + '\n')

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        self.calls += 1
        self.record({'phase': 'request', 'request': request, 'request_id': context.request_id, 'invocation': context.invocation})
        deadline = time.monotonic() + request.get('delay_ms', 0) / 1000
        while time.monotonic() < deadline:
            if context.cancelled():
                return context.result({}, success=False, message='mock request cancelled')
            time.sleep(.005)
        if context.cancelled():
            return context.result({}, success=False, message='mock request cancelled')
        if request.get('fail'):
            return context.result({}, success=False, message='mock dependency failed')
        raw = request['command']
        command = {'action': raw} if isinstance(raw, str) else dict(raw)
        allowed = ('navigate_to_entrance', 'return_frontdesk', 'tour_exhibition',
                   'press_door_button', 'prepare_coffee', 'fetch_beverage')
        if command.get('action') not in allowed:
            return context.result({}, success=False, message='unsupported robot command')
        return {'command': dict(command, validated=True)}
