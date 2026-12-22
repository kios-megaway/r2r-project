"""No audio dependency: demonstrates one owner, background capture and API restart."""
import threading
import time
import uuid

import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.ConfigurableAudio', version='1.0.0', author='R2R',
    spec=dict(summary='可配置的持续音频采集 mock', args=[], inputs=[], outputs=[], waits=[], emits=[],
        config_schema=dict(type='object', additionalProperties=False, properties=dict(
            device_name=dict(type='string', default='usb:mock-microphone-001', title='麦克风稳定设备名称'),
            sample_rate=dict(type='integer', enum=[16000, 48000], default=16000, title='采样率'),
            source=dict(type='string', default='audio_segments', title='任务数据源 ID'),
            transcript=dict(type='string', default='我想喝一杯咖啡', title='模拟识别文本'))),
        request_schema=dict(type='object', additionalProperties=False, properties=dict(
            delay_ms=dict(type='integer', enum=[0, 500], default=0))),
        result_channels=[dict(name='device_name', type='string'),
                         dict(name='sample_rate', type='int'),
                         dict(name='segments', type='int')]))
class UserPrimitive(R2RPrimitiveBase):
    def configure(self, config):
        if not config['device_name'].strip():
            raise ValueError('device_name must be a stable nonempty physical device name')

    def setup(self):
        self._stop_capture = threading.Event()
        self._capture_thread = None
        self._segments = 0
        self._capture_id = uuid.uuid4().hex
        self.acquire_exclusive_device('audio/' + self.config['device_name'])
        # A real implementation opens ALSA/PortAudio here, after taking the lease.
        if self.config['device_name'].startswith('unavailable:'):
            raise RuntimeError('mock device is unavailable')
        self._capture_thread = threading.Thread(target=self._capture, daemon=True)
        self._capture_thread.start()

    def _capture(self):
        try:
            while not self._stop_capture.wait(.1):
                self._segments += 1
                self.emit_task_event(self.config['source'], dict(audio=dict(
                    mock_transcript=self.config['transcript'], sample_rate=self.config['sample_rate']),
                    segment_id=self._capture_id + '/' + str(self._segments)), event_id=uuid.uuid4().hex)
                self.report_status(details=dict(device_name=self.config['device_name'], segments=self._segments))
        except Exception as error:
            self.report_status(healthy=False, details=dict(error_type=type(error).__name__))

    def serve(self, request, context):
        # Finite status request; continuous acquisition runs independently.
        deadline = time.monotonic() + request['delay_ms'] / 1000
        while time.monotonic() < deadline and not context.cancelled():
            time.sleep(.01)
        return dict(device_name=self.config['device_name'], sample_rate=self.config['sample_rate'], segments=self._segments)

    def teardown(self):
        stop = getattr(self, '_stop_capture', None)
        if stop:
            stop.set()
        thread = getattr(self, '_capture_thread', None)
        if thread:
            thread.join(timeout=2)
            if thread.is_alive():
                raise RuntimeError('capture thread did not stop')
        # Close the real audio stream here. Framework releases the lease afterwards.
