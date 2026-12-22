"""Simulation only: Voice recognition Mock: Pre-processed audio for consumption, output text . No physical device/model is used."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.ASR', version='0.1.0', author='R2R', spec={'summary': '语音识别 Mock：消费预处理音频，输出文本',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object', 'required': ['audio'], 'additionalProperties': False,
                    'properties': {
                        'audio': {'type': 'object', 'required': ['mock_transcript', 'prepared', 'sample_rate'],
                                  'properties': {'mock_transcript': {'type': 'string'},
                                                 'prepared': {'type': 'boolean'},
                                                 'sample_rate': {'type': 'integer'}}},
                        'delay_ms': {'type': 'integer', 'default': 0, 'description': 'Mock 处理延迟（毫秒）'},
                        'fail': {'type': 'boolean', 'default': False, 'description': '模拟识别失败'}}},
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
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.ASR', load_id=self.load_id), ensure_ascii=False) + '\n')

    def teardown(self):
        self.record({'phase': 'teardown', 'owner': self._step_id})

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
        audio = request['audio']
        if not audio.get('prepared') or audio.get('sample_rate') != 16000:
            return context.result({}, success=False, message='ASR requires prepared 16kHz audio')
        return {'text': audio['mock_transcript'].strip()}
