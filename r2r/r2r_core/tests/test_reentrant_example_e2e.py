"""Run the shipped example and generated stage through real Workers and WebSocket SDK."""
from contextlib import ExitStack
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import uuid
from test_distributed_results_e2e import Node
from test_task_control_e2e import BUILD, port, wait
from r2r import DaemonClient, TaskClient, SessionClient

ROOT = Path(__file__).resolve().parents[2]
EXAMPLE = Path(os.environ.get('R2R_REENTRANT_EXAMPLE', ROOT / 'examples/reentrant_segmentation')).resolve()


class ReentrantExampleE2E(unittest.TestCase):
    def test_example_runs_through_public_websocket_sdk(self):
        self.run_example(distributed=False)

    def test_example_discovers_late_compute_node(self):
        self.run_example(distributed=True)

    def run_example(self, *, distributed):
        try:
            from websockets.sync.client import connect
        except ImportError:
            self.skipTest('optional WebSocket SDK extra is not installed')
        spec = importlib.util.spec_from_file_location('segmentation_config', EXAMPLE / 'configure.py')
        config = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(config)
        with tempfile.TemporaryDirectory(prefix='r2r-example-') as directory:
            root = Path(directory)
            count = 80 if distributed else 12
            config.configure(root/'run', count=count)
            plan = json.loads((root/'run/tasks.json').read_text())['tasks'][0]
            primitives = {p.stem.replace('_', '.'): p.read_text() for p in (EXAMPLE/'primitives').glob('R2R_*.py')}
            with ExitStack() as stack:
                group, secret, listen = uuid.uuid4().hex, uuid.uuid4().hex, port()
                node = Node(stack, root, 'owner', group, secret,
                            list(primitives), listen, primitive_sources=primitives, worker_pool_size=4)
                ws_port = json.loads((node.root/'node.json').read_text())['network']['visualization']['port']
                options = dict(url='ws://127.0.0.1:' + str(ws_port), token='', timeout=30)
                tasks, sessions = TaskClient(**options), SessionClient(**options)
                validation = tasks.validate(plan)
                self.assertTrue(validation['valid'], validation)
                tasks.register(plan)
                sid = tasks.run(plan['id'])['session_id']
                if distributed:
                    output = root/'run/output/results.jsonl'
                    wait(lambda: output.exists() and len(output.read_text().splitlines()) >= 2)
                    peer = Node(stack, root, 'compute', group, secret, ['R2R.Example.Segmentation'], port(),
                        connect='tcp/127.0.0.1:' + str(listen), primitive_sources=primitives, worker_pool_size=3)
                report = sessions.wait(sid, timeout=60)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                rows = [json.loads(line) for line in (root/'run/output/results.jsonl').read_text().splitlines()]
                self.assertEqual([r['sample_id'] for r in rows], list(map(str, range(count))))
                self.assertTrue(all(r['aggregator'] == node.uid for r in rows))
                if distributed:
                    self.assertIn(peer.uid, {r['executor'] for r in rows})
                    self.assertIn(node.uid, {r['executor'] for r in rows})
                else:
                    self.assertTrue(all(r['executor'] == node.uid for r in rows))
                self.assertIn('replica_pools', DaemonClient(**options).scheduler_status())

    def test_generated_reentrant_stage_runs_in_real_task(self):
        with tempfile.TemporaryDirectory(prefix='r2r-generated-stage-') as directory:
            root = Path(directory)
            cli = Path(os.environ.get('R2R_TEST_CLI', BUILD/'bin/r2r_cli'))
            result = subprocess.run([str(cli), 'new', 'primitive', 'R2R.Example.Generated', '--official',
                '--author', 'R2R', '--kind', 'replica-stage', '--dir', str(root/'generated')],
                capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            generated = (root/'generated/R2R_Example_Generated.py').read_text()
            stream = lambda n: dict(name=n, method='stream', type='r2r_msgs/msg/Json')
            src_spec = dict(summary='test source', args=[], inputs=[], outputs=[stream('frames')], waits=[], emits=[])
            src = f'''import r2r
from r2r.msg import message_class
Json=message_class('r2r_msgs/msg/Json')
@r2r.primitive(name='R2R.Example.GeneratedSource',version='1.0.0',author='R2R',spec={src_spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        self.get_output_stream('frames').write(Json(json='{{"sample_id":"1"}}'))
        return self.create_result()
'''
            sink_spec = dict(summary='test sink', args=[], inputs=[stream('results')], outputs=[], waits=[], emits=[])
            sink = f'''import r2r
@r2r.primitive(name='R2R.Example.GeneratedSink',version='1.0.0',author='R2R',spec={sink_spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        message=self.get_input_stream('results').read(15000)
        if message is None:raise TimeoutError('missing generated output')
        return self.create_result().add_data('value',message.json)
'''
            code = {'R2R.Example.Generated': generated, 'R2R.Example.GeneratedSource': src, 'R2R.Example.GeneratedSink': sink}
            with ExitStack() as stack:
                node = Node(stack, root, 'owner', uuid.uuid4().hex, uuid.uuid4().hex, list(code), port(), primitive_sources=code, worker_pool_size=4)
                plan = dict(id='generated_stage', graph_version=2,
                    services=dict(compute=dict(primitive='R2R.Example.Generated', scheduling=dict(enabled=True),
                        inputs=dict(frames='frames'), outputs=dict(results='results'))), steps=[
                        dict(step_id='source', action='R2R.Example.GeneratedSource', outputs=dict(frames='frames')),
                        dict(step_id='sink', action='R2R.Example.GeneratedSink', inputs=dict(results='results')),
                        dict(step_id='run', service='compute', request=dict(count=1))])
                sid = node.run(plan)
                report = node.sessions.wait(sid, timeout=45)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)


if __name__ == '__main__':
    unittest.main()
