"""Finite VLA substitute / parallel stream consumer / downstream marker for E2E."""
import json
import os
from pathlib import Path
import struct
import time
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name='R2R.Test.StreamAction', cost=.1, spec={
    'summary': 'Consume camera stream or write a downstream marker; no hardware action',
    'args': [{'name': 'evidence_dir', 'type': 'string', 'required': True},
             {'name': 'label', 'type': 'string', 'default': 'action'},
             {'name': 'duration_ms', 'type': 'int', 'default': 500},
             {'name': 'fail', 'type': 'bool', 'default': False}],
    'inputs': [{'name': 'image', 'type': 'r2r_msgs/msg/Bytes', 'method': 'stream', 'required': False}],
    'outputs': [], 'waits': [{'name': 'start'}], 'emits': []}, version="0.1.0", author="R2R Team")
class R2R_Test_StreamAction(R2RPrimitiveBase):
    def execute(self):
        folder = Path(self.params['evidence_dir']); folder.mkdir(parents=True, exist_ok=True)
        label = self.params.get('label', 'action')
        started = time.time_ns() // 1_000_000
        frames = []
        if label != 'next':
            stream = self.get_input_stream('image')
            if stream is None: return self.create_result(False, 'missing image stream')
            deadline = time.monotonic() + self.params.get('duration_ms', 500) / 1000
            while not r2r.is_cancelled() and time.monotonic() < deadline:
                raw = stream.read(timeout_ms=100)
                if raw:
                    size = struct.unpack('>I', raw[:4])[0]
                    frames.append(json.loads(raw[4:4 + size]))
        record = {'pid': os.getpid(), 'label': label, 'started_ms': started,
                  'finished_ms': time.time_ns() // 1_000_000, 'frames': frames}
        with (folder / (label + '.jsonl')).open('a') as log: log.write(json.dumps(record) + '\n')
        return self.create_result(not r2r.is_cancelled() and not self.params.get('fail', False) and (label == 'next' or bool(frames)), label)

UserPrimitive = R2R_Test_StreamAction
