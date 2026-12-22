"""Deterministic shared camera stream fixture, not a production camera driver."""
import hashlib
import json
import os
from pathlib import Path
import struct
import time
import uuid
import zlib
import r2r
from r2r import R2RPrimitiveBase


def png_1x1(rgb=(0, 200, 0)):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(b'\0' + bytes(rgb))) + chunk(b'IEND', b'')


def encode_frame(image, metadata):
    header = json.dumps(metadata, separators=(',', ':')).encode()
    return struct.pack('>I', len(header)) + header + image


@r2r.primitive(name='R2R.Test.CameraStream', cost=.1, spec={
    'summary': 'Continuous deterministic camera frames, shared by VLA and milestone',
    'args': [{'name': 'evidence_dir', 'type': 'string', 'required': True},
             {'name': 'fault', 'type': 'string', 'default': 'none'}],
    'inputs': [], 'outputs': [{'name': 'frames', 'type': 'r2r_msgs/msg/Bytes', 'method': 'stream'}],
    'waits': [], 'emits': []}, version="0.1.0", author="R2R Team")
class R2R_Test_CameraStream(R2RPrimitiveBase):
    def execute(self):
        folder = Path(self.params['evidence_dir']); folder.mkdir(parents=True, exist_ok=True)
        stream = self.get_output_stream('frames')
        if stream is None:
            return self.create_result(False, 'No camera output stream')
        image = png_1x1(); epoch = uuid.uuid4().hex; count = 0
        (folder / 'camera-start.json').write_text(json.dumps({'pid': os.getpid(), 'epoch': epoch}))
        with (folder / 'camera-frames.jsonl').open('w') as log:
            while not r2r.is_cancelled() and count < 1800:
                meta = {'schema_version': 'r2r.camera_frame.v1', 'source_id': 'test-front',
                        'stream_epoch': epoch, 'frame_id': str(count),
                        'captured_at_unix_ms': time.time_ns() // 1_000_000,
                        'image_sha256': hashlib.sha256(image).hexdigest()}
                if self.params.get('fault') == 'stale': meta['captured_at_unix_ms'] -= 60000
                stream.write(encode_frame(image, meta))
                log.write(json.dumps(meta) + '\n'); log.flush()
                count += 1; time.sleep(.05)
        return self.create_result(True, 'camera frames=' + str(count))

UserPrimitive = R2R_Test_CameraStream
