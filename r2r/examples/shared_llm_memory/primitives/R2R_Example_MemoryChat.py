"""Deterministic chat callback using the same Memory API as a remote LLM."""
import r2r


@r2r.primitive(name='R2R.Example.MemoryChat', version='0.1.0', author='R2R', spec={
    'summary': '共享会话历史的模拟聊天原语',
    'args': [{'name': 'shared', 'type': 'string', 'default': 'dialogue'}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': [],
    'request_schema': {'type': 'object', 'properties': {'text': {'type': 'string'}},
                       'required': ['text'], 'additionalProperties': False},
    'result_channels': [{'name': 'text', 'type': 'string', 'required': True}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def complete(self, messages):
        count = sum(message['role'] == 'user' for message in messages)
        return 'turn=' + str(count) + ': ' + messages[-1]['content']

    def serve(self, request, context):
        history = self.memory(shared=self.params.get('shared', 'dialogue'))
        reply = history.run(request['text'], self.complete, request_id=context.invocation_id,
                            cancelled=context.cancelled)
        return {'text': reply['content']}
