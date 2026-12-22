"""Publish valid PNG frames with a deterministic mock occupancy marker."""
import struct
import threading
import time
import zlib

import r2r
from r2r.camera import camera_message, camera_topic


def png_frame(present):
    def chunk(kind, data):
        return struct.pack('!I', len(data)) + kind + data + struct.pack('!I', zlib.crc32(kind + data) & 0xffffffff)
    rgb = bytes((32, 180, 80) if present else (60, 60, 60))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('!2I5B', 32, 24, 8, 2, 0, 0, 0))
            + chunk(b'tEXt', b'mock\x00visitor=' + (b'1' if present else b'0'))
            + chunk(b'IDAT', zlib.compress((b'\x00' + rgb * 32) * 24)) + chunk(b'IEND', b''))


@r2r.primitive(name='R2R.Demo.ReceptionCamera', version='0.1.0', author='R2R', spec={
    'summary': '模拟相机：持续输出标准 PNG 图像，支持切换有无来宾',
    'args': [{'name': 'fps', 'type': 'int', 'default': 5}],
    'inputs': [], 'outputs': [{'name': 'frames', 'method': 'stream', 'type': 'sensor_msgs/msg/CompressedImage'}],
    'waits': [], 'emits': [],
    'request_schema': {'type': 'object', 'properties': {'present': {'type': 'boolean'}}, 'additionalProperties': False},
    'result_channels': [{'name': 'present', 'type': 'bool'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        fps = self.params.get('fps', 5)
        if not 1 <= fps <= 15:
            raise ValueError('fps must be between 1 and 15')
        self.present = False
        self.stop = threading.Event()
        self.output = self.get_output_stream('frames')
        if self.output is None:
            raise ValueError('frames output must be bound')
        self.topic = camera_topic(self._session_id, 'front')
        self.frames = {False: png_frame(False), True: png_frame(True)}
        self.thread = threading.Thread(target=self._capture, args=(1 / fps,), daemon=True)
        self.thread.start()

    def _capture(self, period):
        while not self.stop.wait(period):
            message = camera_message(self.frames[self.present], {
                'captured_at_unix_ms': int(time.time() * 1000), 'source_id': 'front',
                'coordinate_frame': 'front_optical'})
            self.output.write(message)
            self.publish(self.topic, message, type='sensor_msgs/msg/CompressedImage')

    def serve(self, request, context):
        if 'present' in request:
            self.present = request['present']
        return {'present': self.present}

    def teardown(self):
        if hasattr(self, 'stop'):
            self.stop.set()
            self.thread.join(2)
