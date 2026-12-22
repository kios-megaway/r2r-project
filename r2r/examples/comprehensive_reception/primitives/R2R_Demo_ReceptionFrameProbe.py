"""Read the same typed stream that is exported through external IO."""
import time
import r2r


@r2r.primitive(name='R2R.Demo.ReceptionFrameProbe', version='0.1.0', author='R2R', spec={
    'summary': '普通流程读取相机输入端口，检查首帧时效', 'args': [],
    'inputs': [{'name': 'image', 'method': 'stream', 'type': 'sensor_msgs/msg/CompressedImage'}],
    'outputs': [], 'waits': [], 'emits': [],
    'result_channels': [{'name': 'format', 'type': 'string'}, {'name': 'age_ms', 'type': 'int'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        source = self.get_input_stream('image')
        if source is None:
            raise ValueError('image input must be bound')
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and not r2r.is_cancelled():
            frame = source.read_msg(timeout_ms=100)
            if frame is not None:
                stamp = frame.header.stamp
                age = int(time.time() * 1000) - (stamp.sec * 1000 + stamp.nanosec // 1000000)
                return self.create_result().add_data('format', frame.format).add_data('age_ms', age)
        raise TimeoutError('no fresh camera frame within five seconds')
