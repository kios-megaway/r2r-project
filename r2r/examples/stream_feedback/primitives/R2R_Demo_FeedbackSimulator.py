import time

import r2r
from r2r.msg import std_msgs


@r2r.primitive(name='R2R.Demo.FeedbackSimulator', version='1.0.0', author='R2R', spec={
    'summary': '发布模拟观测并接收控制命令',
    'args': [],
    'inputs': [{'name': 'command', 'type': 'std_msgs/msg/Int32', 'required': True}],
    'outputs': [{'name': 'observation', 'type': 'std_msgs/msg/Int32'}],
    'waits': [],
    'emits': [],
    'result_channels': [{'name': 'command', 'type': 'int', 'required': True}],
})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        observations = self.get_output_stream('observation')
        commands = self.get_input_stream('command')
        if observations is None or commands is None:
            return self.create_result(False, 'observation 或 command 端口未连接')
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline and not r2r.is_cancelled():
            if not observations.write(std_msgs.Int32(data=41)):
                return self.create_result(False, '观测发送失败')
            command = commands.read(timeout_ms=150)
            if command is not None:
                return self.create_result().add_data('command', command.data)
        return self.create_result(False, '未收到控制命令')
