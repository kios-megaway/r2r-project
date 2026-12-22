import queue
import time
from pathlib import Path
import r2r

@r2r.primitive(name='R2R.Test.ProtocolDriver', version='1', author='tests', spec={
    'summary':'Native cross-language protocol regression',
    'args':[{'name':'mode','type':'string','default':'protocol'},{'name':'gate','type':'string','default':''}],
    'inputs':[], 'outputs':[], 'waits':[], 'emits':[]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        if self.params.get('mode')=='memory':
            history=self.memory(shared='dialogue')
            before=history.snapshot()
            assert len(before['turns'])==2,before
            reply=history.run('python turn', lambda messages: 'python reply', request_id='python-turn')
            assert reply['content']=='python reply'
            return {'success':True,'data':dict(checked=True)}
        if self.params.get('mode')=='gate':
            deadline=time.monotonic()+30
            while not Path(self.params['gate']).exists():
                if r2r.is_cancelled():return self.create_result(False)
                if time.monotonic()>deadline:raise TimeoutError('test gate')
                time.sleep(.01)
            return self.create_result(True)
        root='operations/'+self._session_id+'/task_services'
        events=queue.Queue()
        self.subscribe(root+'/events',events.put)
        def event(status,request_id=None,timeout=5):
            end=time.monotonic()+timeout
            while time.monotonic()<end:
                item=events.get(timeout=max(.01,end-time.monotonic()))
                if item['status']==status and (request_id is None or item.get('request_id')==request_id):return item
            raise TimeoutError(status)
        epoch=event('READY')['instance_id']
        def request(ident,payload,interface='serve'):
            return dict(schema_version='r2r.operation.v1',session_id=self._session_id,service_id='model',instance_id=epoch,
                        operation_id='op_'+ident,request_id=ident,payload=payload,interface=interface)
        def send(message):self.publish(root+'/command/model',message)
        def control(command,ident):
            self.publish(root+'/control/model',dict(schema_version='r2r.service.control.v1',session_id=self._session_id,
                service_id='model',instance_id=epoch,request_id=ident,command=command))
        blocked=request('blocked',dict(mode='block'))
        blocked['activation']=dict(session_id=self._session_id,scope_id='driver',round=1,step_id='blocked',activation_id=self._session_id+'/blocked')
        send(blocked);event('OPERATION_STARTED','blocked')
        control('cancel','blocked')
        stopped=event('OPERATION_CANCELLED','blocked')
        assert stopped['data']['stop_receipt']['stopped'] and stopped['data']['cancelled'],stopped
        assert stopped['checkpoint']['progress']>=1,stopped
        message=request('next',dict(value=5))
        send(message);done=event('OPERATION_COMPLETED','next')
        assert done['data']['value']==10 and not done['data']['cancelled'],done
        send(message);assert event('OPERATION_COMPLETED','next')==done
        for ident,payload in [('bad_type',dict(value='invalid')),('unknown_field',dict(typo=1))]:
            invalid=request(ident,payload)
            send(invalid);rejected=event('OPERATION_FAILED',ident)
            assert 'request.' in rejected['message'],rejected
            send(invalid);assert event('OPERATION_FAILED',ident)==rejected
        control('query','next');assert event('OPERATION_COMPLETED','next')==done
        # A conflicting duplicate and an old epoch cannot perform side effects.
        send(dict(message,payload=dict(value=99)));time.sleep(.05)
        send(dict(request('stale',dict(value=99)),instance_id='old_epoch'));time.sleep(.05)
        send(request('later',dict(value=7)))
        later=event('OPERATION_COMPLETED','later')
        assert later['data']['calls']==done['data']['calls']+1,later
        send(request('arb_bad',dict(event=dict(throw=True),context={}),interface='arbitrate'))
        event('OPERATION_FAILED','arb_bad')
        send(request('arb_ok',dict(event=dict(intent='answer'),context={}),interface='arbitrate'))
        assert event('OPERATION_COMPLETED','arb_ok')['data']['intent']=='answer'
        self.unsubscribe(root+'/events')
        return {'success':True,'data':dict(checked=True)}
