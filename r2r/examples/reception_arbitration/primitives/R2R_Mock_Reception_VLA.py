"""Simulation only: VLA reasoning Mock: Validate three-way images and joint time series, output action command . No physical device/model is used."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.VLA', version='0.1.0', author='R2R', spec={'summary': 'VLA 推理 Mock：校验三路图像与关节时序，输出动作指令',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object',
 'properties': {'front_image': {'type': 'object'},
                'left_wrist_image': {'type': 'object'},
                'right_wrist_image': {'type': 'object'},
                'joints': {'type': 'object'},
                'sample_id': {'type': 'string', 'default': ''},
                'goal': {'type': 'string', 'default': ''},
                'slots': {'type': 'object', 'default': {}},
                'delay_ms': {'type': 'integer', 'default': 0},
                'fail': {'type': 'boolean', 'default': False}},
 'required': ['front_image', 'left_wrist_image', 'right_wrist_image', 'joints'],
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
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.VLA', load_id=self.load_id), ensure_ascii=False) + '\n')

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
        frames = [request[key] for key in ('front_image', 'left_wrist_image', 'right_wrist_image')]
        samples = frames + [request['joints']]
        sample_id = request.get('sample_id') or context.batch_id
        now = time.monotonic_ns()
        if any(s.get('sample_id') != sample_id or not 0 <= now - s.get('captured_ns', 0) <= 5000000000 for s in samples):
            return context.result({}, success=False, message='mixed or stale VLA samples')
        if max(s['captured_ns'] for s in samples) - min(s['captured_ns'] for s in samples) > 1000000000:
            return context.result({}, success=False, message='VLA sample skew exceeds 1s')
        beverage = request.get('slots', {}).get('beverage')
        goal = request.get('goal') or ('prepare_coffee' if beverage == 'coffee' else 'fetch_beverage')
        if goal not in ('press_door_button', 'prepare_coffee', 'fetch_beverage'):
            return context.result({}, success=False, message='unsupported mock VLA goal')
        return {'command': {'action': goal, 'beverage': beverage, 'sample_id': sample_id,
                            'model_load_id': self.load_id, 'mock': True}}
