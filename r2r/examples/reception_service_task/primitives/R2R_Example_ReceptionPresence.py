"""Timed presence source for testing departure-triggered phase interruption."""
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.ReceptionPresence', version='0.1.0', author='R2R', spec={
    'summary': '模拟访客在场后离开的状态事件',
    'args': [{'name': 'leave_after_ms', 'type': 'int', 'default': 300}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': [{'name': 'state'}]})
class UserPrimitive(R2RPrimitiveBase):
    def execute(self):
        self.emit_signal('state', {'present': True})
        deadline = time.monotonic() + min(max(self.params.get('leave_after_ms', 300), 1), 30000) / 1000
        while time.monotonic() < deadline:
            if r2r.is_cancelled():
                return self.create_result(False, 'presence monitor cancelled')
            time.sleep(0.005)
        self.emit_signal('state', {'present': False})
        return self.create_result(True, 'visitor left')
