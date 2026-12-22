"""Finite consumer of a resident primitive's ordinary output port."""
import json
import time
import r2r


@r2r.primitive(name='R2R.Test.PortSink', version='1.0.0', author='tests', spec={
    'summary': 'Typed stream consumer',
    'args': [{'name': 'trace', 'type': 'string', 'required': True}],
    'inputs': [{'name': 'sample', 'method': 'stream', 'type': 'std_msgs/msg/String'}],
    'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def handle(self, payload, context):
        source = self.get_input_stream('sample')
        if source is None:
            raise RuntimeError('sample input is not bound')
        end = time.monotonic() + 3
        while time.monotonic() < end and not context.cancelled():
            value = source.read_msg(timeout_ms=50)
            if value is not None:
                with open(self.params['trace'], 'a') as stream:
                    stream.write(json.dumps({'kind': 'sink', 'value': value.data}) + '\n')
                return {'value': value.data}
        raise TimeoutError('resident output stream did not reach the dynamic consumer')
