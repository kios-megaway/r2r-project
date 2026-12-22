"""Periodic standard detector samples with two separate occupancy episodes."""
import threading
import time
import r2r
from r2r.msg import message_class


@r2r.primitive(name='R2R.Test.PresenceFeed',version='1.0.0',author='tests',spec={
    'summary':'Two simulated visitor arrivals, no camera or physical device',
    'args':[], 'inputs':[], 'outputs':[], 'waits':[], 'emits':[]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.stop=threading.Event()
        def run():
            beginning=time.monotonic()
            while not self.stop.wait(.025):
                elapsed=time.monotonic()-beginning
                present=elapsed<2 or elapsed>2.8
                value=message_class('std_msgs/msg/Bool')(data=present)
                self.publish('presence/'+self._session_id,value)
        self.thread=threading.Thread(target=run,daemon=True);self.thread.start()
    def serve(self,request,context):return {'running':True}
    def teardown(self):self.stop.set();self.thread.join(1)
