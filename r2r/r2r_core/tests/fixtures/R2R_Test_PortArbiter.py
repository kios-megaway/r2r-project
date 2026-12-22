"""One primitive with ordinary ports, configuration, service and arbitration."""
import json
import threading
import r2r
from r2r import arbitration
from r2r.msg import message_class


@r2r.primitive(name='R2R.Test.PortArbiter', version='1.0.0', author='tests', spec={
    'summary': 'Arbitration is an additive primitive capability',
    'args': [{'name': 'trace', 'type': 'string', 'required': True}],
    'config_schema': {'type': 'object', 'properties': {'prefix': {'type': 'string', 'default': 'sample'}},
                      'additionalProperties': False},
    'inputs': [{'name': 'sensor', 'method': 'stream', 'type': 'std_msgs/msg/String'}],
    'outputs': [{'name': 'telemetry', 'method': 'stream', 'type': 'std_msgs/msg/String'}],
    'waits': [], 'emits': [{'name': 'observed'}],
    'request_schema': {'type': 'object', 'properties': {'text': {'type': 'string'}},
                       'required': ['text'], 'additionalProperties': False},
    'result_channels': [{'name': 'echo', 'type': 'string'}, {'name': 'sample', 'type': 'string'}]})
class UserPrimitive(r2r.Arbitrator):
    def record(self, kind, **data):
        with open(self.params['trace'], 'a') as stream:
            stream.write(json.dumps({'kind': kind, **data}) + '\n')

    def setup(self):
        super().setup()
        self.record('setup', config=self.config)
        self.stop = threading.Event()
        self.lock = threading.Lock()
        self.latest = ''
        self.label = self.config['prefix']
        source = self.get_input_stream('sensor')
        output = self.get_output_stream('telemetry')
        if source is None or output is None:
            raise RuntimeError('ordinary primitive stream ports are not bound')
        def forward():
            while not self.stop.is_set():
                sample = source.read_msg(timeout_ms=50)
                if sample is None:
                    continue
                with self.lock:
                    self.latest = sample.data
                    text = self.label + ':' + sample.data
                output.write(message_class('std_msgs/msg/String')(data=text))
                self.emit_signal('observed', {'sample': sample.data})
                self.report_status(details={'sample': sample.data})
        self.thread = threading.Thread(target=forward, daemon=True)
        self.thread.start()

    def serve(self, request, context):
        with self.lock:
            value = {'echo': request['text'], 'sample': self.latest}
        self.record('serve', **value)
        return value

    def arbitrate(self, event, context):
        if event['source'] != 'speech':
            return arbitration.wait('no_change')
        text = event['data']['text']
        with self.lock:
            self.label = text
        self.record('arbitrate', text=text, sources=context.get('sources',{}))
        return arbitration.intent('inspect')

    def teardown(self):
        self.stop.set()
        self.thread.join(1)
        self.record('teardown')
