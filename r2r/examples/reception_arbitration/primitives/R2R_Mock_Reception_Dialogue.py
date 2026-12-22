"""Simulation only: Dialogue Generates Mock: . No physical device/model is used. on the basis of target and intent parameters to generate responses and complete information"""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Mock.Reception.Dialogue', version='0.1.0', author='R2R', spec={'summary': '对话生成 Mock：依据目标与意图参数生成回复和信息完整状态',
 'args': [{'name': 'report_path', 'type': 'string', 'default': ''}],
 'inputs': [],
 'outputs': [],
 'waits': [],
 'emits': [],
 'request_schema': {'type': 'object',
 'properties': {'goal': {'type': 'string'},
                'slots': {'type': 'object', 'default': {}},
                'turn_id': {'type': 'string', 'default': ''},
                'delay_ms': {'type': 'integer', 'default': 0},
                'fail': {'type': 'boolean', 'default': False}},
 'required': ['goal'],
 'additionalProperties': False},
 'result_channels': [{'name': 'ready', 'type': 'bool'},
                     {'name': 'value', 'type': 'object'},
                     {'name': 'text', 'type': 'string'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        self.record({'phase': 'setup', 'owner': self._step_id})

    def record(self, item):
        path = self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:
                stream.write(json.dumps(dict(item, primitive='R2R.Mock.Reception.Dialogue', load_id=self.load_id), ensure_ascii=False) + '\n')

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
        goal = request['goal']
        slots = request.get('slots', {})
        ready = True
        if goal == 'ask_purpose':
            ready = slots.get('purpose') in ('visit', 'tour', 'company')
            text = '已记录您的来访目的。' if ready else '请问您是拜访、了解公司还是参观展厅？'
        elif goal == 'ask_drink':
            ready = slots.get('beverage') in ('water', 'coffee', 'juice')
            text = '好的，为您准备' + slots['beverage'] if ready else '请问您想喝水、咖啡还是果汁？'
        else:
            texts = {'greet': '您好，欢迎来访。', 'tour': '这里是展厅，为您介绍主要展品。',
                     'goodbye': '感谢来访，再见。', 'summary': '本次参观结束，感谢您的到来。'}
            if goal not in texts:
                return context.result({}, success=False, message='unknown dialogue goal')
            text = texts[goal]
        return {'ready': ready, 'value': dict(slots, question=text, turn_id=request.get('turn_id')), 'text': text}
