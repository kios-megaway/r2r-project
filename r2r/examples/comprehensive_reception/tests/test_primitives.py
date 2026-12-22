"""Local contract, mock image, cancellation and model protocol checks."""
import json
from pathlib import Path
import struct
import sys
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import urllib.request
import zlib

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE.parents[1] / 'python_sdk'))
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE / 'primitives'))
import r2r
from r2r.arbitration import validate_draft
from r2r.camera import camera_message
from r2r.testing import PrimitiveTest, invoke
from R2R_Demo_ReceptionCamera import png_frame, UserPrimitive as Camera
from R2R_Demo_ReceptionArbiter import UserPrimitive as Arbiter
from R2R_Demo_ReceptionText import UserPrimitive as Text
from R2R_Demo_ReceptionSpeech import UserPrimitive as Speech
from R2R_Demo_ReceptionOrder import UserPrimitive as Order
from R2R_Demo_ReceptionNavigation import UserPrimitive as Navigation
from R2R_Demo_ReceptionFrameProbe import UserPrimitive as Probe
from client import reply_data
from mock_model import decide, MockModelServer


def event(text='', **extra):
    return dict(source='dialogue', data={'text': text}, event_id='input_1', **extra)


class PrimitiveTests(unittest.TestCase):
    def setUp(self):
        stream = patch.object(r2r.R2RPrimitiveBase, 'get_output_stream', return_value=None)
        stream.start()
        self.addCleanup(stream.stop)

    def test_all_specs_are_valid(self):
        for cls in (Camera, Arbiter, Text, Speech, Order, Navigation, Probe):
            with self.subTest(primitive=cls.__r2r_spec__.get('name')):
                r2r.spec_validation.require_valid_spec(cls.__r2r_spec__)
        self.assertTrue(Arbiter.__r2r_spec__['supports_arbitration'])

    def test_png_chunks_and_occupancy(self):
        for present in (False, True):
            raw = png_frame(present)
            self.assertEqual(raw[:8], b'\x89PNG\r\n\x1a\n')
            offset, chunks = 8, {}
            while offset < len(raw):
                size = struct.unpack('!I', raw[offset:offset + 4])[0]
                kind = raw[offset + 4:offset + 8]
                data = raw[offset + 8:offset + 8 + size]
                crc = struct.unpack('!I', raw[offset + 8 + size:offset + 12 + size])[0]
                self.assertEqual(crc, zlib.crc32(kind + data) & 0xffffffff)
                chunks[kind] = data
                offset += size + 12
            self.assertEqual(struct.unpack('!II', chunks[b'IHDR'][:8]), (32, 24))
            self.assertEqual(len(zlib.decompress(chunks[b'IDAT'])), 24 * (32 * 3 + 1))
            self.assertEqual(b'visitor=1' in chunks[b'tEXt'], present)

    def test_monitor_uses_standard_image_and_cancellation(self):
        primitive = Arbiter()
        for present in (False, True):
            message = camera_message(png_frame(present), {'captured_at_unix_ms': 1000, 'source_id': 'front'})
            value = primitive.monitor(SimpleNamespace(message=message), SimpleNamespace(cancelled=lambda: False))
            self.assertEqual(value.key, 'visitor')
            self.assertEqual(value.present, present)
        self.assertIsNone(primitive.monitor(None, SimpleNamespace(cancelled=lambda: True)))

    def test_ordinary_execute_result(self):
        value = invoke(Text, params={'text': ' 来宾 ', 'prefix': '欢迎，', 'suffix': '！'})
        self.assertTrue(value['success'])
        self.assertEqual(value['data']['text'], '欢迎，来宾！')

    def test_shared_speech_defaults_and_cancel(self):
        with PrimitiveTest(Speech) as service:
            first = service.call({'text': '你好'})['data']
            second = service.call({'text': '再见'})['data']
            self.assertEqual(first['load_id'], second['load_id'])
            self.assertEqual(second['spoken'], '再见')
        with PrimitiveTest(Speech, cancelled=lambda: True) as service:
            self.assertFalse(service.call({'text': '取消'})['success'])

    def test_order_defaults_validation_recovery(self):
        with PrimitiveTest(Order) as service:
            first = service.call({'beverage': 'water'})['data']['receipt']
            for payload in ({}, {'beverage': 'tea'}, {'beverage': 'water', 'quantity': 0},
                            {'beverage': 'water', 'quantity': 4}, {'beverage': 'water', 'quantity': True}):
                with self.subTest(payload=payload), self.assertRaises(ValueError):
                    service.call(payload)
            second = service.call({'beverage': 'coffee', 'quantity': 3})['data']['receipt']
            self.assertEqual(first['quantity'], 1)
            self.assertEqual(second['quantity'], 3)
            self.assertEqual(first['load_id'], second['load_id'])

    def test_navigation_cancel_and_reuse(self):
        with PrimitiveTest(Navigation) as service:
            first = service.call({'destination': 'reception'})['data']
            second = service.call({'destination': 'meeting_room'})['data']
            self.assertEqual(second['state'], 'MOCK_ARRIVED')
            self.assertEqual(first['load_id'], second['load_id'])
        with PrimitiveTest(Navigation, cancelled=lambda: True) as service:
            self.assertFalse(service.call({'destination': 'reception'})['success'])

    def test_camera_thread_is_bounded_and_stops(self):
        camera = Camera()
        camera.params = {'fps': 15}
        camera._session_id = 'test_camera'
        frames = []
        published = []
        with patch.object(camera, 'get_output_stream', return_value=SimpleNamespace(write=frames.append)), \
             patch.object(camera, 'publish', side_effect=lambda *a, **k: published.append(a)):
            camera.setup()
            try:
                camera.serve({'present': True}, SimpleNamespace(cancelled=lambda: False))
                threading.Event().wait(.2)
            finally:
                camera.teardown()
        self.assertFalse(camera.thread.is_alive())
        self.assertGreaterEqual(len(frames), 1)
        self.assertLessEqual(len(frames), 4)
        self.assertEqual(len(frames), len(published))
        self.assertTrue(all(m.format == 'png' for m in frames))

    def test_model_decisions_are_protocol_valid(self):
        for text in ('你好', '我想喝点东西', '两杯咖啡', '水', '去会议室', '接待区', '看看画面', '帮助'):
            value = decide(event(text), {})
            self.assertEqual(validate_draft(value), value)
        value = decide(event('看看画面'), {'evidence': [{'evidence_id': 'evidence_1'}]})
        self.assertEqual(validate_draft(value), value)
        self.assertEqual(value['interaction']['evidence_ids'], ['evidence_1'])
        self.assertEqual(decide(dict(event(), source='__lifecycle'), {})['decision']['kind'], 'wait')

    def test_standard_json_reply_decoding(self):
        self.assertEqual(reply_data({'data': {'json': '{"kind":"text.commit"}'}})['kind'], 'text.commit')
        self.assertEqual(reply_data({'data': {'receipt': 1}}), {'receipt': 1})

    def test_model_http_json_and_sse(self):
        with MockModelServer(('127.0.0.1', 0)) as server:
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                for stream in (False, True):
                    payload = {'messages': [{'role': 'system', 'content': ''}, {'role': 'user', 'content': json.dumps({
                        'event': event('帮助'), 'context': {}})}], 'stream': stream}
                    request = urllib.request.Request(f'http://127.0.0.1:{server.server_port}/v1/chat/completions',
                                                     json.dumps(payload).encode(), {'Content-Type': 'application/json'})
                    with urllib.request.urlopen(request, timeout=3) as response:
                        raw = response.read()
                    self.assertIn(b'data: [DONE]' if stream else b'choices', raw)
            finally:
                server.shutdown(); thread.join(3)


if __name__ == '__main__':
    unittest.main(verbosity=2)
