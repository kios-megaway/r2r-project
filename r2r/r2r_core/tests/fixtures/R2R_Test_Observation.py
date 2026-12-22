import time
import r2r


@r2r.primitive(name='R2R.Test.Observation', version='1.0.0', author='tests', spec={
    'summary': '观察供水区的可见水瓶数量',
    'args': [{'name':'stale','type':'bool','default':False}, {'name':'image_root','type':'string'}],
    'request_schema': {'type':'object','properties':{'operation':{'type':'string','enum':['count']}},'required':['operation'],'additionalProperties':False},
    'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.frames=None
        if self.params.get('image_root'):
            from r2r.camera import FrameStore
            self.frames=FrameStore(self.params['image_root'],'mock_camera')

    def teardown(self):
        if self.frames:self.frames.close()

    def serve(self,request,context):
        if self.frames:
            return self.frames.save(b'\xff\xd8\xffmock-camera-frame',int(time.time()*1000),640,480)
        return {'count':2,'observed_at_ms':int(time.time()*1000)-(600000 if self.params.get('stale') else 0),
                'region':'water_shelf','sensor':'mock_camera'}
