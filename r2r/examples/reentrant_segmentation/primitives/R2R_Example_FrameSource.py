"""A bounded source for deterministic mock data or a local video."""
import base64
import json
import time
from pathlib import Path
import r2r
from r2r.msg import message_class
Json = message_class('r2r_msgs/msg/Json')

@r2r.primitive(name='R2R.Example.FrameSource', version='1.0.0', author='R2R', spec={
    'summary': 'Bounded frame source', 'args': [
        {'name': 'count', 'type': 'int', 'default': 60},
        {'name': 'window', 'type': 'int', 'default': 24},
        {'name': 'video', 'type': 'string', 'default': ''},
        {'name': 'output_dir', 'type': 'string', 'default': 'output'}],
    'inputs': [], 'outputs': [{'name': 'frames', 'method': 'stream', 'type': 'r2r_msgs/msg/Json'}],
    'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        count, window = self.params.get('count', 60), self.params.get('window', 24)
        outdir = Path(self.params.get('output_dir', 'output'))
        outdir.mkdir(parents=True, exist_ok=True)
        progress = outdir / 'progress'
        # Source and sink are pinned to the owner; this file only bounds benchmark admission.
        output = self.get_output_stream('frames')
        video = self.params.get('video', '')
        cap = None
        if video:
            import cv2
            cap = cv2.VideoCapture(video)
            if not cap.isOpened():
                raise ValueError('cannot open video: ' + video)
        try:
            for index in range(count):
                while index >= window:
                    done = int(progress.read_text()) if progress.exists() else 0
                    if index-done < window:
                        break
                    if r2r.is_cancelled():
                        return self.create_result(False, 'Cancelled')
                    time.sleep(.002)
                if r2r.is_cancelled():
                    return self.create_result(False, 'Cancelled')
                if cap is None:
                    raw = ('mock-image-' + str(index)).encode()
                else:
                    ok, image = cap.read()
                    if not ok:
                        cap.set(cv2.CAP_PROP_POS_FRAMES, 0)
                        ok, image = cap.read()
                    if not ok:
                        raise ValueError('video contains no readable frame')
                    ok, jpeg = cv2.imencode('.jpg', image, [cv2.IMWRITE_JPEG_QUALITY, 95])
                    if not ok:
                        raise ValueError('JPEG encoding failed')
                    raw = jpeg.tobytes()
                packet = dict(sample_id=str(index), image=base64.b64encode(raw).decode(), sent_ns=time.monotonic_ns())
                if not output.write(Json(json=json.dumps(packet, separators=(',', ':')))):
                    raise RuntimeError('source output rejected')
            return self.create_result()
        finally:
            if cap is not None:
                cap.release()
