"""Independent subscriber fixture: observes failure/cancel/duplicates without advancing success chain."""
import json
import os
from pathlib import Path
import queue
import time
import r2r
from r2r import R2RPrimitiveBase
from r2r.operations import root_topic

@r2r.primitive(name='R2R.Test.OperationResultObserver',cost=.1,spec={
    'summary':'TEST ONLY independent result subscriber with once-per-terminal failure action',
    'args':[{'name':'channel','type':'string','required':True},
            {'name':'evidence_dir','type':'string','required':True},
            {'name':'case','type':'string','required':True}],
    'inputs':[],'outputs':[],'waits':[],'emits':[]}, version="0.1.0", author="R2R Team")
class R2R_Test_OperationResultObserver(R2RPrimitiveBase):
    def execute(self):
        folder=Path(self.params['evidence_dir']);folder.mkdir(parents=True,exist_ok=True)
        root=root_topic(self._session_id,self.params['channel'])
        inbox=queue.Queue(maxsize=512);seen=set();received=[];handled=[]
        def receive(event):
            inbox.put_nowait(event)
        self.subscribe(root+'/results',receive)
        deadline=time.monotonic()+40;heartbeat=0
        try:
            with (folder/'observer.jsonl').open('a') as log:
                while not r2r.is_cancelled() and time.monotonic()<deadline:
                    if time.monotonic()-heartbeat>.2:
                        self.publish(root+'/events',{'status':'OBSERVER_READY','session_id':self._session_id})
                        heartbeat=time.monotonic()
                    try:event=inbox.get(timeout=.05)
                    except queue.Empty:continue
                    if event.get('session_id')!=self._session_id:continue
                    log.write(json.dumps(dict(event,observer_pid=os.getpid()))+'\n');log.flush()
                    if event.get('status')=='TEST_OBSERVER_END':
                        duplicates=[e for e in received if e.get('scope')=='operation' and e.get('duplicate')]
                        assert len(duplicates)==3,duplicates
                        expected='CANCELLED' if self.params['case']=='cancel' else 'FAILED'
                        final=[e for e in received if e.get('scope')=='request' and e['status']==expected]
                        assert len(final)==1 and final[0]['request_id']=='request_2',final
                        assert len(handled)==1,handled
                        if self.params['case']=='cancel':
                            late=[e for e in received if e.get('late') and not e.get('duplicate')]
                            assert len(late)==1 and late[0]['service_id']=='verify',late
                            assert late[0]['status']=='OPERATION_COMPLETED'
                            assert late[0]['request_id']==final[0]['request_id']
                        if self.params['case']=='action_fail':
                            failures=[e for e in received if e['status']=='OPERATION_FAILED']
                            assert len(failures)==2 and failures[0]['event_id']==failures[1]['event_id']
                        (folder/'observer-checks.json').write_text(json.dumps({
                            'passed':True,'pid':os.getpid(),'duplicate_deliveries':len(duplicates),
                            'handled_terminal_ids':handled,'case':self.params['case']},indent=2))
                        return self.create_result(True,'subscriber received terminal/duplicate/late results without duplicate effects')
                    received.append(event)
                    # Example business failure subscriber: one chosen scope avoids
                    # counting operation + step + request three times.
                    if event.get('scope')=='request' and event.get('terminal') and event['status'] in ('FAILED','CANCELLED','UNKNOWN'):
                        if event['event_id'] not in seen:
                            seen.add(event['event_id']);handled.append(event['event_id'])
                return self.create_result(False,'observer timed out or cancelled')
        finally:self.unsubscribe(root+'/results')

UserPrimitive=R2R_Test_OperationResultObserver
