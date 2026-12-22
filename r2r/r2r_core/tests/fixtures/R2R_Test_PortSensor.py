"""Standard resident primitive publishing a declared stream port."""
import threading
import r2r
from r2r.msg import message_class


@r2r.primitive(name='R2R.Test.PortSensor', version='1.0.0', author='tests', spec={
    'summary': 'Typed stream producer', 'args': [], 'inputs': [],
    'outputs': [{'name': 'samples', 'method': 'stream', 'type': 'std_msgs/msg/String'}],
    'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.stop = threading.Event()
        output = self.get_output_stream('samples')
        if output is None:
            raise RuntimeError('samples output is not bound')
        def send():
            count = 0
            while not self.stop.wait(.04):
                count += 1
                output.write(message_class('std_msgs/msg/String')(data=str(count)))
        self.thread = threading.Thread(target=send, daemon=True)
        self.thread.start()

    def serve(self, request, context):
        return {'running': True}

    def teardown(self):
        self.stop.set()
        self.thread.join(1)
