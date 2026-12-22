"""Shared simulated TTS service; no audio hardware is opened."""
import uuid
from r2r.msg import message_class
import r2r


@r2r.primitive(name='R2R.Demo.ReceptionSpeech', version='0.1.0', author='R2R', spec={
    'summary': '模拟播报，返回文本和共享实例标识', 'args': [],
    'inputs': [], 'outputs': [{'name': 'utterances', 'method': 'stream', 'type': 'std_msgs/msg/String'}], 'waits': [], 'emits': [],
    'request_schema': {'type': 'object', 'required': ['text'], 'additionalProperties': False,
                       'properties': {'text': {'type': 'string', 'minLength': 1, 'maxLength': 500}}},
    'result_channels': [{'name': 'spoken', 'type': 'string'}, {'name': 'load_id', 'type': 'string'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex

    def serve(self, request, context):
        if context.cancelled():
            return context.result({}, success=False, message='播报已取消')
        output = self.get_output_stream('utterances')
        if output is not None:
            output.write(message_class('std_msgs/msg/String')(data=request['text']))
        return {'spoken': request['text'], 'load_id': self.load_id}
