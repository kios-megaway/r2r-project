"""Mock controller with separate cancellation and stopped acknowledgment."""
import json
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.InterruptibleAction', version='0.1.0', author='R2R', spec={
    'summary': '模拟可中断动作：取消请求之后等待控制器停止确认，再返回回执',
    'args': [{'name': 'duration_ms', 'type': 'int', 'default': 5000},
             {'name': 'stop_delay_ms', 'type': 'int', 'default': 200},
             {'name': 'confirm_stop', 'type': 'bool', 'default': True},
             {'name': 'report', 'type': 'string', 'default': ''}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(R2RPrimitiveBase):
    def record(self, event):
        if self.params.get('report'):
            with open(self.params['report'], 'a') as stream:
                stream.write(json.dumps(dict(event=event, time=time.monotonic(),
                                             activation=self.params['__activation'],
                                             grants=self.device_grants)) + '\n')

    def execute(self):
        self.record('started')
        deadline = time.monotonic() + self.params.get('duration_ms', 5000) / 1000
        while time.monotonic() < deadline:
            if r2r.is_cancelled():
                self.record('cancel_requested')
                # A real driver requests controller.stop(action_id) here, then
                # waits for controller.wait_stopped(action_id). This delay is
                # a deterministic mock of that independent acknowledgment.
                time.sleep(self.params.get('stop_delay_ms', 200) / 1000)
                if self.params.get('confirm_stop', True):
                    self.record('stopped')
                    return self.create_stopped_result(evidence={'controller_state': 'STOPPED'})
                self.record('unconfirmed')
                return self.create_result(False, 'Controller stop not confirmed')
            time.sleep(.005)
        self.record('completed')
        if self.device_grants:
            return self.create_device_result(evidence={'controller_state': 'STOPPED'})
        return self.create_result(True, 'Action completed')
