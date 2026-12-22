"""Check frame order and persist small results on the source device."""
import json
from pathlib import Path
import r2r

@r2r.primitive(name='R2R.Example.ResultSink', version='1.0.0', author='R2R', spec={
    'summary': 'Ordered result sink', 'args': [
        {'name': 'count', 'type': 'int', 'default': 60},
        {'name': 'output_dir', 'type': 'string', 'default': 'output'}],
    'inputs': [{'name': 'segmented', 'method': 'stream', 'type': 'r2r_msgs/msg/Json'}],
    'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        root = Path(self.params.get('output_dir', 'output'))
        root.mkdir(parents=True, exist_ok=True)
        reader = self.get_input_stream('segmented')
        with (root/'results.jsonl').open('w', buffering=1) as target:
            for index in range(self.params.get('count', 60)):
                message = reader.read(timeout_ms=180000)
                if message is None:
                    raise TimeoutError('missing output ' + str(index))
                result = json.loads(message.json)
                if result['sample_id'] != str(index):
                    raise ValueError('unexpected frame order')
                target.write(json.dumps(result) + '\n')
                temporary = root/'progress.tmp'
                temporary.write_text(str(index+1))
                temporary.replace(root/'progress')
        return self.create_result()
