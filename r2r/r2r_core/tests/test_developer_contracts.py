"""Cross-language contract constraints and offline authoring artifacts."""
import copy
import json
import os
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import Mock
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / os.environ.get('R2R_TEST_PYTHON_PACKAGE', 'python_sdk')))
from r2r.contracts import export_contracts, lock_plan, compare_contracts
from r2r.request_contract import validate_schema, normalize_value
from r2r.invocation import validate_result_channels
from r2r.spec_validation import require_valid_spec

BASE = dict(id='R2R.Test.Coding', version='1.0.0', author='tests', lang='python',
            summary='contract', args=[], inputs=[], outputs=[], waits=[], emits=[])


class Contracts(unittest.TestCase):
    def test_constraints_match_native(self):
        cases = []
        for schema, good, bad in [
            ({'type': 'number', 'minimum': 0, 'maximum': 1}, [0, .5, 1], [-1, 2, True]),
            ({'type': 'integer', 'exclusiveMinimum': 0, 'exclusiveMaximum': 3}, [1, 2], [0, 3]),
            ({'type': 'string', 'minLength': 2, 'maxLength': 3}, ['中文', 'abc'], ['a', 'abcd']),
            ({'type': 'string', 'pattern': '^[A-Za-z0-9_-]{1,8}$'}, ['robot_1', 'x'], ['', 'bad!', '中文']),
            ({'type': 'array', 'minItems': 1, 'maxItems': 2, 'items': {'type': 'integer'}}, [[1], [1, 2]], [[], [1, 2, 3], [True]])]:
            for valid, values in ((True, good), (False, bad)):
                for value in values:
                    cases.append(dict(schema=schema, value=value, expected=valid))
        build = Path(os.environ.get('R2R_TEST_BUILD', ROOT / 'build-e2e')).resolve()
        process = subprocess.run([str(build / 'bin/spec_validation_probe')], input=json.dumps({'values': cases}),
                                 text=True, capture_output=True, check=True)
        native = json.loads(process.stdout)
        for case, result in zip(cases, native):
            with self.subTest(case=case):
                validate_schema(case['schema'])
                if case['expected']:
                    self.assertEqual(normalize_value(case['value'], case['schema']), case['value'])
                else:
                    with self.assertRaises(ValueError):
                        normalize_value(case['value'], case['schema'])
                self.assertEqual(result['valid'], case['expected'], result)

    def test_export_lock_and_conservative_evolution(self):
        spec = copy.deepcopy(BASE)
        spec['extensions'] = {'com.acme.model': {'revision': 'abc'}}
        context = export_contracts([spec])
        self.assertEqual(context, export_contracts([spec]))
        self.assertEqual(context['primitives'][0], spec)
        self.assertEqual(len(context['sha256']), 64)
        plan = {'steps': [{'step_id': 's', 'action': spec['id']}]}
        locked = lock_plan(plan, [spec])
        self.assertNotIn('requires', plan['steps'][0])
        self.assertEqual(locked['steps'][0]['requires']['contract'], spec)
        after = copy.deepcopy(spec)
        after['request_schema'] = {'type': 'object'}
        self.assertFalse(compare_contracts(spec, after)['compatible'])
        self.assertIn('version-not-incremented', [i['code'] for i in compare_contracts(spec, after)['issues']])
        with self.assertRaises(ValueError):
            export_contracts([spec, spec])

    def test_multiple_releases_export_and_lock_without_overwriting(self):
        newer = dict(BASE, version='2.0.0')
        snapshot = export_contracts([BASE, newer])
        self.assertEqual(len(snapshot['primitives']), 2)
        plan = {'steps': [{'step_id': 'old', 'action': BASE['id'] + '@1.0.0'},
                          {'step_id': 'new', 'action': BASE['id'], 'requires': {'version': '2.0.0'}}]}
        locked = lock_plan(plan, [BASE, newer])
        self.assertEqual([s['requires']['version'] for s in locked['steps']], ['1.0.0', '2.0.0'])
        with self.assertRaisesRegex(ValueError, 'ambiguous'):
            lock_plan({'steps': [{'step_id': 'x', 'action': BASE['id']}]}, [BASE, newer])
        with self.assertRaises(RuntimeError):
            require_valid_spec(BASE, BASE['id'] + '@2.0.0')

    def test_permissions_and_typos_do_not_silently_pass(self):
        for extra in ({'permissions': {'network': False}}, {'request_schmea': {}}, {'sandbox': 'restricted'}):
            with self.assertRaises(RuntimeError):
                require_valid_spec(dict(BASE, **extra))
        with self.assertRaises(RuntimeError):
            require_valid_spec(dict(BASE, extensions={'permission': False}))

    def test_nested_success_result_is_checked_without_default_mutation(self):
        spec = dict(BASE, result_channels=[dict(name='pose', type='object', schema={
            'type': 'object', 'properties': {'x': {'type': 'number', 'minimum': 0, 'maximum': 1}},
            'required': ['x'], 'additionalProperties': False})])
        primitive = type('Primitive', (), {'__r2r_spec__': spec})()
        validate_result_channels(primitive, {'pose': {'x': .5}})
        for result in ({'pose': {'x': 2}}, {'pose': {}}, {'pose': {'x': .5, 'typo': True}}):
            with self.assertRaises(ValueError):
                validate_result_channels(primitive, result)

    def test_lock_generation_covers_services_groups_foreach_and_milestone(self):
        evaluator = dict(BASE, id='R2R.Test.Evaluator')
        plan = {'services': {'model': {'primitive': BASE['id']},
                             'flow': {'steps': [{'step_id': 'inside', 'action': BASE['id']}]}},
                'steps': [{'step_id': 'group', 'steps': [{'step_id': 'leaf', 'action': BASE['id']}]},
                          {'step_id': 'repeat', 'foreach': {'steps': [{'step_id': 'item', 'action': BASE['id']}]}},
                          {'step_id': 'watch', 'action': 'R2R.Control.Barrier'},
                          {'step_id': 'verify', 'action': BASE['id'], 'milestone': {'evaluator': {'primitive': evaluator['id']}}}]}
        locked = lock_plan(plan, [BASE, evaluator])
        self.assertEqual(locked['services']['model']['requires']['version'], BASE['version'])
        self.assertIn('requires', locked['services']['flow']['steps'][0])
        self.assertIn('requires', locked['steps'][0]['steps'][0])
        self.assertIn('requires', locked['steps'][1]['foreach']['steps'][0])
        self.assertNotIn('requires', locked['steps'][2])
        self.assertEqual(locked['steps'][3]['milestone']['evaluator']['requires']['contract']['id'], evaluator['id'])
        self.assertNotIn('requires', plan['services']['model'])

    def test_live_export_filters_catalog_bookkeeping_without_new_author_fields(self):
        from r2r import CapabilityClient
        client = CapabilityClient()
        client.call = Mock(return_value={'primitives': [dict(BASE, resolved=True, script_path='/private/primitive.py', is_final=True)],
                                         'message_types': []})
        snapshot = client.export()
        self.assertEqual(snapshot['primitives'], [BASE])
        client.call.assert_called_once_with('list_primitives', {'warm': True, 'include_types': True})
        for extra in ({'resolved': False}, {'spec_declared': False}, {'resolve_error': 'import failed'}):
            with self.assertRaises(ValueError):
                export_contracts([dict(BASE, **extra)])

    def test_live_lock_does_not_import_unrelated_catalog_entries(self):
        from r2r import CapabilityClient
        client = CapabilityClient()
        plan = {'steps': [{'step_id': 'work', 'action': BASE['id']}]}
        def call(command, params):
            if command == 'task_get':
                return {'task': {'plan': plan}}
            self.assertEqual(command, 'describe_primitive')
            self.assertEqual(params, {'primitive_id': BASE['id']})
            return dict(BASE, is_final=True)
        client.call = Mock(side_effect=call)
        locked = client.lock('existing-yaml-task')
        self.assertIn('requires', locked['steps'][0])
        self.assertNotIn('requires', plan['steps'][0])
        self.assertEqual(client.call.call_count, 2)

    def test_normalization_copies_unknown_payloads_and_rejects_missing_output_defaults(self):
        value = {'payload': [{'x': 1}]}
        result = normalize_value(value, {'type': 'object'})
        result['payload'][0]['x'] = 2
        self.assertEqual(value['payload'][0]['x'], 1)
        schema = {'type': 'object', 'properties': {'x': {'type': 'number', 'default': 1}}, 'required': ['x']}
        self.assertEqual(normalize_value({}, schema), {'x': 1})
        primitive = type('Primitive', (), {'__r2r_spec__': dict(BASE, result_channels=[
            {'name': 'pose', 'type': 'object', 'schema': schema}])})()
        with self.assertRaises(ValueError):
            validate_result_channels(primitive, {'pose': {}})

    def test_offline_lint_uses_snapshot_without_importing_primitive_code(self):
        build = Path(os.environ.get('R2R_TEST_BUILD', ROOT / 'build-e2e')).resolve()
        spec = dict(BASE, args=[{'name': 'count', 'type': 'int', 'required': True}])
        snapshot = export_contracts([spec])
        with tempfile.TemporaryDirectory(prefix='r2r-offline-contracts-') as tmp:
            directory = Path(tmp)
            context = directory / 'context.json'
            context.write_text(json.dumps(snapshot))
            tasks = directory / 'tasks.json'
            plan = {'id': 'offline', 'steps': [{'step_id': 'count', 'action': BASE['id'], 'params': {'count': 1}}]}
            def lint():
                tasks.write_text(json.dumps({'tasks': [plan]}))
                result = subprocess.run([str(build / 'bin/r2r_cli'), 'lint', '--contracts', str(context),
                                         '--tasks', str(tasks), '--json'], capture_output=True, text=True, timeout=15)
                return result, json.loads(result.stdout)
            result, data = lint()
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            self.assertEqual(data['contract_source'], 'snapshot')
            plan['steps'][0]['params']['count'] = 'bad'
            result, data = lint()
            self.assertEqual(result.returncode, 1)
            self.assertIn('arg-type-mismatch', [issue['code'] for issue in data['issues']])
            snapshot['primitives'].append(spec)
            context.write_text(json.dumps(snapshot))
            result, data = lint()
            self.assertEqual(result.returncode, 1)
            self.assertIn('invalid-contracts-snapshot', [issue['code'] for issue in data['issues']])


if __name__ == '__main__':
    unittest.main()
