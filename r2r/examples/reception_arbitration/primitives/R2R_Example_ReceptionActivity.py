"""Same implementation in ordinary/service modes; only mock controller I/O."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Example.ReceptionActivity',version='0.1.0',author='R2R',spec={
    'summary':'接待语音、VLA、设备 Mock，支持有版本的介绍进度检查点',
    'args':[{'name':'report_path','type':'string','default':''}],
    'inputs':[],'outputs':[],'waits':[],'emits':[],
    'resumption':{'checkpoint_version':'1','restartable':True},
    'result_channels':[{'name':'ready','type':'bool'},{'name':'value','type':'object'},
                       {'name':'stop_receipt','type':'object','required':False}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id=uuid.uuid4().hex
        self.record({'phase':'setup','owner':self._step_id,'load_id':self.load_id})

    def record(self,item):
        path=self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:stream.write(json.dumps(item,ensure_ascii=False)+'\n')

    def serve(self,request,context):
        op=request['operation'];slots=request.get('slots',{})
        self.record({'phase':'start','op':op,'request_id':context.request_id,'activation':context.activation,
                     'slots':slots,'load_id':self.load_id,'resume':request.get('resume_from')})
        if op=='emit_speech':
            sent=self.emit_task_event('visitor_speech',{'text':request['text']},event_id=request['event_id'],event_type='speech.final')
            return {'ready':bool(sent),'value':{'submitted':bool(sent)}}
        if op=='ask_purpose':
            return {'ready':slots.get('purpose') in ('visit','tour','company'),
                    'value':{'purpose':slots.get('purpose'),'question':'请问您来访是拜访、了解公司还是参观展厅？'}}
        if op=='ask_drink':
            time.sleep(request.get('prompt_ms',0)/1000)
            value={'beverage':slots.get('beverage'),'question':'请问您想喝水、咖啡还是果汁？',
                   'turn_id':request.get('turn_id')}
            return {'ready':slots.get('beverage') in ('water','coffee','juice'),'value':value}
        if op=='introduce':
            saved=request.get('resume_from') or {}
            if saved and (saved.get('schema_version')!='reception.intro.v1' or saved.get('resource_revision')!='company-2026-11'):
                return context.result({},success=False,message='incompatible company resource checkpoint')
            start=saved.get('next_section',0)
            for section in range(start,4):
                end=time.monotonic()+request.get('section_ms',100)/1000
                while time.monotonic()<end:
                    if context.cancelled():
                        self.record({'phase':'paused','op':op,'next_section':section,'load_id':self.load_id})
                        return context.result({'ready':False,'value':{}},success=False,message='intro paused',
                            checkpoint={'schema_version':'reception.intro.v1','resource_revision':'company-2026-11','next_section':section})
                    time.sleep(.005)
                self.record({'phase':'section','section':section,'load_id':self.load_id})
            return {'ready':True,'value':{'sections':4}}
        if op=='vla_plan':
            return {'ready':True,'value':{'action':request.get('action') or ('prepare_coffee' if slots.get('beverage')=='coffee' else 'fetch_beverage'),
                                        'beverage':slots.get('beverage')}}
        if op=='device':
            if not context.device_grants:return context.result({},success=False,message='device grants required')
            end=time.monotonic()+request.get('duration_ms',100)/1000
            while time.monotonic()<end and not context.cancelled():time.sleep(.005)
            self.record({'phase':'controller_stopped','op':op,'request_id':context.request_id,'command':request.get('command'),'load_id':self.load_id})
            data={'ready':not request.get('simulate_failure',False),'value':{'command':request.get('command')}}
            if request.get('confirm_stop',True):data.update(context.stopped(evidence={'controller_state':'STOPPED','mock':True}))
            return context.result(data,success=not request.get('simulate_failure',False),message='mock controller returned')
        if op in ('greet','ask_purpose','return_frontdesk','tour','goodbye','summary'):
            return {'ready':True,'value':{'spoken':op,'load_id':self.load_id}}
        return context.result({},success=False,message='unsupported operation')
