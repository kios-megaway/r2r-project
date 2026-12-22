"""Local named-stage maps and rejection of obsolete Task stage selection."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import tempfile
import unittest
import uuid

from test_step_management_e2e import port, wait
from test_distributed_results_e2e import Node

COMPUTE = 'R2R.Test.StageCompute'
SOURCE = 'R2R.Test.StageSource'
SINK = 'R2R.Test.StageSink'


def sources(*, execute=False, retry=False, paced=False):
    stream = lambda name: dict(name=name, method='stream', type='r2r_msgs/msg/Json')
    common = dict(args=[], waits=[], emits=[], execution=dict(side_effects=[]))
    spec = dict(common, summary='partial stage acceptance',
        inputs=[stream('images'), stream('depth')],
        outputs=[stream('mask'), stream('confidence'), stream('segmented')],
        request_schema=dict(type='object', properties=dict(count=dict(type='integer', minimum=1))),
        scheduling=dict(replica_safe=True, ram_mb=1, min_replicas=2, max_replicas=2,
            idle_timeout_ms=30000, stream=dict(input_mode='partitioned', output_mode='ordered',
                partition_key='json.frame_id', queue_capacity=8, frame_timeout_ms=3000)))
    if paced:
        spec['scheduling']['stream']['output_pacing'] = 'adaptive'
    imports = '''import json, os, time
from pathlib import Path
import r2r
from r2r.msg import message_class
JsonMessage = message_class('r2r_msgs/msg/Json')
'''
    compute = imports + f'''
@r2r.primitive(name={COMPUTE!r}, version='1.0.0', author='R2R', spec={spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def mark(self, hook):
        with open(self.params['lifecycle'] + '.' + os.environ['R2R_NODE_UUID'], 'a') as trace:
            trace.write(hook + '\\n')
    def setup(self):
        assert not self.params.get('__replica_stage_only')
        self.mark('full_setup')
        self.model = 'loaded'
        self.images = self.get_input_stream('images')
        self.depth = self.get_input_stream('depth')
        self.output = self.get_output_stream('segmented')
        self.completions = self.infer.map(images=self.images, depth=self.depth)
        if self.params.get('__replica_stage'):
            assert self.completions.safe_point is not None, 'missing safe point'
            assert self.completions.submit is not None, 'missing router'
    def teardown(self):
        self.mark('full_teardown')
        self.completions.close()
    def load(self, context):
        assert context['stage_name'] == 'infer'
        self.mark('stage_setup')
        self.model = 'loaded'
    def unload(self, context):
        self.mark('stage_teardown')
        self.model = None
    @r2r.replica_stage(setup='load', teardown='unload', inputs=('images', 'depth'),
        outputs=('mask', 'confidence'), correlation_key='json.frame_id')
    def infer(self, images, depth):
        assert self.model == 'loaded'
        image, distance = json.loads(images.json), json.loads(depth.json)
        assert image['frame_id'] == distance['frame_id']
        time.sleep(.02 + (int(image['frame_id']) % 3) * .01)
        return {{'mask': JsonMessage(json=json.dumps(dict(frame_id=image['frame_id'],
                    mask=distance['value'] * 2, executor=os.environ['R2R_NODE_UUID']))),
                'confidence': JsonMessage(json=json.dumps(dict(score=.9)))}}
    def serve(self, request, context):
        for _ in range(request.get('count', 1)):
            result = next(self.completions)
            original = json.loads(result.sources['images'].json)
            mask = json.loads(result.results['mask'].json)
            score = json.loads(result.results['confidence'].json)
            assert original['frame_id'] == result.frame_id == mask['frame_id']
            assert self.output.write(JsonMessage(json=json.dumps(dict(frame_id=result.frame_id,
                original=original['pixels'], mask=mask['mask'], confidence=score['score'],
                executor=mask['executor'], aggregator=os.environ['R2R_NODE_UUID']))))
        return context.result({{}})
'''
    if retry:
        spec['scheduling']['stream']['frame_timeout_ms'] = 500
        compute = compute.replace("'frame_timeout_ms': 3000", "'frame_timeout_ms': 500")
        compute = compute.replace("        image, distance = json.loads(images.json), json.loads(depth.json)", """        image, distance = json.loads(images.json), json.loads(depth.json)
        if self.params.get('__replica_stage_only'):
            with open(self.params['lifecycle'] + '.attempts', 'a') as calls:
                calls.write(image['frame_id'] + '\\n')
            if not getattr(self, '_delayed_once', False):
                self._delayed_once = True
                time.sleep(.65)""")
    if execute:
        compute = compute.replace('    def serve(self, request, context):', '    def process(self, request, context):')
        compute += '''    def serve(self, request, context):
        return context.result({})
'''
        compute += '''    def execute(self):
        self.setup()
        try:
            self.process({'count': 12}, type('Context', (), {'result': lambda self, value: value})())
            return self.create_result()
        finally:
            self.teardown()
'''
    source_spec = dict(common, summary='correlated sources', inputs=[], outputs=[stream('images'), stream('depth')])
    source = imports + f'''
@r2r.primitive(name={SOURCE!r}, version='1.0.0', author='R2R', spec={source_spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        images = self.get_output_stream('images')
        depth = self.get_output_stream('depth')
        while not Path(self.params['release']).exists():
            time.sleep(.02)
        for pair in range(0, 12, 2):
            for frame in (pair, pair + 1):
                assert images.write(JsonMessage(json=json.dumps(dict(frame_id=str(frame), pixels='image-' + str(frame)))))
            for frame in (pair + 1, pair):
                assert depth.write(JsonMessage(json=json.dumps(dict(frame_id=str(frame), value=frame))))
            time.sleep(.01)
        return self.create_result()
'''
    sink_spec = dict(common, summary='aggregated outputs', inputs=[stream('segmented')], outputs=[])
    sink = imports + f'''
@r2r.primitive(name={SINK!r}, version='1.0.0', author='R2R', spec={sink_spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        reader = self.get_input_stream('segmented')
        with open(self.params['trace'], 'w', buffering=1) as trace:
            for _ in range(12):
                message = reader.read(15000)
                if message is None:
                    raise TimeoutError('stage output did not arrive')
                trace.write(message.json + '\\n')
        return self.create_result()
'''
    return {COMPUTE: compute, SOURCE: source, SINK: sink}


class ReplicaStageE2E(unittest.TestCase):
    def run_stage(self, *, execute=False, validation_only=False, distributed=False, partition=False, paced=False):
        with tempfile.TemporaryDirectory(prefix='r2r-stage-e2e-') as tmp:
            root = Path(tmp)
            try:
                with ExitStack() as stack:
                    group, secret = uuid.uuid4().hex, uuid.uuid4().hex
                    code = sources(execute=execute, paced=paced)
                    if partition:
                        code[SINK] = code[SINK].replace("reader.read(15000)", "reader.read(120000)")
                    listen = port()
                    a = Node(stack, root, 'owner', group, secret, [COMPUTE, SOURCE, SINK], listen,
                             primitive_sources=code, worker_pool_size=4)
                    trace, lifecycle = root / 'outputs.jsonl', root / 'lifecycle'
                    release = root / 'release'
                    plan = dict(id='stage_e2e', graph_version=2, services=dict(compute=dict(
                        primitive=COMPUTE,
                        params=dict(lifecycle=str(lifecycle)),
                        inputs=dict(images='images', depth='depth'),
                        outputs=dict(mask='masks', confidence='confidence', segmented='segmented'))),
                        steps=[dict(step_id='source', action=SOURCE, requirements=dict(uuid=a.uid),
                                    params=dict(release=str(release)), outputs=dict(images='images', depth='depth')),
                               dict(step_id='sink', action=SINK, requirements=dict(uuid=a.uid),
                                    params=dict(trace=str(trace)), inputs=dict(segmented='segmented'))])
                    if execute and not validation_only:
                        plan['services'] = {}
                        plan['steps'].append(dict(step_id='run', action=COMPUTE,
                            params=dict(lifecycle=str(lifecycle)),
                            inputs=dict(images='images', depth='depth'),
                            outputs=dict(mask='masks', confidence='confidence', segmented='segmented')))
                    else:
                        call = dict(step_id='run', service='compute', request=dict(count=12))
                        if partition:
                            # The source waits for re-admission before releasing the first frame.
                            call['request_timeout_ms'] = 120000
                        plan['steps'].append(call)
                    if validation_only:
                        plan['services']['compute']['scheduling'] = dict(enabled=True, stage='infer')
                        validation = a.tasks.validate(plan)
                        self.assertFalse(validation['valid'], validation)
                        self.assertTrue(any('service scheduling must be' in item['message']
                                            for item in validation['issues']), validation)
                        return
                    if distributed:
                        plan['services']['compute']['scheduling'] = dict(enabled=True)
                    sid = a.run(plan)
                    if distributed:
                        wait(lambda: Path(str(lifecycle) + '.' + a.uid).exists())
                        b = Node(stack, root, 'replica', group, secret, [COMPUTE], port(),
                                 connect='tcp/127.0.0.1:' + str(listen),
                                 primitive_sources=code, worker_pool_size=3)
                        wait(lambda: Path(str(lifecycle) + '.' + b.uid).exists())
                        def joined():
                            status = a.api.call('scheduler_status')
                            (root / 'pool.json').write_text(json.dumps(status))
                            return any(sum(not m.get('stopped') and m.get('ready') for m in pool.get('members', [])) == 2
                                       and pool.get('topology_committed')
                                       for pool in status.get('replica_pools', []))
                        wait(joined, timeout=10)
                        if partition:
                            import signal
                            before = a.api.call('scheduler_status')['replica_pools'][0]
                            old = {m['step_id'] for m in before['members'] if m['node_uid'] == b.uid}
                            os.kill(a.proc.pid, signal.SIGSTOP)
                            try:
                                # A detached stage is suspended, not terminal: the same
                                # session must be eligible for a new replica incarnation.
                                suspended = f'Replica session {sid} suspended after coordinator loss'
                                wait(lambda: suspended in (b.root / 'daemon.log').read_text(), timeout=12)
                                self.assertNotEqual(b.sessions.get(sid)['summary']['status'], 'FAILED')
                            finally:
                                os.kill(a.proc.pid, signal.SIGCONT)
                            def rejoined():
                                pools = a.api.call('scheduler_status')['replica_pools']
                                return any(pool.get('topology_committed') and any(
                                    m['node_uid'] == b.uid and m['ready'] and m['step_id'] not in old
                                    for m in pool['members']) for pool in pools)
                            wait(rejoined, timeout=75)
                    release.touch()
                    report = a.report(sid)
                    self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                    rows = [json.loads(line) for line in trace.read_text().splitlines()]
                    self.assertEqual([row['frame_id'] for row in rows], list(map(str, range(12))))
                    if distributed:
                        self.assertTrue(any(row['executor'] == b.uid for row in rows), rows)
                        self.assertEqual(Path(str(lifecycle) + '.' + b.uid).read_text().splitlines()[0], 'stage_setup')
                    else:
                        self.assertTrue(all(row['executor'] == a.uid for row in rows), rows)
                    self.assertTrue(all(row['aggregator'] == a.uid for row in rows), rows)
                    for index, row in enumerate(rows):
                        self.assertEqual(row['original'], 'image-' + str(index))
                        self.assertEqual(row['mask'], index * 2)
                        self.assertEqual(row['confidence'], .9)
                    wait(lambda: 'full_teardown' in Path(str(lifecycle) + '.' + a.uid).read_text())
                    self.assertEqual(Path(str(lifecycle) + '.' + a.uid).read_text().splitlines(),
                                     ['full_setup', 'full_teardown'])
            except BaseException:
                if (root / 'pool.json').exists():
                    print('POOL', (root / 'pool.json').read_text())
                for log in root.glob('*/daemon.log'):
                    print(str(log), log.read_text()[-16000:])
                raise

    def test_serve_local_map_preserves_all_named_sources_and_results(self):
        self.run_stage()

    def test_declared_stage_is_discovered_without_a_task_method_selector(self):
        self.run_stage(distributed=True)

    def test_paced_stage_preserves_source_identity_and_order(self):
        self.run_stage(distributed=True, paced=True)

    def test_partial_replica_rejoins_same_session_after_coordinator_partition(self):
        self.run_stage(distributed=True, partition=True)

    def test_task_stage_selection_is_rejected(self):
        self.run_stage(validation_only=True)

    def test_execute_local_map_preserves_the_same_frame_association(self):
        self.run_stage(execute=True)


if __name__ == '__main__':
    unittest.main()
