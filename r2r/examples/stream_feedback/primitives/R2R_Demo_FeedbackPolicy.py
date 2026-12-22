import r2r
from r2r.msg import std_msgs


@r2r.primitive(name='R2R.Demo.FeedbackPolicy', version='1.0.0', author='R2R', spec={
    'summary': '读取模拟观测并返回控制命令',
    'args': [],
    'inputs': [{'name': 'observation', 'type': 'std_msgs/msg/Int32', 'required': True}],
    'outputs': [{'name': 'command', 'type': 'std_msgs/msg/Int32'}],
    'waits': [],
    'emits': [],
})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        observations = self.get_input_stream('observation')
        commands = self.get_output_stream('command')
        if observations is None or commands is None:
            return self.create_result(False, 'observation 或 command 端口未连接')
        observation = observations.read(timeout_ms=5000)
        if observation is None:
            return self.create_result(False, '未收到观测')
        if not commands.write(std_msgs.Int32(data=observation.data + 1)):
            return self.create_result(False, '命令发送失败')
        return self.create_result()
