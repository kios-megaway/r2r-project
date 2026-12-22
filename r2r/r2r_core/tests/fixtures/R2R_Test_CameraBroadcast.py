"""Deterministic continuous source using the production broadcast loop and wire format."""
import hashlib
import threading
import time
import uuid
import r2r
from r2r.camera import CameraBroadcast, camera_topic


class MockCamera:
    def __init__(self, camera_id):
        self.camera_id=camera_id;self.sequence=0;self.epoch=uuid.uuid4().hex
        self.stopped=threading.Event()

    def encoded_frame(self, after_sequence=None):
        if self.stopped.wait(.02):raise ValueError('camera stopped')
        self.sequence+=1
        image=b'\xff\xd8\xffmock-stream-frame'
        return image,{'schema_version':'r2r.camera_frame.v1','source_id':self.camera_id,
            'stream_epoch':self.epoch,'frame_id':str(self.sequence),'width':640,'height':480,
            'captured_at_unix_ms':int(time.time()*1000),'image_sha256':hashlib.sha256(image).hexdigest()}

    def close(self):self.stopped.set()


@r2r.primitive(name='R2R.Test.CameraBroadcast',version='1.0.0',author='tests',spec={
    'summary':'Continuous deterministic camera for transport tests',
    'args':[{'name':'camera_id','type':'string','default':'front'}],
    'request_schema':{'type':'object','properties':{'operation':{'type':'string','enum':['status']}},
                      'required':['operation'],'additionalProperties':False},
    'inputs':[],'outputs':[],'waits':[],'emits':[]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        camera_id=self.params.get('camera_id','front')
        topic=camera_topic(self._session_id,camera_id)
        self.broadcast=CameraBroadcast(MockCamera(camera_id),lambda payload:self.publish(topic,payload))

    def serve(self,request,context):return self.broadcast.status()

    def teardown(self):self.broadcast.close()
