"""Continuous camera frames, bounded observations and optional capture lifecycle."""
import hashlib
import json
from pathlib import Path
import runpy
import struct
import sys
import tempfile
import threading
import time
import types
import unittest
from unittest.mock import patch

if '--standalone' in sys.argv:
    sys.argv.remove('--standalone')
else:
    sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'python_runtime'))
from r2r.camera import (SnapshotCamera, CameraBroadcast, StreamObservation,
                        encode_camera_frame, decode_camera_frame, camera_topic)
from r2r.model_media import image_parts


def frame(sequence=1, epoch='epoch', age=0, source='front', image=b'\xff\xd8\xffmock'):
    meta={'schema_version':'r2r.camera_frame.v1','source_id':source,'stream_epoch':epoch,
          'frame_id':str(sequence),'captured_at_unix_ms':int(time.time()*1000)-age,
          'width':640,'height':480,'image_sha256':hashlib.sha256(image).hexdigest()}
    return encode_camera_frame(image,meta)


class CameraStreamTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory();self.addCleanup(self.temp.cleanup)
        self.root=Path(self.temp.name)

    def observer(self,**kwargs):
        observer=StreamObservation(str(self.root),'front',wait_timeout_ms=30,**kwargs)
        self.addCleanup(observer.close);return observer

    def test_wire_identity_hash_bounds_and_session_namespace(self):
        image,meta=decode_camera_frame(frame())
        self.assertEqual(meta['frame_id'],'1');self.assertEqual(meta['source_id'],'front')
        self.assertEqual(camera_topic('session_1','front'),'camera/session_1/front/frames')
        self.assertNotEqual(camera_topic('session_2','front'),camera_topic('session_1','front'))
        for value in (b'',b'\x00\x01\x00\x01abc',frame()[:-1]+b'x',b'\x00\x00\x00\x02{}x'):
            with self.assertRaises(ValueError):decode_camera_frame(value)
        for value in ('../bad','a/*',''):
            with self.assertRaises(ValueError):camera_topic(value,'front')

    def test_latest_only_does_not_write_unrequested_frames(self):
        observer=self.observer()
        for i in range(100):observer.receive(frame(i))
        self.assertEqual(observer.received,100)
        self.assertEqual(list(self.root.rglob('*.jpg')),[])
        result=observer.snapshot()
        self.assertEqual(result['frame_id'],'99')
        self.assertEqual(len(list(self.root.rglob('*.jpg'))),1)
        parts=image_parts({'evidence':[{'success':True,'fresh':True,'data':result}]},
                          {'image_root':str(self.root),'max_image_age_ms':2000})
        self.assertEqual(parts[0]['type'],'image_url')
        observer.receive(frame(100))
        self.assertEqual(result['frame_id'],'99')
        self.assertEqual((self.root/result['image_ref']).read_bytes(),b'\xff\xd8\xffmock')

    def test_stale_future_corrupt_wrong_source_and_reordering(self):
        observer=self.observer()
        observer.receive(frame(10))
        for payload in (frame(9),frame(11,age=5000),frame(11,age=-5000),frame(11,source='rear'),frame(11)[:-1]+b'x'):
            observer.receive(payload)
        self.assertEqual(observer.rejected,5);self.assertEqual(observer.snapshot()['frame_id'],'10')
        observer.receive(frame(1,epoch='restart'))
        observer.receive(frame(100,epoch='epoch'))
        self.assertEqual(observer.snapshot()['stream_epoch'],'restart')
        self.assertEqual(observer.rejected,6)

    def test_no_frame_disconnect_and_close_do_not_reuse_stale_evidence(self):
        observer=self.observer(max_age_ms=20)
        with self.assertRaisesRegex(ValueError,'fresh camera'):observer.snapshot()
        observer.receive(frame());time.sleep(.04)
        with self.assertRaisesRegex(ValueError,'fresh camera'):observer.snapshot()
        observer.close()
        with self.assertRaisesRegex(ValueError,'closed'):observer.snapshot()

    def test_waiting_observer_can_receive_first_frame(self):
        observer=self.observer();result=[]
        worker=threading.Thread(target=lambda:result.append(observer.snapshot()))
        worker.start();observer.receive(frame(2));worker.join(1)
        self.assertFalse(worker.is_alive());self.assertEqual(result[0]['frame_id'],'2')

    def test_png_is_preserved_without_reencoding(self):
        observer=self.observer();image=b'\x89PNG\r\n\x1a\nexample'
        observer.receive(frame(image=image));result=observer.snapshot()
        self.assertEqual(result['mime_type'],'image/png')
        self.assertEqual((self.root/result['image_ref']).read_bytes(),image)

    def test_legacy_direct_snapshot_keeps_checksum_without_stream_hashing(self):
        from r2r.camera import SnapshotCamera, FrameStore
        camera=object.__new__(SnapshotCamera)
        image=b'\xff\xd8\xffsnapshot'
        metadata={'source_id':'front','captured_at_unix_ms':int(time.time()*1000)}
        camera.store=FrameStore(str(self.root),'front')
        camera.encoded_frame=lambda:(image,metadata)
        try:
            result=camera.snapshot()
            self.assertEqual(result['image_sha256'],hashlib.sha256(image).hexdigest())
            self.assertNotIn('image_sha256',metadata)
        finally:camera.store.close()

    def test_production_camera_service_broadcasts_without_files_or_requests(self):
        class Frame:
            shape=(480,640,3)
            def copy(self):return self
        class Encoded:
            def tobytes(self):return b'\xff\xd8\xffmock'
        captures=[]
        class Capture:
            def __init__(self,device):self.released=False;captures.append(self)
            def set(self,*args):pass
            def isOpened(self):return True
            def read(self):time.sleep(.005);return True,Frame()
            def release(self):self.released=True
        cv=types.SimpleNamespace(VideoCapture=Capture,CAP_PROP_BUFFERSIZE=1,IMWRITE_JPEG_QUALITY=2,
                                 imencode=lambda *args:(True,Encoded()))
        path=Path(__file__).resolve().parents[2]/'primitives/python/R2R_Perception_CameraStream.py'
        cls=runpy.run_path(str(path))['UserPrimitive']
        from r2r.spec_validation import require_valid_spec
        require_valid_spec(cls.__r2r_spec__)
        primitive=cls()
        primitive.params={'camera_id':'front','fps':30};primitive._session_id='test_session'
        received=[]
        primitive.publish=lambda topic,payload,**kwargs:received.append((topic,decode_camera_frame(payload))) or True
        with patch.dict(sys.modules,{'cv2':cv}):
            primitive.setup()
            try:
                end=time.monotonic()+1
                while len(received)<3 and time.monotonic()<end:time.sleep(.01)
                self.assertGreaterEqual(len(received),3)
                self.assertEqual(received[0][0],camera_topic('test_session','front'))
                seq=[int(value[1][1]['source_stamp_ns']) for value in received]
                self.assertEqual(seq,sorted(set(seq)))
                status=primitive.serve({'operation':'status'},None)
                self.assertGreaterEqual(status['published'],3)
            finally:primitive.teardown()
        self.assertTrue(captures[0].released)
        count=len(received);time.sleep(.05);self.assertEqual(len(received),count)
        self.assertEqual(list(self.root.iterdir()),[])

    def test_production_observer_requests_latest_transport_queue(self):
        path=Path(__file__).resolve().parents[2]/'primitives/python/R2R_Perception_CameraObservation.py'
        cls=runpy.run_path(str(path))['UserPrimitive']
        from r2r.spec_validation import require_valid_spec
        require_valid_spec(cls.__r2r_spec__)
        primitive=cls()
        primitive.params={'camera_id':'front','image_root':str(self.root)};primitive._session_id='session'
        subscriptions=[];unsubscribed=[]
        primitive.subscribe=lambda topic,callback,**kw:subscriptions.append((topic,callback,kw)) or True
        primitive.unsubscribe=lambda topic:unsubscribed.append(topic)
        primitive.setup()
        try:
            topic,callback,options=subscriptions[0]
            self.assertEqual(options['queue_max_messages'],1);self.assertEqual(options['overflow_policy'],'latest')
            callback(frame(5));result=primitive.serve({'operation':'snapshot'},None)
            self.assertEqual(result['frame_id'],'5')
        finally:primitive.teardown()
        self.assertEqual(unsubscribed,[topic])


if __name__=='__main__':unittest.main()
