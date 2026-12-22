"""Validate snapshot identity/freshness before model or controller side effects."""
import copy
import os
from pathlib import Path
import sys
import tempfile
import time
import unittest
from unittest.mock import patch
import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'r2r_core/python_runtime'))
sys.path.insert(0, str(ROOT / 'examples/vla_task/primitives'))
import r2r
from r2r import InvocationContext
from r2r.invocation import supports_service
from R2R_Example_Observation import UserPrimitive as Observation
from R2R_Example_VLA import UserPrimitive as VLA
from R2R_Example_JointWrite import UserPrimitive as JointWrite


class VLATaskTests(unittest.TestCase):
    def test_task_examples_use_the_same_primitives_and_channel_contract(self):
        example = ROOT / 'examples/vla_task'
        tasks = {task['id']: task for task in yaml.safe_load(
            (example / 'tasks.yaml').read_text())['tasks']}
        self.assertEqual(set(tasks), {'vla_once', 'vla_services'})

        direct = tasks['vla_once']['steps']
        services = tasks['vla_services']['services']
        self.assertEqual(
            {step['action'] for step in direct},
            {service['primitive'] for service in services.values()})
        self.assertEqual(
            {step['action'] for step in direct},
            {'R2R.Example.Observation', 'R2R.Example.VLA',
             'R2R.Example.JointWrite'})

        infer = next(step for step in direct if step['step_id'] == 'infer')
        self.assertEqual(
            {name: binding['from'] for name, binding in infer['params'].items()
             if isinstance(binding, dict) and 'from' in binding},
            {
                'data_dir': 'input.data_dir',
                'front_image': 'steps.capture.result.front_image',
                'left_wrist_image': 'steps.capture.result.left_wrist_image',
                'right_wrist_image': 'steps.capture.result.right_wrist_image',
                'joints': 'steps.capture.result.joints',
                'sample_id': 'steps.capture.result.sample_id',
                'clock_domain': 'steps.capture.result.clock_domain',
                'instruction': 'steps.capture.result.instruction',
            })
        service_steps = tasks['vla_services']['steps'][0]['steps']
        self.assertEqual([step['service'] for step in service_steps],
                         ['sensors', 'policy', 'arm'])
        self.assertEqual(service_steps[1]['request'],
                         {'from': 'steps.capture.result'})

        declared_channels = {
            'R2R.Example.Observation': {
                channel['name'] for channel in Observation.__r2r_spec__['result_channels']},
            'R2R.Example.VLA': {
                channel['name'] for channel in VLA.__r2r_spec__['result_channels']},
            'R2R.Example.JointWrite': {
                channel['name'] for channel in JointWrite.__r2r_spec__['result_channels']},
        }
        self.assertEqual(declared_channels['R2R.Example.Observation'], {
            'instruction', 'sample_id', 'clock_domain', 'front_image',
            'left_wrist_image', 'right_wrist_image', 'joints', 'sampler'})
        self.assertEqual(declared_channels['R2R.Example.VLA'],
                         {'command', 'runtime', 'request_id'})
        self.assertEqual(declared_channels['R2R.Example.JointWrite'],
                         {'sample_id', 'positions', 'stop_receipt'})
        for primitive in (Observation, VLA, JointWrite):
            self.assertTrue(supports_service(primitive))

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='r2r-vla-input-')
        self.addCleanup(self.temp.cleanup)
        self.context = InvocationContext(activation=dict(session_id='test', step_id='move',
            scope_id='task', round=1, activation_id='test/move'), device_grants=[dict(
            device='robot01.arm', activation_id='test/move', authority_id='a'*32, generation=1, fence=1)])
        self.sampler = Observation()
        self.sampler.params = dict(data_dir=self.temp.name)
        self.sampler.setup()
        self.addCleanup(self.sampler.teardown)
        self.sample = self.sampler.serve(dict(instruction='grasp'), self.context)
        self.model = VLA()
        self.model.params = dict(data_dir=self.temp.name)
        self.model.setup()
        self.addCleanup(self.model.teardown)
        self.writer = JointWrite()
        self.writer.params = dict(data_dir=self.temp.name)
        self.writer.setup()
        self.addCleanup(self.writer.teardown)

    def test_real_frame_references_and_closed_loop_joint_feedback(self):
        result = self.model.serve(self.sample, self.context)
        self.assertEqual(result['command']['sample_id'], self.sample['sample_id'])
        written = self.writer.serve(result['command'], self.context)
        self.assertTrue(written['stop_receipt']['stopped'])
        self.assertEqual(written['stop_receipt']['grants'], self.context.device_grants)
        after = self.sampler.serve(dict(instruction='next grasp'), self.context)
        self.assertEqual(after['joints']['positions'], result['command']['targets'])
        self.assertNotEqual(after['sample_id'], self.sample['sample_id'])
        self.assertEqual({key for key in after if key.endswith('_image')},
                         {'front_image', 'left_wrist_image', 'right_wrist_image'})
        self.assertEqual(after['sampler']['load_id'], self.sample['sampler']['load_id'])

    def test_reject_mixed_expired_skewed_or_corrupted_samples(self):
        changes = [
            lambda s: s['front_image'].update(sample_id='other-round'),
            lambda s: s['joints'].update(captured_ns=time.monotonic_ns()-10**10),
            lambda s: s['joints'].update(captured_ns=time.monotonic_ns()+10**10),
            lambda s: s['front_image'].update(captured_ns=time.monotonic_ns()-500000000),
            lambda s: s['front_image'].update(sha256='0'*64),
            lambda s: s['joints'].update(positions=[float('nan')]*6),
            lambda s: s.pop('right_wrist_image'),
        ]
        for change in changes:
            with self.subTest(change=change):
                sample = copy.deepcopy(self.sample)
                change(sample)
                result = self.model.serve(sample, self.context).to_dict()
                self.assertFalse(result['success'])
                self.assertEqual(result['data']['code'], 'INVALID_OBSERVATION')
        self.assertEqual(self.model.calls, 0)

    def test_stale_or_cancelled_commands_do_not_write_joints(self):
        command = self.model.serve(self.sample, self.context)['command']
        command['observed_ns'] -= 10**10
        rejected = self.writer.serve(command, self.context).to_dict()
        self.assertFalse(rejected['success'])
        self.assertTrue(rejected['data']['stop_receipt']['stopped'])
        self.assertFalse((Path(self.temp.name) / 'joints.json').exists())
        self.context._cancelled = lambda: True
        rejected = self.writer.serve(command, self.context).to_dict()
        self.assertFalse(rejected['success'])
        self.assertFalse((Path(self.temp.name) / 'commands.jsonl').exists())

    def test_controller_requires_a_current_device_grant(self):
        command = self.model.serve(self.sample, self.context)['command']
        rejected = self.writer.serve(command, InvocationContext()).to_dict()
        self.assertFalse(rejected['success'])
        self.assertFalse((Path(self.temp.name) / 'joints.json').exists())


if __name__ == '__main__':
    unittest.main()
