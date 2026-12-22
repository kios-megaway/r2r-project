import time
import r2r


@r2r.primitive(name='R2R.Test.ConversationOutput', version='1.0.0', author='tests', spec={
    'summary': 'Conversation output receipt and cancellation fixture',
    'args': [], 'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        until = time.monotonic() + 1
        while time.monotonic() < until:
            if context.cancelled():
                return context.result({'output_id': request['output_id'], 'status': 'CANCELLED'},
                                      success=False, message='speech interrupted')
            time.sleep(.005)
        return {'output_id': request['output_id'], 'status': 'COMPLETED'}
