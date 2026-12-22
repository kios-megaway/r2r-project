"""Finite producer/consumer fixture for real resident pipeline request/result Streams."""
import json
from pathlib import Path
import time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name='R2R.Test.OperationClient',cost=.1,spec={
    'summary':'TEST ONLY: sends generic requests via Stream, checks correlated results',
    'args':[{'name':'evidence_dir','type':'string','required':True},
            {'name':'case','type':'string','default':'action_fail'}],
    'inputs':[{'name':'results','type':'r2r_msgs/msg/Json','method':'stream','required':True}],
    'outputs':[{'name':'requests','type':'r2r_msgs/msg/Json','method':'stream','required':True}],
    'waits':[],'emits':[]}, version="0.1.0", author="R2R Team")
class R2R_Test_OperationClient(R2RPrimitiveBase):
    def execute(self):
        folder=Path(self.params['evidence_dir']);folder.mkdir(parents=True,exist_ok=True)
        case=self.params['case'];received=[]
        incoming=self.get_input_stream('results');outgoing=self.get_output_stream('requests')
        if incoming is None or outgoing is None:return self.create_result(False,'missing client streams')
        def receive_until(predicate,timeout=20):
            deadline=time.monotonic()+timeout
            while not r2r.is_cancelled() and time.monotonic()<deadline:
                raw=incoming.read(timeout_ms=100)
                if raw is None:continue
                event=json.loads(raw);received.append(event)
                with (folder/'client.jsonl').open('a') as f:f.write(json.dumps(event)+'\n')
                if predicate(event):return event
            raise TimeoutError('expected operation event did not arrive')
        if case=='init_fail':
            event=receive_until(lambda e:e['status'] in ('RECOVERY_REQUIRED','PIPELINE_READY'))
            assert event['status']=='RECOVERY_REQUIRED'
        else:
            receive_until(lambda e:e['status']=='PIPELINE_READY')
            for i in range(3):
                rid='request_'+str(i)
                request={'request_id':rid,'payload':{'target':'object_'+str(i),
                     'fail_action':i==2 and case=='action_fail','force_verdict':'FAIL' if i==2 else 'PASS'}}
                outgoing.write(json.dumps(request).encode())
                result=receive_until(lambda e:e.get('request_id')==rid and e['status'] in ('COMPLETED','FAILED','UNKNOWN'))
                assert result['status']==('COMPLETED' if i<2 else 'FAILED'),result
            assert len([e for e in received if e['status']=='STEP_COMPLETED' and e['step_id']=='pack'])==2
        (folder/'client-checks.json').write_text(json.dumps({'case':case,'passed':True},indent=2))
        return self.create_result(True,'resident pipeline request/result Stream checks passed')

UserPrimitive=R2R_Test_OperationClient
