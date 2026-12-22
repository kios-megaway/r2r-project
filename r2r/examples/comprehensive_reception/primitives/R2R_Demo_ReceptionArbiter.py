"""Keep model arbitration and optional active monitoring in one primitive."""
import r2r


@r2r.primitive(name='R2R.Demo.ReceptionArbiter', version='0.1.0', author='R2R', spec={
    'summary': '通过对话选择迎宾、饮品与引导流程，并内置模拟图像监测',
    'args': [{'name': 'model', 'type': 'object', 'required': True}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.Arbitrator):
    def monitor(self, sample, context):
        if context.cancelled():
            return None
        # This marker belongs only to the mock camera; replace with a visual model for real images.
        present = b'mock\x00visitor=1' in bytes(sample.message.data)
        return r2r.Detection('visitor', present, {'count': int(present), 'mock': True})

    def arbitrate(self, event, context):
        return super().arbitrate(event, context)
