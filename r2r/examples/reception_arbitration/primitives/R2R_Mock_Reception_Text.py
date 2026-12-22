"""Simulation only: text fixation Mock: Remove the end blank and output the judgement text . No physical device/model is used."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.Text', version='0.1.0', author='R2R', spec={'summary': '文本规整 Mock：移除首尾空白并输出判断文本',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'request_schema': {'type': 'object', 'properties': {'text': {'type': 'string', 'default': ''}}, 'additionalProperties': False},
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'result_channels': [{'name': 'text', 'type': 'string'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.Text', load_id=self.load_id), ensure_ascii=False) + '\n')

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
        return {'text': request['text'].strip()}
