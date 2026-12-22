"""Small real-Worker fixtures for Stream scale-out and drain acceptance."""


def primitive_sources():
    common = dict(args=[], waits=[], emits=[], summary='Stream lifecycle acceptance',
                  execution=dict(side_effects=[]))
    port = lambda name: dict(name=name, method='stream', type='r2r_msgs/msg/Json')
    compute = dict(common, inputs=[port('frames')], outputs=[port('actions')],
        request_schema=dict(type='object', properties={}, additionalProperties=False),
        scheduling=dict(replica_safe=True, min_replicas=1, max_replicas=2, ram_mb=1,
            idle_timeout_ms=1000, deadline_ms=30000, routing_mode='pool', stream=dict(
                processing='one_to_one', retry_safe=True, input_mode='partitioned',
                output_mode='ordered', partition_key='json.sample_id', queue_capacity=64,
                frame_timeout_ms=3000)))
    source = dict(common, inputs=[], outputs=[port('frames')])
    sink = dict(common, inputs=[port('actions')], outputs=[])
    imports = '''import json
import os
import time
import r2r
from r2r.msg import message_class
JsonMessage = message_class('r2r_msgs/msg/Json')
'''
    compute_source = imports + f'''
@r2r.primitive(name='R2R.Test.StreamCompute', version='1.0.0', author='R2R', spec={compute!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.reader = self.get_input_stream('frames')
        self.writer = self.get_output_stream('actions')
    def serve(self, request, context):
        return context.result({{}})
    def execute(self):
        while not r2r.is_cancelled():
            frame = self.reader.read(100)
            if frame is None:
                continue
            value = json.loads(frame.json)
            time.sleep(.08 + (value['sample_id'] % 3) * .01)
            value['pid'] = os.getpid()
            assert self.writer.write(JsonMessage(json=json.dumps(value)))
'''
    source_source = imports + f'''
@r2r.primitive(name='R2R.Test.StreamSource', version='1.0.0', author='R2R', spec={source!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        writer = self.get_output_stream('frames')
        time.sleep(.5)
        for sample in range(56):
            if sample == 48:
                # Retain a live session while the completed burst becomes idle.
                time.sleep(8)
            assert writer.write(JsonMessage(json=json.dumps(dict(sample_id=sample))))
            time.sleep(.005 if sample < 48 else .2)
        return self.create_result()
'''
    sink_source = imports + f'''
@r2r.primitive(name='R2R.Test.StreamSink', version='1.0.0', author='R2R', spec={sink!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        reader = self.get_input_stream('actions')
        with open(self.params['trace'], 'w', buffering=1) as output:
            for _ in range(56):
                message = reader.read(20000)
                if message is None:
                    raise TimeoutError('Stream output did not arrive')
                output.write(message.json + '\\n')
        return self.create_result()
'''
    return {
        'R2R_Test_StreamCompute.py': compute_source,
        'R2R_Test_StreamSource.py': source_source,
        'R2R_Test_StreamSink.py': sink_source}
