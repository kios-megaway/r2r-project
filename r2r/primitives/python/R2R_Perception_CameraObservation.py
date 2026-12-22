"""Subscribe to an existing camera feed and freeze requested visual evidence."""
import r2r
from r2r.camera import StreamObservation, camera_topic, MAX_FRAME_BYTES, MAX_HEADER_BYTES


@r2r.primitive(name='R2R.Perception.CameraObservation', version='0.1.0', author='R2R', spec={
    'summary':'订阅相机画面流，按需固定最新有效帧供仲裁取证',
    'args':[
        {'name':'image_root','type':'string','required':True},
        {'name':'camera_id','type':'string','default':'camera'},
        {'name':'message_type','type':'string','default':'sensor_msgs/msg/CompressedImage',
         'enum':['sensor_msgs/msg/CompressedImage','sensor_msgs/msg/Image']},
        {'name':'topic','type':'string','summary':'已有相机流的主题，缺省按任务会话和camera_id匹配'},
        {'name':'max_age_ms','type':'int','default':2000},
        {'name':'wait_timeout_ms','type':'int','default':3000},
        {'name':'retention_ms','type':'int','default':120000},
        {'name':'max_files','type':'int','default':128},
        {'name':'max_bytes','type':'int','default':134217728}],
    'request_schema':{'type':'object','properties':{'operation':{'type':'string','enum':['snapshot']}},
                      'required':['operation'],'additionalProperties':False},
    'extensions':{'r2r.camera_stream':{'message_type':'sensor_msgs/msg/CompressedImage','transport':'pubsub',
                   'topic_template':'camera/{session_id}/{camera_id}/frames'}},
    'inputs':[],'outputs':[],'waits':[],'emits':[]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        fields=('image_root','camera_id','max_age_ms','wait_timeout_ms','retention_ms','max_files','max_bytes')
        config={key:self.params[key] for key in fields if key in self.params}
        self.topic=self.params.get('topic') or camera_topic(self._session_id,config.get('camera_id','camera'))
        self.observation=StreamObservation(**config)
        try:
            self.subscribe(self.topic,self.observation.receive,
                type=self.params.get('message_type','sensor_msgs/msg/CompressedImage'),queue_max_messages=1,
                queue_max_bytes=MAX_FRAME_BYTES+MAX_HEADER_BYTES+4,overflow_policy='latest')
        except Exception:
            self.observation.close();raise

    def serve(self,request,context):
        if request!={'operation':'snapshot'}:raise ValueError('only snapshot is supported')
        return self.observation.snapshot()

    def teardown(self):
        if hasattr(self,'observation'):
            try:self.unsubscribe(self.topic)
            finally:self.observation.close()
