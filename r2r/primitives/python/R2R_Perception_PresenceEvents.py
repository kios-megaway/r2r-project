"""Turn debounced detector output into autonomous Task inputs."""
import r2r
from r2r.presence import PresenceGate


@r2r.primitive(name='R2R.Perception.PresenceEvents',version='0.1.0',author='R2R',spec={
    'summary':'读取标准检测结果，在稳定出现或离场时发送任务事件',
    'args':[
        {'name':'topic','type':'string','required':True},
        {'name':'message_type','type':'string','default':'r2r_msgs/msg/Detections2D',
         'enum':['r2r_msgs/msg/Detections2D','std_msgs/msg/Bool']},
        {'name':'arrival_source','type':'string','default':'visitor_arrived'},
        {'name':'departure_source','type':'string','default':''},
        {'name':'label','type':'string','default':'person'},
        {'name':'confidence','type':'float','default':0.7},
        {'name':'stable_ms','type':'int','default':500},
        {'name':'release_ms','type':'int','default':1500},
        {'name':'cooldown_ms','type':'int','default':30000},
        {'name':'max_age_ms','type':'int','default':2000}],
    'request_schema':{'type':'object','properties':{'operation':{'type':'string','enum':['status']}},
                      'required':['operation'],'additionalProperties':False},
    'inputs':[],'outputs':[],'waits':[],'emits':[]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        from r2r.operations import identifier
        self.arrival=identifier(self.params.get('arrival_source','visitor_arrived'))
        self.departure=self.params.get('departure_source','')
        if self.departure:identifier(self.departure)
        fields=('label','confidence','stable_ms','release_ms','cooldown_ms','max_age_ms')
        self.gate=PresenceGate(**{k:self.params[k] for k in fields if k in self.params})
        topic=self.params['topic'].replace('{session}',self._session_id)
        self.topic=topic
        self.subscribe(topic,self._sample,type=self.params.get('message_type','r2r_msgs/msg/Detections2D'),
                       queue_max_messages=1,queue_max_bytes=1048576,overflow_policy='latest')

    def _sample(self,message):
        event=self.gate.update(message)
        if event is None:return
        source=self.arrival if event['data']['present'] else self.departure
        if source:
            self.emit_task_event(source,event['data'],event_id=event['event_id'],
                                 timestamp_ms=event['timestamp_ms'])

    def serve(self,request,context):
        if request!={'operation':'status'}:raise ValueError('only status is supported')
        return self.gate.status()

    def teardown(self):
        if hasattr(self,'topic'):self.unsubscribe(self.topic)
