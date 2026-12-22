"""Simulation only: Third-Range Camera Mock: Output front and double wrist images and sample numbers . No physical device/model is used."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.Camera', version='0.1.0', author='R2R', spec={'summary': '三路相机 Mock：输出同轮前方与双腕图像及采样编号',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object',
 'properties': {'image': {'type': 'object', 'default': {}},
                'sample_id': {'type': 'string', 'default': ''},
                'delay_ms': {'type': 'integer', 'default': 0},
                'fail': {'type': 'boolean', 'default': False}},
 'required': [],
 'additionalProperties': False},
 'result_channels': [{'name': 'front_image', 'type': 'object'},
                     {'name': 'left_wrist_image', 'type': 'object'},
                     {'name': 'right_wrist_image', 'type': 'object'},
                     {'name': 'image', 'type': 'object'},
                     {'name': 'sample_id', 'type': 'string'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.Camera', load_id=self.load_id), ensure_ascii=False) + '\n')

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        self.calls += 1
        self.record({'phase': 'request', 'request': request, 'request_id': context.request_id, 'invocation': context.invocation, 'started_ns': time.monotonic_ns()})
        deadline = time.monotonic() + request.get('delay_ms', 0) / 1000
        while time.monotonic() < deadline:
            if context.cancelled():
                return context.result({}, success=False, message='mock request cancelled')
            time.sleep(.005)
        if context.cancelled():
            return context.result({}, success=False, message='mock request cancelled')
        if request.get('fail'):
            return context.result({}, success=False, message='mock dependency failed')
        sample_id = request.get('sample_id') or context.batch_id
        captured_ns = time.monotonic_ns()
        seed = request.get('image') or {}
        def frame(camera):
            return dict(seed, camera=camera, sample_id=sample_id, captured_ns=captured_ns, mock=True)
        front = frame('front')
        self.record({'phase': 'sample_ready', 'sample_id': sample_id, 'finished_ns': time.monotonic_ns()})
        return {'front_image': front, 'left_wrist_image': frame('left_wrist'),
                'right_wrist_image': frame('right_wrist'), 'image': front, 'sample_id': sample_id}
