"""Finite E2E driver for resident actors. Not a user goal service or DAG compiler."""
import json
from pathlib import Path
import queue
import time
import r2r
from r2r import R2RPrimitiveBase
from r2r.operations import OperationPipeline,root_topic

@r2r.primitive(name='R2R.Test.OperationDriver',cost=.1,spec={
    'summary':'TEST ONLY: two successful resident requests then terminal negative scenario',
    'args':[{'name':'channel','type':'string','required':True},
            {'name':'evidence_dir','type':'string','required':True},
            {'name':'case','type':'string','default':'action_fail'},
            {'name':'observe_results','type':'bool','default':False}],
    'inputs':[],'outputs':[],'waits':[],'emits':[]}, version="0.1.0", author="R2R Team")
class R2R_Test_OperationDriver(R2RPrimitiveBase):
    def execute(self):
        folder=Path(self.params['evidence_dir']);folder.mkdir(parents=True,exist_ok=True)
        case=self.params.get('case','action_fail')
        events=queue.Queue(maxsize=256);root=root_topic(self._session_id,self.params['channel'])
        log=[];commands=[];observer_ready=False
        observing=self.params.get('observe_results',False)
        def record(event):
            event=dict(event,time_ms=time.time_ns()//1_000_000);log.append(event)
            with (folder/'pipeline.jsonl').open('a') as f:f.write(json.dumps(event)+'\n')
            if observing:assert self.publish(root+'/results',event)
        def send(service,msg):
            commands.append(msg)
            return self.publish(root+'/command/'+service,msg)
        pipeline=OperationPipeline(self._session_id,[{'step_id':'pick','milestone':'verify'},'pack'],
                    send,record,timeout_s=8)
        def receive(message):
            try:events.put_nowait(message)
            except queue.Full:pass
        self.subscribe(root+'/events',receive)
        def pump():
            nonlocal observer_ready
            try:
                event=events.get(timeout=.05)
                with (folder/'wire.jsonl').open('a') as f:f.write(json.dumps(dict(event,received_ms=time.time_ns()//1_000_000))+'\n')
                if event.get('status')=='OBSERVER_READY':observer_ready=True
                pipeline.handle(event)
            except queue.Empty:pass
            pipeline.tick()
        try:
            deadline=time.monotonic()+8
            while (not pipeline.available() or (observing and not observer_ready)) and not r2r.is_cancelled() and time.monotonic()<deadline:
                pump()
                if pipeline.poisoned:break
            if case=='init_fail':
                assert not pipeline.available() and pipeline.poisoned
                (folder/'checks.json').write_text(json.dumps({'case':case,'passed':True,'ready':list(pipeline.ready)}))
                return self.create_result(True,'init failure correctly blocked operation')
            assert pipeline.available() and (not observing or observer_ready),'services/observer never READY'
            epochs=dict(pipeline.ready)
            for i in range(3):
                request_id='request_'+str(i)
                payload={'target':'object_'+str(i),'fail_action':i==2 and case=='action_fail',
                         'force_verdict':'FAIL' if i==2 and case=='milestone_fail' else 'PASS'}
                pipeline.submit(request_id,payload)
                # Repeated client submission doesn't execute twice.
                pipeline.submit(request_id,payload)
                cancelled=False
                deadline=time.monotonic()+20
                while pipeline.active and time.monotonic()<deadline and not r2r.is_cancelled():
                    pump()
                    if case=='cancel' and i==2 and pipeline.active and pipeline.active['phase']=='milestone' and not cancelled:
                        pipeline.cancel();cancelled=True
                assert request_id in pipeline.results,'operation chain never terminated'
                expected='COMPLETED' if i<2 else 'CANCELLED' if case=='cancel' else 'FAILED'
                assert pipeline.results[request_id][1]['status']==expected,pipeline.results
                assert pipeline.ready==epochs,'resources restarted'
                assert pipeline.submit(request_id,payload)==pipeline.results[request_id][1]
                if observing:
                    # Retransmit an actually executed command; the actor replays
                    # its cached result, never re-enters the hardware callback.
                    command=next(c for c in commands if c['request_id']==request_id and c['service_id']=='pick')
                    assert self.publish(root+'/command/pick',command)
                    end=time.monotonic()+3
                    while time.monotonic()<end:
                        pump()
                        if any(e.get('operation_id')==command['operation_id'] and e.get('duplicate') for e in log):break
                    else:raise AssertionError('duplicate result was not observable')
            # Let a late verifier response arrive; it must not release packing.
            end=time.monotonic()+1.5
            while time.monotonic()<end:pump()
            assert len([e for e in log if e['status']=='STEP_COMPLETED' and e['step_id']=='pack'])==2
            if observing:
                assert self.publish(root+'/results',{'status':'TEST_OBSERVER_END','session_id':self._session_id,'case':case})
            (folder/'checks.json').write_text(json.dumps({'case':case,'passed':True,'instances':epochs,
                'results':{k:v[1]['status'] for k,v in pipeline.results.items()}},indent=2))
            return self.create_result(True,'resident operation sequencing verified')
        finally:self.unsubscribe(root+'/events')

UserPrimitive=R2R_Test_OperationDriver
