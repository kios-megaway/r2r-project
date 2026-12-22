"""Resident camera publisher shared by previews, detectors and observation services."""
import r2r
from r2r.camera import SnapshotCamera, CameraBroadcast, camera_topic


@r2r.primitive(name='R2R.Perception.CameraStream', version='0.1.0', author='R2R', spec={
    'summary':'持续发布带来源、时间戳和帧编号的压缩相机画面',
    'args':[
        {'name':'camera_id','type':'string','default':'camera'},
        {'name':'frame_id','type':'string','default':'','summary':'图像光学坐标系，缺省为camera_id_optical'},
        {'name':'topic','type':'string','summary':'可选的固定共享画面主题，缺省按任务会话隔离'},
        {'name':'device','type':'int','default':0},
        {'name':'fps','type':'int','default':5},
        {'name':'max_age_ms','type':'int','default':2000},
        {'name':'wait_timeout_ms','type':'int','default':3000},
        {'name':'max_width','type':'int','default':1280},
        {'name':'jpeg_quality','type':'int','default':85}],
    'request_schema':{'type':'object','properties':{'operation':{'type':'string','enum':['status']}},
                      'required':['operation'],'additionalProperties':False},
    'extensions':{'r2r.camera_stream':{'message_type':'sensor_msgs/msg/CompressedImage','transport':'pubsub',
                   'topic_template':'camera/{session_id}/{camera_id}/frames'}},
    'inputs':[],'outputs':[],'waits':[],'emits':[]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        fields=('camera_id','frame_id','device','fps','max_age_ms','wait_timeout_ms','max_width','jpeg_quality')
        config={key:self.params[key] for key in fields if key in self.params}
        self.topic=self.params.get('topic') or camera_topic(self._session_id,config.get('camera_id','camera'))
        camera=SnapshotCamera(**config)
        self.broadcast=CameraBroadcast(camera,lambda payload:self.publish(self.topic,payload,type='sensor_msgs/msg/CompressedImage'))

    def serve(self,request,context):
        if request!={'operation':'status'}:raise ValueError('only status is supported')
        return dict(self.broadcast.status(),topic=self.topic)

    def teardown(self):
        if hasattr(self,'broadcast'):self.broadcast.close()
