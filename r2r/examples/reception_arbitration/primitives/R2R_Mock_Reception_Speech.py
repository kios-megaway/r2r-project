"""Simulation only: voice broadcast Mock: Play text or segment statements in support of the cancellation and versionation of the check point . No physical device/model is used."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.Speech', version='0.1.0', author='R2R', spec={'summary': '语音播报 Mock：播放文本或分段讲解，支持取消与版本化检查点',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object',
 'properties': {'text': {'type': 'string', 'default': ''},
                'sections': {'type': 'array', 'items': {'type': 'string'}, 'default': []},
                'resume_from': {'type': 'any', 'default': {}},
                'revision': {'type': 'string', 'default': 'text.v1'},
                'section_ms': {'type': 'integer', 'default': 10},
                'delay_ms': {'type': 'integer', 'default': 0},
                'fail': {'type': 'boolean', 'default': False}},
 'required': [],
 'additionalProperties': False},
 'result_channels': [{'name': 'spoken', 'type': 'bool'}, {'name': 'sections', 'type': 'int'}],
 'resumption': {'checkpoint_version': '1', 'restartable': True}})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.Speech', load_id=self.load_id), ensure_ascii=False) + '\n')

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
        script = request.get('sections') or [request['text']]
        saved = request.get('resume_from') or {}
        revision = request.get('revision', 'text.v1')
        if saved and (saved.get('schema_version') != 'reception.speech.v1' or saved.get('revision') != revision):
            return context.result({}, success=False, message='speech checkpoint revision mismatch')
        start = saved.get('next_section', 0)
        if type(start) is not int or not 0 <= start <= len(script):
            return context.result({}, success=False, message='invalid speech checkpoint')
        for section in range(start, len(script)):
            deadline = time.monotonic() + request.get('section_ms', 10) / 1000
            while time.monotonic() < deadline:
                if context.cancelled():
                    self.record({'phase': 'paused', 'next_section': section})
                    return context.result({}, success=False, message='speech paused', checkpoint={
                        'schema_version': 'reception.speech.v1', 'revision': revision, 'next_section': section})
                time.sleep(.005)
            self.record({'phase': 'section', 'section': section, 'text': script[section], 'revision': revision})
        return {'spoken': True, 'sections': len(script)}
