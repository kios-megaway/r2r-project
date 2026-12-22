"""Standard sensor data, separate evidence, and autonomous presence triggers."""
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import time
import unittest
from unittest.mock import patch
import sys
if '--standalone' in sys.argv:sys.argv.remove('--standalone')
else:sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'python_runtime'))
from r2r.msg import message_class, encode_cdr, decode_cdr
from r2r.msg import registry
from r2r.camera import StreamObservation, camera_message, image_metadata, decode_image_message
from r2r.presence import PresenceGate, DETECTIONS, BOOLEAN


def detection(present=True,stamp=100000,track=1):
    return message_class(DETECTIONS)(header={'stamp':{'sec':stamp//1000,'nanosec':stamp%1000*1000000},
         'frame_id':'front_optical'},detections=[message_class('r2r_msgs/msg/Detection2D')(label='person',confidence=0.9,track_id=track)] if present else [])


class StandardPerceptionTests(unittest.TestCase):
    def test_standalone_registry_builtins_match_source(self):
        original=registry._default
        try:
            registry._default=None
            with patch.object(registry,'builtin_msgs_dir',return_value=''):
                builtins=registry.default_registry()
                self.assertIn('sensor_msgs/msg/CompressedImage',builtins.names())
                self.assertIn(DETECTIONS,builtins.names())
                self.assertIn(BOOLEAN,builtins.names())
                self.assertEqual(builtins.type_hash(DETECTIONS),original.type_hash(DETECTIONS) if original else builtins.type_hash(DETECTIONS))
        finally:registry._default=original
        bundled=json.loads((Path(registry.__file__).parent/'builtin.json').read_text())
        root=Path(__file__).resolve().parents[2]/'msgs'
        self.assertEqual(bundled,{str(p.relative_to(root)):p.read_text() for p in root.rglob('*.msg')})

    def test_standard_cdr_image_to_evidence_without_arbitration_fields(self):
        message=camera_message(b'\xff\xd8\xffimage',{'source_id':'camera','coordinate_frame':'optical',
            'captured_at_unix_ms':int(time.time()*1000)})
        self.assertEqual(set(message._fields),{'header','format','data'})
        message=decode_cdr(message._type,encode_cdr(message._type,message))
        with tempfile.TemporaryDirectory() as root:
            observer=StreamObservation(root,'camera')
            try:
                observer.receive(message)
                self.assertNotIn('sample_id',observer.latest[1])
                result=observer.snapshot()
                self.assertEqual(observer.snapshot()['sample_id'],result['sample_id'])
                self.assertEqual(result['coordinate_frame'],'optical')
                self.assertEqual(result['message_type'],'sensor_msgs/msg/CompressedImage')
                self.assertEqual(result['image_sha256'],hashlib.sha256(message.data).hexdigest())
                self.assertTrue(result['sample_id'])
                observer.receive(message)
                self.assertEqual(observer.rejected,1)
                self.assertEqual((Path(root)/result['image_ref']).read_bytes(),message.data)
            finally:observer.close()

    def test_standard_raw_image_stride_validation(self):
        raw=message_class('sensor_msgs/msg/Image')(header={'stamp':{'sec':1,'nanosec':0},'frame_id':'optical'},
              height=1,width=2,encoding='rgb8',is_bigendian=0,step=8,data=b'\x01\x02\x03\x04\x05\x06\0\0')
        self.assertEqual(image_metadata(raw)['message_type'],'sensor_msgs/msg/Image')
        raw.step=7
        with self.assertRaises(ValueError):image_metadata(raw)
        raw.step=8;raw.encoding='16UC1'
        with self.assertRaises(ValueError):image_metadata(raw)

    @unittest.skipUnless(importlib.util.find_spec('numpy'),'optional raw-image conversion requires numpy')
    def test_raw_rgb_conversion_preserves_stride_and_colour(self):
        import numpy as np
        import types
        seen=[]
        def encode(extension,pixels,options):
            seen.append(pixels.copy())
            return True,np.frombuffer(b'\xff\xd8\xfftest',dtype=np.uint8)
        cv=types.SimpleNamespace(COLOR_RGB2BGR=1,COLOR_RGBA2BGR=2,COLOR_BGRA2BGR=3,IMWRITE_JPEG_QUALITY=4,
            cvtColor=lambda pixels,code:pixels[:,:,::-1],imencode=encode)
        raw=message_class('sensor_msgs/msg/Image')(header={'stamp':{'sec':1,'nanosec':0}},
            height=1,width=2,encoding='rgb8',step=8,data=bytes([1,2,3,4,5,6,0,0]))
        with patch.dict(sys.modules,{'cv2':cv}):image,meta=decode_image_message(raw)
        self.assertEqual(seen[0].tolist(),[[[3,2,1],[6,5,4]]])
        self.assertEqual(meta['message_type'],'sensor_msgs/msg/Image')
        self.assertEqual((meta['width'],meta['height']),(2,1))
        self.assertTrue(image.startswith(b'\xff\xd8\xff'))

    def test_presence_requires_stability_once_per_occupancy_and_rearms(self):
        gate=PresenceGate(stable_ms=100,release_ms=200,cooldown_ms=500,max_age_ms=500)
        self.assertIsNone(gate.update(detection(stamp=100000),now_ms=100000,monotonic_ms=0))
        event=gate.update(detection(stamp=100101),now_ms=100101,monotonic_ms=101)
        self.assertEqual(event['data']['kind'],'arrived')
        self.assertEqual(event['data']['track_ids'],[1])
        for t in (120,250,500):self.assertIsNone(gate.update(detection(stamp=100000+t),now_ms=100000+t,monotonic_ms=t))
        self.assertIsNone(gate.update(detection(False,100600),now_ms=100600,monotonic_ms=600))
        event=gate.update(detection(False,100801),now_ms=100801,monotonic_ms=801)
        self.assertEqual(event['data']['kind'],'departed')
        self.assertIsNone(gate.update(detection(stamp=100900),now_ms=100900,monotonic_ms=900))
        second=gate.update(detection(stamp=101001),now_ms=101001,monotonic_ms=1001)
        self.assertEqual(second['data']['kind'],'arrived')
        self.assertNotEqual(event['event_id'],second['event_id'])

    def test_dropout_is_not_departure_and_resets_unconfirmed_stability(self):
        gate=PresenceGate(stable_ms=100,release_ms=100,cooldown_ms=0,max_age_ms=200)
        gate.update(detection(stamp=100000),now_ms=100000,monotonic_ms=0)
        self.assertIsNone(gate.update(detection(stamp=101000),now_ms=101000,monotonic_ms=1000))
        event=gate.update(detection(stamp=101101),now_ms=101101,monotonic_ms=1101)
        self.assertEqual(event['data']['kind'],'arrived')
        self.assertIsNone(gate.update(detection(stamp=102000),now_ms=102000,monotonic_ms=2000))
        self.assertTrue(gate.active)

    def test_stale_low_confidence_and_wrong_types_do_not_trigger(self):
        gate=PresenceGate(stable_ms=0,release_ms=0)
        self.assertIsNone(gate.update(detection(stamp=10),now_ms=100000,monotonic_ms=0))
        low=detection(stamp=100000);low.detections[0].confidence=0.2
        self.assertIsNone(gate.update(low,now_ms=100000,monotonic_ms=1))
        self.assertIsNone(gate.update({'data':True},now_ms=100000,monotonic_ms=2))
        self.assertFalse(gate.active)
        self.assertEqual(gate.rejected,2)

    def test_invalid_detection_timestamp_and_confidence_are_rejected(self):
        for field,value in [('nanosec',-1),('nanosec',1000000000),('sec',True)]:
            gate=PresenceGate(stable_ms=0)
            message=detection()
            setattr(message.header.stamp,field,value)
            self.assertIsNone(gate.update(message,now_ms=100000,monotonic_ms=0))
            self.assertEqual(gate.rejected,1)
        for value in (float('nan'),float('inf'),-0.1,1.1):
            gate=PresenceGate(stable_ms=0)
            message=detection();message.detections[0].confidence=value
            self.assertIsNone(gate.update(message,now_ms=100000,monotonic_ms=0))
            self.assertEqual(gate.rejected,1)

    def test_compressed_format_must_match_payload(self):
        message=camera_message(b'\x89PNG\r\n\x1a\nimage',{
            'source_id':'camera','captured_at_unix_ms':int(time.time()*1000)})
        message.format='jpg'
        with self.assertRaises(ValueError):decode_image_message(message)

    def test_boolean_input_and_cooldown(self):
        gate=PresenceGate(stable_ms=0,release_ms=0,cooldown_ms=500)
        yes=message_class(BOOLEAN)(data=True);no=message_class(BOOLEAN)(data=False)
        self.assertEqual(gate.update(yes,monotonic_ms=0)['data']['kind'],'arrived')
        self.assertEqual(gate.update(no,monotonic_ms=1)['data']['kind'],'departed')
        self.assertIsNone(gate.update(yes,monotonic_ms=2))
        self.assertEqual(gate.update(yes,monotonic_ms=500)['data']['kind'],'arrived')


if __name__=='__main__':unittest.main()
