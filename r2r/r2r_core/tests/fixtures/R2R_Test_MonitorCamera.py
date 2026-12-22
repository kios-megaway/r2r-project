"""Deterministic raw image source with two separate visitor episodes."""
import threading
import time
import r2r
from r2r.msg import message_class


@r2r.primitive(name='R2R.Test.MonitorCamera', version='1.0.0', author='tests', spec={
    'summary':'Image source only, no detection result publication',
    'args':[], 'inputs':[], 'outputs':[], 'waits':[], 'emits':[]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.stop=threading.Event()
        def run():
            beginning=time.monotonic()
            while not self.stop.wait(.025):
                elapsed=time.monotonic()-beginning
                now=time.time_ns()
                present=elapsed<2 or elapsed>2.8
                message=message_class('sensor_msgs/msg/CompressedImage')(
                    header={'stamp':{'sec':now//1000000000,'nanosec':now%1000000000},'frame_id':'front_optical'},
                    format='jpeg',data=b'\xff\xd8\xff'+(b'visitor' if present else b'empty'))
                self.publish('monitor_camera/'+self._session_id,message,type=message._type)
        self.thread=threading.Thread(target=run,daemon=True);self.thread.start()
    def serve(self,request,context):return {'running':True}
    def teardown(self):self.stop.set();self.thread.join(1)
