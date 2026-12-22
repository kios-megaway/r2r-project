"""Deterministic visitor state source for exercising continuous observation."""
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.VisitorState', version='0.1.0', author='R2R', spec={
    'summary': '模拟访客到达与离开的状态信号；每次调用独立生成一组观察',
    'args': [{'name': 'hold_ms', 'type': 'int', 'default': 300}], 'inputs': [], 'outputs': [], 'waits': [], 'emits': [{'name': 'state'}]})
class UserPrimitive(R2RPrimitiveBase):
    def execute(self):
        # Real cameras/model owners publish the same state port continuously.
        # This finite mock gives the observer time to settle both transitions.
        hold = max(0, self.params.get('hold_ms', 300)) / 1000
        for present, duration in [(True, hold * 2/3), (True, hold / 3), (False, .20)]:
            if r2r.is_cancelled():
                return self.create_result(False, 'visitor source cancelled')
            self.emit_signal('state', {'present': present})
            deadline = time.monotonic() + duration
            while time.monotonic() < deadline and not r2r.is_cancelled():
                time.sleep(.005)
        return self.create_result(True, 'visitor observation finished')
