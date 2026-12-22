"""Resident visual verifier for OperationPipeline; camera input is an existing Stream.
Not the one-shot DAG milestone compiler. Model remains an external service.
"""
import copy
from pathlib import Path
import tempfile
import r2r
from r2r import R2RPrimitiveBase
from r2r.operations import OperationService
from R2R_VLM_Milestone import R2R_VLM_Milestone, load_profile, criteria_list


@r2r.primitive(name='R2R.VLM.ResidentMilestone',cost=.1,spec={
    'operation_protocol':'r2r.operation.v1',
    'summary':'Resident operation verifier: READY after config initialization, result per operation',
    'args':[{'name':'channel','type':'string','required':True},
            {'name':'milestone','type':'object','required':True}],
    'inputs':[{'name':'image','type':'r2r_msgs/msg/Bytes','method':'stream','required':True}],
    'outputs':[],'waits':[],'emits':[]}, version="0.1.0", author="R2R Team")
class R2R_VLM_ResidentMilestone(R2RPrimitiveBase):
    def execute(self):
        config=copy.deepcopy(self.params['milestone'])
        def initialize():
            criteria_list(config.get('criteria'))
            if 'context_inputs' in config:raise ValueError('resident verifier gets context from operation, not FC goal')
            evaluator=R2R_VLM_Milestone()
            evaluator._resident_profile=load_profile(config.get('evaluator',{}).get('profile'))
            artifact_dir=Path(evaluator._resident_profile['artifact_dir'])
            artifact_dir.mkdir(parents=True,exist_ok=True)
            with tempfile.TemporaryFile(dir=artifact_dir) as probe:
                probe.write(b'ready');probe.flush()
            evaluator._session_id=self._session_id
            evaluator._step_id=self._step_id
            evaluator.get_input_stream=self.get_input_stream
            return evaluator
        def evaluate(evaluator,request):
            payload=request['payload']
            if not isinstance(payload,dict) or set(payload)!={'request','action_result','step_id','action_operation_id','action_instance_id'}:
                raise ValueError('invalid verification operation')
            evaluator.params={'logical_step_id':payload['step_id'],'milestone':config,
                              '__operation_context':{'request_id':request['request_id'],
                                  'operation_id':request['operation_id'],**payload}}
            result=evaluator.execute().to_dict()
            report=result.get('data',{}).get('milestone')
            if not report:return {'success':False,'message':result.get('message','no evaluation evidence')}
            # Evaluation execution success and business verdict are distinct.
            return {'success':report['error_code'] is None,
                    'data':{'verdict':report['verdict'],'evaluation_id':report['evaluation_id'],
                            'request_id':request['request_id'],'operation_id':request['operation_id']},
                    'message':report['error_code'] or 'evaluation completed'}
        service=OperationService(self,self.params['channel'],initialize,evaluate)
        service.run()
        return self.create_result(False,'Resident verifier stopped; per-operation outcomes are separate')

UserPrimitive=R2R_VLM_ResidentMilestone
