"""Resident lifecycle fixture; simulates costly resource load, no robot hardware."""
import json
import os
from pathlib import Path
import time
import r2r
from r2r import R2RPrimitiveBase
from r2r.operations import OperationService

@r2r.primitive(name='R2R.Test.ResidentAction',cost=.1,spec={
    'operation_protocol':'r2r.operation.v1',
    'summary':'TEST ONLY: resources initialize once, repeated operations on one Worker',
    'args':[{'name':'channel','type':'string','required':True},
            {'name':'evidence_dir','type':'string','required':True},
            {'name':'load_ms','type':'int','default':500},
            {'name':'init_fail','type':'bool','default':False}],
    'inputs':[],'outputs':[],'waits':[],'emits':[]}, version="0.1.0", author="R2R Team")
class R2R_Test_ResidentAction(R2RPrimitiveBase):
    def execute(self):
        folder=Path(self.params['evidence_dir']);folder.mkdir(parents=True,exist_ok=True)
        def log(event,**data):
            record=dict(event=event,pid=os.getpid(),step_id=self._step_id,time_ms=time.time_ns()//1_000_000,**data)
            with (folder/(self._step_id+'.jsonl')).open('a') as f:f.write(json.dumps(record)+'\n')
        def initialize():
            log('load_started')
            deadline=time.monotonic()+self.params.get('load_ms',500)/1000
            while time.monotonic()<deadline and not r2r.is_cancelled():time.sleep(.02)
            if self.params.get('init_fail'):raise RuntimeError('fixture initialization failure')
            log('load_completed');return {'calls':0}
        def execute(resources,request):
            resources['calls']+=1
            log('operation',request_id=request['request_id'],operation_id=request['operation_id'],
                calls=resources['calls'],payload=request['payload'])
            return {'success':not request['payload'].get('fail_action',False),
                    'data':{'held':True,'target':request['payload'].get('target'),
                            'calls':resources['calls'],'worker_pid':os.getpid()},'message':'test action result'}
        service=OperationService(self,self.params['channel'],initialize,execute,lambda _:log('cleanup'))
        original=service.emit
        def emit(status,**fields):log(status,instance_id=service.epoch,**fields);return original(status,**fields)
        service.emit=emit
        service.run()
        return self.create_result(False,'Resident fixture stopped')

UserPrimitive=R2R_Test_ResidentAction
