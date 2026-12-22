"""Deterministic mock of a model arbitrator. No robot actions live here."""
import json
from pathlib import Path
import time
import uuid
import r2r

@r2r.primitive(name='R2R.Example.ReceptionArbiter',version='0.1.0',author='R2R',spec={
    'summary':'迎宾接待规则仲裁 Mock，可替换为具有相同返回契约的 LLM/VLM',
    'args':[{'name':'report_path','type':'string','default':''},{'name':'delay_ms','type':'int','default':0}],
    'inputs':[],'outputs':[],'waits':[],'emits':[]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.load_id=uuid.uuid4().hex
        self.record({'phase':'setup','load_id':self.load_id})

    def record(self,item):
        path=self.params.get('report_path')
        if path:
            with Path(path).open('a') as stream:stream.write(json.dumps(item,ensure_ascii=False)+'\n')

    def arbitrate(self,event,context):
        self.record({'phase':'decision','event':event,'context':context,'load_id':self.load_id})
        if self.params.get('delay_ms'):time.sleep(self.params['delay_ms']/1000)
        typ=event['type'];data=dict(event.get('data',{}))
        prepared=context.get('inputs',{})
        if 'text' in prepared:data['text']=prepared['text']
        if 'image' in prepared and not isinstance(prepared['image'],dict):raise ValueError('image channel must be an object')
        if typ=='activity.completed' and data.get('intent')=='welcome':
            return {'kind':'intent','intent':'drink'}
        if typ.startswith('activity.'):
            return {'kind':'unhandled'}
        if typ=='test.invalid':return {'kind':'intent','intent':'not_declared'}
        if typ=='test.error':raise RuntimeError('mock arbiter failure')
        if typ=='visitor.arrived':return {'kind':'intent','intent':'welcome'}
        if typ=='visitor.left':return {'kind':'intent','intent':'goodbye'}
        text=data.get('text','')
        if any(word in text for word in ['结束','再见','离开']):return {'kind':'intent','intent':'goodbye'}
        if '取消' in text:return {'kind':'cancel'}
        current=context.get('current') or {}
        if current.get('intent')=='welcome':
            purpose=next((value for word,value in [('拜访','visit'),('参观','tour'),('公司','company')] if word in text),None)
            return {'kind':'update','slots':{'purpose':purpose} if purpose else {}}
        if any(word in text for word in ['公司','company']):return {'kind':'intent','intent':'company_intro'}
        if any(word in text for word in ['参观','展厅','tour']):return {'kind':'intent','intent':'tour'}
        beverage=next((value for word,value in [('水','water'),('咖啡','coffee'),('果汁','juice')] if word in text),None)
        if beverage:
            return {'kind':'intent','intent':'drink','slots':{'beverage':beverage}}
        current=context.get('current') or {}
        if current.get('intent')=='drink':return {'kind':'update','slots':{}}
        if any(word in text for word in ['饮品','喝','drink']):return {'kind':'intent','intent':'drink'}
        return {'kind':'unhandled'}
