"""Resident local-camera snapshot service for authorized visual observations."""
import r2r


@r2r.primitive(name='R2R.Perception.CameraSnapshot', version='0.1.0', author='R2R', spec={
    'summary': '按需提供本机相机快照，返回图像引用、采集时间和分辨率',
    'args': [
        {'name':'image_root','type':'string','required':True},
        {'name':'camera_id','type':'string','default':'camera'},
        {'name':'device','type':'int','default':0},
        {'name':'fps','type':'int','default':5},
        {'name':'max_age_ms','type':'int','default':2000},
        {'name':'wait_timeout_ms','type':'int','default':3000},
        {'name':'max_width','type':'int','default':1280},
        {'name':'jpeg_quality','type':'int','default':85},
        {'name':'retention_ms','type':'int','default':120000},
        {'name':'max_files','type':'int','default':128},
        {'name':'max_bytes','type':'int','default':134217728}],
    'request_schema': {'type':'object','properties':{'operation':{'type':'string','enum':['snapshot']}},
                       'required':['operation'],'additionalProperties':False},
    'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        from r2r.camera import SnapshotCamera
        fields=('image_root','camera_id','device','fps','max_age_ms','wait_timeout_ms','max_width',
                'jpeg_quality','retention_ms','max_files','max_bytes')
        self.camera=SnapshotCamera(**{key:self.params[key] for key in fields if key in self.params})

    def serve(self,request,context):
        if request != {'operation':'snapshot'}:raise ValueError('only snapshot is supported')
        return self.camera.snapshot()

    def teardown(self):
        if hasattr(self,'camera'):self.camera.close()
