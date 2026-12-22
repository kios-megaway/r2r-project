"""Simulation only: Reads Mock: returns the joint snapshot . No physical device/model is used. by its current round sample number"""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.JointRead', version='0.1.0', author='R2R', spec={'summary': '关节读取 Mock：按本轮采样编号返回关节快照',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object',
 'properties': {'sample_id': {'type': 'string', 'default': ''},
                'delay_ms': {'type': 'integer', 'default': 0},
                'fail': {'type': 'boolean', 'default': False}},
 'required': [],
 'additionalProperties': False},
 'result_channels': [{'name': 'joints', 'type': 'object'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.JointRead', load_id=self.load_id), ensure_ascii=False) + '\n')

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
        self.record({'phase': 'sample_ready', 'sample_id': sample_id, 'finished_ns': time.monotonic_ns()})
        return {'joints': {'positions': [0.0] * 7, 'sample_id': sample_id,
                           'captured_ns': time.monotonic_ns(), 'mock': True}}
