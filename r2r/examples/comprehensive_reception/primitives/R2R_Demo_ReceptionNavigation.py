"""Shared simulated navigation with a bounded cooperative execution loop."""
import time
import uuid
import r2r


@r2r.primitive(name='R2R.Demo.ReceptionNavigation', version='0.1.0', author='R2R', spec={
    'summary': '模拟引导至接待区或会议室，不连接运动设备', 'args': [],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': [],
    'request_schema': {'type': 'object', 'required': ['destination'], 'additionalProperties': False,
        'properties': {'destination': {'type': 'string', 'enum': ['reception', 'meeting_room']}}},
    'result_channels': [{'name': 'destination', 'type': 'string'}, {'name': 'state', 'type': 'string'}, {'name': 'load_id', 'type': 'string'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex

    def serve(self, request, context):
        for _ in range(5):
            if context.cancelled():
                return context.result({}, success=False, message='引导已取消')
            time.sleep(.02)
        return {'destination': request['destination'], 'state': 'MOCK_ARRIVED',
                'load_id': self.load_id}
