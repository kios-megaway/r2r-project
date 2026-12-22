"""Simulation only: Audio access. Mark: Validation of full audio clips and generation of clip numbers."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.AudioInput', version='0.1.0', author='R2R', spec={'summary': '音频接入 Mock：校验完整音频片段并生成片段编号',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object',
 'properties': {'audio': {'type': 'object'},
                'delay_ms': {'type': 'integer', 'default': 0},
                'fail': {'type': 'boolean', 'default': False}},
 'required': ['audio'],
 'additionalProperties': False},
 'result_channels': [{'name': 'audio', 'type': 'object'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.AudioInput', load_id=self.load_id), ensure_ascii=False) + '\n')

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
        audio = dict(request['audio'])
        if not isinstance(audio.get('mock_transcript'), str):
            return context.result({}, success=False, message='mock audio requires a transcript string')
        audio.setdefault('segment_id', uuid.uuid4().hex)
        return {'audio': audio}
