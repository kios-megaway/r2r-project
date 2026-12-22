"""Three mock cameras and joint readout, sampled into named result channels.

Files contain tiny PGM images so the example exercises real frame references,
not inline image JSON. Production adapters can use Stream/Blob frame handles.
"""
import hashlib
import json
import os
from pathlib import Path
import time
import uuid
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.Observation', version='0.1.0', author='R2R', spec={
    "summary": "三路模拟相机与关节读取，输出同一轮 observation 快照",
    "args": [{"name": "data_dir", "type": "string", "required": True}],
    "request_schema": {
        "type": "object",
        "additionalProperties": False,
        "required": [],
        "properties": {
            "instruction": {"type": "string", "minLength": 1, "default": "抓取红色杯子"}
        },
    },
    "inputs": [],
    "outputs": [],
    "waits": [],
    "emits": [],
    "result_channels": [
        {"name": "instruction", "type": "string"},
        {"name": "sample_id", "type": "string"},
        {"name": "clock_domain", "type": "string"},
        {"name": "front_image", "type": "object"},
        {"name": "left_wrist_image", "type": "object"},
        {"name": "right_wrist_image", "type": "object"},
        {"name": "joints", "type": "object"},
        {"name": "sampler", "type": "object"},
    ],
})
class UserPrimitive(R2RPrimitiveBase):
    def setup(self):
        self.root = Path(self.params['data_dir']).resolve()
        self.root.mkdir(parents=True, exist_ok=True)
        self.load_id = uuid.uuid4().hex
        self.calls = 0
        # Open the three cameras and joint reader here in a real adapter.

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        if context.cancelled():
            return context.result(success=False, message='Sampling cancelled')
        self.calls += 1
        sample_id = uuid.uuid4().hex
        directory = self.root / sample_id
        directory.mkdir()  # Unique immutable frame paths; never overwrite a frame.
        frames = {}
        for index, camera in enumerate(('front', 'left_wrist', 'right_wrist')):
            if context.cancelled():
                return context.result(success=False, message='Sampling cancelled')
            # A physical camera adapter provides its hardware capture timestamp.
            timestamp = time.monotonic_ns()
            image = b'P5\n2 2\n255\n' + bytes([index * 30 + self.calls % 30] * 4)
            path = directory / (camera + '.pgm')
            path.write_bytes(image)
            frames[camera] = dict(sample_id=sample_id, captured_ns=timestamp,
                path=str(path), sha256=hashlib.sha256(image).hexdigest())
        joints_file = self.root / 'joints.json'
        joints = json.loads(joints_file.read_text()) if joints_file.exists() else [0.0] * 6
        return dict(instruction=request.get('instruction', '抓取红色杯子'),
            sample_id=sample_id, clock_domain='local.monotonic',
            front_image=frames['front'], left_wrist_image=frames['left_wrist'],
            right_wrist_image=frames['right_wrist'],
            joints=dict(sample_id=sample_id, captured_ns=time.monotonic_ns(), positions=joints),
            sampler=dict(load_id=self.load_id, call_index=self.calls, pid=os.getpid()))

    def teardown(self):
        # Close all opened cameras and the joint reader, including partial startup.
        self.root = None
