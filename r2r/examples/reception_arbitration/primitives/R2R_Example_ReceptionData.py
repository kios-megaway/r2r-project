"""Mock audio/ASR/camera adapters; payload references stand in for binary I/O."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Example.ReceptionData', version='0.1.0', author='R2R', spec={
    'summary': '接待音频、转录、相机与文本处理 Mock',
    'args': [{'name': 'report_path', 'type': 'string', 'default': ''},
             {'name': 'operation', 'type': 'string', 'default': 'filter'},
             {'name': 'text', 'type': 'string', 'default': ''}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': [],
    'result_channels': [{'name': name, 'type': typ, 'required': False}
                        for name, typ in [('audio','object'), ('text','string'), ('image','object')]]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, load_id=self.load_id), ensure_ascii=False)+'\n')

    def serve(self, request, context):
        operation = request['operation']
        self.record({'phase': 'request', 'operation': operation, 'request_id': context.request_id,
                     'request': request})
        deadline = time.monotonic() + request.get('delay_ms', 0)/1000
        while time.monotonic() < deadline:
            if context.cancelled():
                return context.result({}, success=False, message='data request cancelled')
            time.sleep(.005)
        if request.get('fail'):
            return context.result({}, success=False, message='mock dependency failed')
        if operation in ('filter', 'observe'):
            return {'text': request['text'].strip()}
        if operation in ('read_audio', 'preprocess'):
            return {'audio': request['audio']}
        if operation == 'recognize':
            return {'text': request['audio']['mock_transcript']}
        if operation == 'snapshot':
            return {'image': request['image']}
        return context.result({}, success=False, message='unsupported data operation')
