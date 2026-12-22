"""Retain images on the owner and distribute only independent inference work."""
import base64
import hashlib
import json
import os
import time
import zlib
from pathlib import Path
import r2r
from r2r.msg import message_class

Json = message_class('r2r_msgs/msg/Json')
PORT = lambda name: dict(name=name, method='stream', type='r2r_msgs/msg/Json')

@r2r.primitive(name='R2R.Example.Segmentation', version='1.0.0', author='R2R', spec={
    'summary': 'Frame-safe inference stage with owner-side completion',
    'args': [
        {'name': 'backend', 'type': 'string', 'default': 'mock', 'enum': ['mock', 'auto', 'torch', 'openvino']},
        {'name': 'model_root', 'type': 'string', 'default': ''},
        {'name': 'device', 'type': 'string', 'default': 'auto'},
        {'name': 'delay_ms', 'type': 'int', 'default': 100},
        {'name': 'load_ms', 'type': 'int', 'default': 100},
        {'name': 'output_dir', 'type': 'string', 'default': 'output'}],
    'inputs': [PORT('frames')], 'outputs': [PORT('mask'), PORT('segmented')],
    'waits': [], 'emits': [], 'execution': {'side_effects': []},
    'request_schema': {'type': 'object', 'required': ['count'],
                       'properties': {'count': {'type': 'integer', 'minimum': 1}}},
    'scheduling': {'replica_safe': True, 'ram_mb': 1,
        'min_replicas': 1, 'max_replicas': 3, 'idle_timeout_ms': 600000,
        'stream': {'input_mode': 'partitioned', 'output_mode': 'ordered',
            'partition_key': 'json.sample_id',
            'queue_capacity': 24, 'frame_timeout_ms': 60000}}})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def load_compute(self, context):
        # Every remote compute instance owns its model. The owner calls this hook too.
        self.engine = None
        backend = self.params.get('backend', 'mock')
        if backend == 'mock':
            time.sleep(self.params.get('load_ms', 100) / 1000)
        else:
            from dino_engine import TorchEngine, OVEngine
            root = Path(self.params['model_root']).expanduser().resolve()
            device = self.params.get('device', 'auto')
            if backend == 'auto':
                backend = 'torch' if (root/'runs/endoseg/best.pth').is_file() else 'openvino'
            if backend == 'torch':
                self.engine = TorchEngine(root, device, .5)
            else:
                self.engine = OVEngine(root / 'models/endoseg_fp16.xml', device, .5)

    def close_compute(self, context):
        if getattr(self, 'engine', None) is not None:
            self.engine.close()
            self.engine = None

    def setup(self):
        self.load_compute({})
        self.output = self.get_output_stream('segmented')
        self.completions = self.infer.map(frames=self.get_input_stream('frames'))
        self.outdir = Path(self.params.get('output_dir', 'output'))
        self.outdir.mkdir(parents=True, exist_ok=True)

    @r2r.replica_stage(setup='load_compute', teardown='close_compute',
        inputs=('frames',), outputs=('mask',), correlation_key='json.sample_id')
    def infer(self, frames):
        # This function only depends on this frame and read-only loaded resources.
        packet = json.loads(frames.json)
        raw = base64.b64decode(packet['image'])
        started = time.monotonic()
        if self.engine is None:
            time.sleep(self.params.get('delay_ms', 100) / 1000)
            mask = dict(mock_mask=hashlib.sha256(raw).hexdigest()[:16])
        else:
            import cv2
            import numpy as np
            image = cv2.imdecode(np.frombuffer(raw, np.uint8), cv2.IMREAD_COLOR)
            if image is None:
                raise ValueError('invalid image for frame ' + packet['sample_id'])
            infer_ms, pixels = self.engine.infer(image)
            mask = dict(shape=list(pixels.shape), infer_ms=infer_ms,
                mask=base64.b64encode(zlib.compress(np.packbits(pixels).tobytes(), 1)).decode())
        # Only the mask and small metadata return; the original image stays on the owner.
        mask.update(sample_id=packet['sample_id'], source_hash=hashlib.sha256(raw).hexdigest(),
            executor=os.environ.get('R2R_NODE_UUID', 'local'), process_ms=(time.monotonic()-started)*1000)
        return {'mask': Json(json=json.dumps(mask, separators=(',', ':')))}

    def serve(self, request, context):
        for _ in range(request['count']):
            if context.cancelled():
                return context.result(success=False, message='Cancelled')
            completion = next(self.completions)
            # Both mappings use declared port names, with the same runtime frame identity.
            original = json.loads(completion.sources['frames'].json)
            result = json.loads(completion.results['mask'].json)
            raw = base64.b64decode(original['image'])
            if not (completion.frame_id == original['sample_id'] == result['sample_id']):
                raise ValueError('frame identity mismatch')
            if hashlib.sha256(raw).hexdigest() != result['source_hash']:
                raise ValueError('source content mismatch')
            if 'mask' in result:
                import cv2
                import numpy as np
                image = cv2.imdecode(np.frombuffer(raw, np.uint8), cv2.IMREAD_COLOR)
                h, w = result['shape']
                packed = zlib.decompress(base64.b64decode(result.pop('mask')))
                mask = np.unpackbits(np.frombuffer(packed, np.uint8))[:h*w].reshape(h, w)
                mask = cv2.resize(mask, (image.shape[1], image.shape[0]), interpolation=cv2.INTER_NEAREST).astype(bool)
                image[mask] = (.5*image[mask] + .5*np.array([0, 255, 0])).astype(np.uint8)
                if int(original['sample_id']) % 100 == 0:
                    cv2.imwrite(str(self.outdir / ('overlay-' + original['sample_id'] + '.jpg')), image)
            result.update(sequence=completion.sequence, aggregator=os.environ.get('R2R_NODE_UUID', 'local'),
                e2e_ms=(time.monotonic_ns()-original['sent_ns'])/1e6)
            if not self.output.write(Json(json=json.dumps(result, separators=(',', ':')))):
                raise RuntimeError('result output rejected')
        return context.result({})

    def teardown(self):
        try:
            if getattr(self, 'completions', None) is not None:
                self.completions.close()
        finally:
            self.close_compute({})
