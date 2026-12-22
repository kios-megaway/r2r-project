"""Resident request/result bridge for OperationPipeline, no business target schema.

Input requests: {request_id: string, payload: any JSON}; output correlated events.
Requires OperationService-compatible background actors in the same session/channel.
"""
import json
import os
from pathlib import Path
import queue
import time
import r2r
from r2r import R2RPrimitiveBase
from r2r.observations import ObservationWriter
from r2r.operations import OperationPipeline,clone,root_topic,result_event

@r2r.primitive(name='R2R.Core.OperationPipeline',cost=.1,spec={
    'summary':'Resident operation coordinator: READY, action result, optional verifier, downstream; no target-specific schema',
    'args':[{'name':'channel','type':'string','required':True},
            {'name':'record_business','type':'bool','default':False},
            {'name':'steps','type':'array','required':True},
            {'name':'ready_timeout_ms','type':'int','default':30000},
            {'name':'operation_timeout_ms','type':'int','default':30000}],
    'inputs':[{'name':'requests','type':'r2r_msgs/msg/Json','method':'stream','required':True}],
    'outputs':[{'name':'results','type':'r2r_msgs/msg/Json','method':'stream','required':True}],
    'waits':[],'emits':[]}, version="0.1.0", author="R2R Team")
class R2R_Core_OperationPipeline(R2RPrimitiveBase):
    def execute(self):
        root=root_topic(self._session_id,self.params['channel'])
        output=self.get_output_stream('results');requests=self.get_input_stream('requests')
        if output is None or requests is None:return self.create_result(False,'requests/results Stream required')
        inbox=queue.Queue(maxsize=256)
        overflow=[False]
        def receive(event):
            try:inbox.put_nowait(clone(event))
            except (ValueError,TypeError,queue.Full):overflow[0]=True
        audit_root=os.environ.get('R2R_OPERATION_AUDIT_DIR','')
        if not audit_root or not Path(audit_root).is_absolute():
            return self.create_result(False,'absolute R2R_OPERATION_AUDIT_DIR is required')
        folder=Path(audit_root)/self._session_id;folder.mkdir(parents=True,exist_ok=True)
        log=(folder/(self._step_id+'.jsonl')).open('a')
        managed=self.params.get('record_business',False)
        if type(managed) is not bool:
            log.close();return self.create_result(False,'record_business must be boolean')
        observation=None
        if managed:
            try:
                steps=[{'step_id':s} if isinstance(s,str) else s for s in self.params['steps']]
                observation=ObservationWriter(audit_root,self._session_id,self._step_id,self.params['channel'],steps)
            except Exception:
                log.close();return self.create_result(False,'business audit unavailable; explicit recovery required')
        def record(event):
            if 'event_id' not in event:
                fields={k:v for k,v in event.items() if k not in ('session_id','status')}
                scope='request' if event['status']=='REJECTED' else 'resource'
                event=result_event(self._session_id,event['status'],scope,**fields)
            event=dict(event,timestamp_ms=time.time_ns()//1_000_000)
            if observation is not None:observation.write(event)
            log.write(json.dumps(event,ensure_ascii=False)+'\n');log.flush()
            # Normalized results have their own topic. Never feed them back to
            # the actor /events inbox (which would form an event echo loop).
            if not self.publish(root+'/results',event):
                raise RuntimeError('operation result pubsub unavailable')
            if not output.write(json.dumps(event,ensure_ascii=False).encode()):
                raise RuntimeError('operation result stream unavailable')
        ready_ms=self.params.get('ready_timeout_ms',30000)
        operation_ms=self.params.get('operation_timeout_ms',30000)
        if type(ready_ms) is not int or not 1<=ready_ms<=300000 or type(operation_ms) is not int or not 1<=operation_ms<=300000:
            log.close()
            if observation is not None:observation.close()
            return self.create_result(False,'invalid operation timeout')
        subscribed=False
        try:
            coordinator=OperationPipeline(self._session_id,self.params['steps'],
                lambda service,msg:self.publish(root+'/command/'+service,msg),record,timeout_s=operation_ms/1000,require_protocol=managed)
            self.subscribe(root+'/events',receive);subscribed=True
            deadline=time.monotonic()+ready_ms/1000;last_ready=0;started=False;fault_reported=False
            while not r2r.is_cancelled():
                if observation is not None and observation.failed:
                    raise RuntimeError('business audit failed; explicit recovery required')
                if overflow[0]:
                    coordinator.cancel();raise RuntimeError('operation event inbox overflow; explicit recovery required')
                for _ in range(256):
                    try:coordinator.handle(inbox.get_nowait())
                    except queue.Empty:break
                coordinator.tick()
                if coordinator.poisoned:
                    # Stop admitting work. Do not terminate task or claim hardware stopped.
                    if not fault_reported:
                        record({'session_id':self._session_id,'status':'RECOVERY_REQUIRED'})
                        fault_reported=True
                    time.sleep(.05);continue
                available=coordinator.available()
                if not started and time.monotonic()>=deadline:
                    record({'session_id':self._session_id,'status':'NOT_READY','message':'resource initialization deadline exceeded'})
                    return self.create_result(False,'Resource READY timeout')
                if available:
                    started=True
                    if time.monotonic()-last_ready>=.25:
                        record({'session_id':self._session_id,'status':'PIPELINE_READY','busy':coordinator.active is not None})
                        last_ready=time.monotonic()
                raw=requests.read(timeout_ms=50)
                if raw is None:continue
                request_id=None
                try:
                    if len(raw)>65536:raise ValueError('oversize request')
                    def unique(items):
                        result={}
                        for k,v in items:
                            if k in result:raise ValueError('duplicate key')
                            result[k]=v
                        return result
                    request=json.loads(raw,object_pairs_hook=unique)
                    if not isinstance(request,dict) or set(request)!={'request_id','payload'}:raise ValueError('invalid request envelope')
                    request_id=request['request_id']
                    reply=coordinator.submit(request_id,request['payload'])
                    if reply.get('status')!='ACCEPTED':record(reply)
                except (ValueError,TypeError,RuntimeError) as exc:
                    # No raw payloads/exception secrets in rejection messages.
                    record({'session_id':self._session_id,'request_id':request_id if isinstance(request_id,str) else None,
                            'status':'REJECTED','message':type(exc).__name__})
            coordinator.cancel()
            return self.create_result(False,'Resident pipeline stopped')
        finally:
            try:
                if subscribed:self.unsubscribe(root+'/events')
            finally:
                log.close()
                if observation is not None:observation.close()

UserPrimitive=R2R_Core_OperationPipeline
