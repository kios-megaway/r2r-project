"""Simulation only: robot executes Mock: Validation of equipment, collaborates to cancel and return the stop certificate . No physical device/model is used."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.Controller', version='0.1.0', author='R2R', spec={'summary': '机器人执行 Mock：校验设备授权，协作取消并返回停止凭证',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''},
          {'name': 'device_kind', 'type': 'string', 'default': 'arm'}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object',
 'properties': {'command': {'type': 'object'},
                'duration_ms': {'type': 'integer', 'default': 100},
                'delay_ms': {'type': 'integer', 'default': 0},
                'fail': {'type': 'boolean', 'default': False}},
 'required': ['command'],
 'additionalProperties': False},
 'result_channels': [{'name': 'ready', 'type': 'bool'},
                     {'name': 'value', 'type': 'object'},
                     {'name': 'stop_receipt', 'type': 'object'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.Controller', load_id=self.load_id), ensure_ascii=False) + '\n')

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        def stopped_error(message):
            data = context.stopped(evidence={'controller_state': 'STOPPED', 'mock': True}) if context.device_grants else {}
            return context.result(data, success=False, message=message)
        self.calls += 1
        self.record({'phase': 'request', 'request': request, 'request_id': context.request_id, 'invocation': context.invocation})
        deadline = time.monotonic() + request.get('delay_ms', 0) / 1000
        while time.monotonic() < deadline:
            if context.cancelled():
                return stopped_error('mock request cancelled')
            time.sleep(.005)
        if context.cancelled():
            return stopped_error('mock request cancelled')
        if request.get('fail'):
            return stopped_error('mock dependency failed')
        command = request['command']
        if not command.get('validated') or not context.device_grants:
            return stopped_error('validated command and device grants required')
        kind = self.params.get('device_kind', 'arm')
        is_navigation = command['action'] in ('navigate_to_entrance', 'return_frontdesk', 'tour_exhibition')
        if is_navigation != (kind == 'base'):
            return stopped_error('command does not match controller device kind')
        deadline = time.monotonic() + request.get('duration_ms', 100) / 1000
        while time.monotonic() < deadline and not context.cancelled():
            time.sleep(.005)
        self.record({'phase': 'controller_stopped', 'command': command, 'request_id': context.request_id, 'invocation': context.invocation})
        data = {'ready': not context.cancelled(), 'value': {'command': command}}
        data.update(context.stopped(evidence={'controller_state': 'STOPPED', 'mock': True}))
        return context.result(data, success=not context.cancelled(), message='mock controller stopped')
