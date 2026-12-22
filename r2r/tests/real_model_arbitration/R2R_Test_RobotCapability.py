"""File-controlled robot and speech simulators for arbitration integration tests."""
import json
import os
from pathlib import Path
import time
import r2r


@r2r.primitive(name='R2R.Test.RobotCapability', version='1.0.0', author='R2R', spec={
    'summary': '可暂停的机器人能力模拟器，记录规划、设备授权、检查点及停止回执',
    'args': [{'name': 'root', 'type': 'string', 'required': True}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': [],
    'resumption': {'checkpoint_version': '1', 'restartable': True}})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def record(self, **value):
        value.update(wall_ns=time.time_ns(), monotonic_ns=time.monotonic_ns(), pid=os.getpid())
        raw=(json.dumps(value, ensure_ascii=False)+'\n').encode()
        fd=os.open(str(Path(self.params['root'])/'mock.jsonl'),os.O_APPEND|os.O_CREAT|os.O_WRONLY,0o600)
        try: os.write(fd,raw)
        finally: os.close(fd)

    def serve(self, request, context):
        root=Path(self.params['root']); op=request.get('operation','speech')
        common=dict(op=op, request_id=context.request_id, activation=context.activation,
                    session_id=context.session_id, slots=request.get('slots',{}))
        self.record(phase='start', request=request, grants=context.device_grants, **common)
        faults=json.loads((root/'faults.json').read_text()) if (root/'faults.json').exists() else {}
        if op in ('drive','manipulate') and not context.device_grants:
            return context.result({},success=False,message='mock requires device grant')
        saved=request.get('resume_from') or {}
        if saved and saved.get('schema_version')!='mock.progress.v1':
            return context.result({},success=False,message='unsupported mock checkpoint')
        section=saved.get('next_section',0)
        gate=root/('hold_'+request.get('intent',op))
        end=time.monotonic()+request.get('duration_ms',35)/1000
        while (op in ('drive','manipulate','introduce','speech') and gate.exists()) or time.monotonic()<end:
            if context.cancelled():
                self.record(phase='cancelled',next_section=section,**common)
                data={'ready':False,'value':{'cancelled':True}}
                if op in ('drive','manipulate') and not faults.get('missing_stop'):
                    data.update(context.stopped(evidence={'mock':True,'controller_state':'STOPPED'}))
                    self.record(phase='stopped',**common)
                if op=='speech': data.update(output_id=request['output_id'],status='CANCELLED')
                return context.result(data,success=False,message='mock interrupted',checkpoint={
                    'schema_version':'mock.progress.v1','next_section':section})
            time.sleep(.01)
        if faults.get('fail_operation')==op:
            self.record(phase='failed',**common)
            return context.result({},success=False,message='injected mock actuator failure')
        data={'ready':True,'value':{'operation':op,'slots':request.get('slots',{}),'mock':True}}
        if op in ('drive','manipulate') and not faults.get('missing_stop'):
            data.update(context.stopped(evidence={'mock':True,'controller_state':'STOPPED'}))
            self.record(phase='stopped',**common)
        if op=='speech': data.update(output_id=request['output_id'],status='COMPLETED')
        self.record(phase='completed',**common)
        return data
