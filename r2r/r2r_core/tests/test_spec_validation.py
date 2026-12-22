#!/usr/bin/env python3
"""One acceptance corpus across C++, Python, CLI and standalone SDK CMake."""
import copy
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
RUNTIME = ROOT / 'r2r_core/python_runtime'
sys.path.insert(0, str(RUNTIME))
# Import without the package's optional Worker/data dependencies.
module_spec = importlib.util.spec_from_file_location('spec_validation', RUNTIME/'r2r/spec_validation.py')
validation = importlib.util.module_from_spec(module_spec)
module_spec.loader.exec_module(validation)
BUILD = Path(os.environ['R2R_TEST_BUILD'])
BASE = dict(id='R2R.Test.Contract', lang='python', version='1.0.0', author='R2R Team',
            summary='', args=[], inputs=[], outputs=[], waits=[], emits=[])
VALID_IDS = ['R2R.Test', 'R2R.Test.Echo', 'R2R.Test.Echo__acme', 'R2R.Test.Echo__123', 'R2R.X1.Y2__Acme9']
INVALID_IDS = ['', 'Other.Test', 'R2R', 'R2R..Test', 'R2R.Test.', 'R2R.1Test', 'R2R.Test.Bad_Name',
               'R2R.Test.Echo__', 'R2R.Test.Echo__a_b', 'R2R.Test.Echo__a__b',
               'R2R.Test.Echo__a.b', 'R2R.Test.Écho', 'R2R.Test.Echo\n']


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=30, **kwargs)


class ContractTests(unittest.TestCase):
    def test_decorator_rejects_invalid_models(self):
        import r2r
        for models in ([{}], [{"product": "G1"}], {"vender": "Acme"}, ["Acme/R1", {}], "Acme/"):
            with self.subTest(models=models), self.assertRaises(ValueError):
                r2r.primitive("R2R.Test.Model", version="1.0.0", author="tests", compatible=models)(type("Model", (), {}))
        with self.assertRaises(ValueError):
            r2r.primitive("R2R.Test.Null", version="1.0.0", author="tests", spec={"compatible": None})(type("Model", (), {}))

    def test_scheduling_rejects_nonfinite_python_numbers(self):
        for field in ('deadline_ms', 'target_miss_rate'):
            for number in (10**1000, float('nan'), float('inf'), float('-inf')):
                with self.subTest(field=field, number=str(number)[:30]):
                    errors=validation.validate_spec(dict(BASE, scheduling={field:number}))
                    self.assertIn('scheduling.'+field+': must be a finite number', errors)

    def test_shared_acceptance_corpus(self):
        cases = []

        def add(name, valid, patch=None, missing=None):
            spec = copy.deepcopy(BASE)
            if patch:
                spec.update(copy.deepcopy(patch))
            if missing:
                spec.pop(missing)
            cases.append((name, valid, spec))

        for ident in VALID_IDS:
            add(ident, True, {'id': ident})
        for ident in INVALID_IDS:
            add(repr(ident), False, {'id': ident})
        for key in BASE:
            add('missing '+key, False, missing=key)
        for key in ('version', 'author'):
            for value in (None, '', ' \t\n', '\u3000', '\u00a0\u2003\u202f', '\x1c\x1f', 1, [], False):
                add(key+repr(value), False, {key: value})
        add('Unicode author', True, {'author': '作者 团队'})
        for field in ('args', 'inputs', 'outputs', 'waits', 'emits'):
            for value in (None, {}, '', 42, ['port'], [{}], [{'name': ''}], [{'name': 'a'}, {'name': 'a'}]):
                add(field+repr(value), False, {field: value})
            add(field+' summary type', False, {field: [{'name': 'a', 'summary': 1}]})
            add(field+' required type', False, {field: [{'name': 'a', 'required': 'yes'}]})
            port_type = {'type': 'r2r_msgs/msg/Bytes'} if field in ('inputs', 'outputs') else {}
            add(field+' valid', True, {field: [{'name': 'a', 'summary': '', 'required': False, **port_type}]})
        for field in ('inputs', 'outputs', 'waits', 'emits'):
            port_type = {'type': 'r2r_msgs/msg/Bytes'} if field in ('inputs', 'outputs') else {}
            add(field+' numeric legacy', True, {field: [{'name': '0', **port_type}]})
        for field in ('waits', 'emits'):
            add(field+' wildcard', True, {field: [{'name': '*'}]})
        for field in ('args', 'inputs', 'outputs'):
            add(field+' wildcard forbidden', False, {field: [{'name': '*'}]})
        for field, value in [('summary', None), ('summary', []), ('lang', 'rust'), ('lang', []),
                             ('resident', 0), ('supports_service', 1), ('environment', None), ('node_requirements', []),
                             ('compatible', False), ('spec_declared', 1), ('operation_protocol', False)]:
            add(field+repr(value), False, {field: value})
        for models in ([], 'Acme/Robot', {'vendor': 'Acme'},
                       ['Acme/Robot', {'vendor': 'Other', 'product': 'R1'}]):
            add('compatible '+repr(models), True, {'compatible': models})
        for models in (None, {}, '', [1], {'vendor': 1}, [{'vendor': 'Acme', 'product': False}],
                       [{'product': 'G1'}], [{}], {'vender': 'Acme', 'product': 'R1'},
                       ['Acme/Robot', {}], 'Acme/', '/Robot', 'Acme/R1/extra', ' Acme',
                       {'vendor': 'Acme', 'product': '   '}, {'vendor': 'Acme', 'extra': 'x'}):
            add('bad compatible '+repr(models), False, {'compatible': models})
        add('scheduling empty', True, {'scheduling': {}})
        add('scheduling full', True, {'scheduling': {
            'routing_mode': 'affinity', 'priority_class': 'high', 'preemptible': False,
            'stateful_handoff': True, 'handoff_fallback': 'pause_resume',
            'min_replicas': 1, 'max_replicas': 3, 'deadline_ms': 100, 'target_miss_rate': .02}})
        add('scheduled stream processing', True, {'scheduling': {'replica_safe': True, 'stream': {
            'input_mode': 'partitioned', 'output_mode': 'ordered', 'partition_key': 'json.sample_id',
            'processing': 'one_to_many', 'queue_capacity': 32}}})
        add('adaptive ordered stream pacing', True, {'scheduling': {'replica_safe': True, 'stream': {
            'input_mode': 'partitioned', 'output_mode': 'ordered', 'partition_key': 'json.sample_id',
            'output_pacing': 'adaptive'}}})
        add('adaptive pacing requires ordered output', False, {'scheduling': {'replica_safe': True, 'stream': {
            'input_mode': 'partitioned', 'output_mode': 'latest', 'partition_key': 'json.sample_id',
            'output_pacing': 'adaptive'}}})
        add('invalid stream pacing', False, {'scheduling': {'replica_safe': True, 'stream': {
            'input_mode': 'partitioned', 'output_mode': 'ordered', 'partition_key': 'json.sample_id',
            'output_pacing': 'burst'}}})
        add('adaptive pacing requires partitioned input', False, {'scheduling': {'replica_safe': True, 'stream': {
            'input_mode': 'broadcast', 'output_mode': 'ordered', 'output_pacing': 'adaptive'}}})
        add('stream processing requires partitioned input', False, {'scheduling': {'replica_safe': True, 'stream': {
            'input_mode': 'broadcast', 'output_mode': 'ordered', 'partition_key': 'json.sample_id',
            'processing': 'one_to_one'}}})
        add('invalid stream processing', False, {'scheduling': {'replica_safe': True, 'stream': {
            'input_mode': 'partitioned', 'output_mode': 'ordered', 'partition_key': 'json.sample_id',
            'processing': 'many_to_many'}}})
        for field, choices in {'routing_mode': ('pool','affinity'),
                               'priority_class': ('low','normal','high','critical'),
                               'handoff_fallback': ('none','pause_resume')}.items():
            for value in choices:
                add('scheduling '+field+str(value), True, {'scheduling': {field:value}})
            for value in ('invalid', None, True, [], {}):
                add('bad scheduling '+field+repr(value), False, {'scheduling': {field:value}})
        for value in (None, [], 'pool', True):
            add('bad scheduling object '+repr(value), False, {'scheduling':value})
        for field in ('preemptible','stateful_handoff','replica_safe'):
            for value in (None, 0, 1, 'true'):
                add('bad scheduling '+field+repr(value), False, {'scheduling':{field:value}})
        for field in ('min_replicas','max_replicas'):
            for value in (None, 0, -1, 1.5, True, '2', 1000001, 2**64-1):
                add('bad scheduling '+field+repr(value), False, {'scheduling':{field:value}})
        for value in ({'min_replicas':4}, {'min_replicas':2,'max_replicas':1},
                      {'deadline_ms':0}, {'deadline_ms':-1}, {'deadline_ms':True},
                      {'target_miss_rate':-0.1}, {'target_miss_rate':1.1},
                      {'target_miss_rate':True}, {'stateful_handoff':True}, {'routing_mod':'pool'}):
            add('bad scheduling relation '+repr(value), False, {'scheduling':value})
        for field in ('ram_mb','vram_mb'):
            for value in (0,1,1.5,1e9):
                add('replica memory '+field+str(value),True,{'scheduling':{field:value}})
            for value in (-1,True,None,'1',1e10):
                add('bad replica memory '+field+str(value),False,{'scheduling':{field:value}})
        for value in ('',None,True,'a'*129):
            add('bad state format '+str(value),False,{'scheduling':{'state_format':value}})
        for value in (0,99,3600001,True,1.5,'100'):
            add('bad idle timeout '+str(value),False,{'scheduling':{'idle_timeout_ms':value}})
        add('mergeable replicas',True,{'scheduling':{'replica_safe':True,'stateful_handoff':True,
            'state_model':'mergeable','state_format':'counter.v1','routing_mode':'pool'}})
        add('stateful replicas missing format',False,{'scheduling':{'replica_safe':True,
            'stateful_handoff':True,'routing_mode':'affinity'}})
        for cost in (-1, 1.1, True, '0.5', None):
            add('cost '+repr(cost), False, {'cost': cost})
        for cost in (0, 1, 0.5):
            add('cost '+repr(cost), True, {'cost': cost})
        add('supports service', True, {'supports_service': True})
        add('result channels', True, {'result_channels': [
            {'name': 'front_image', 'type': 'object'},
            {'name': 'optional_debug', 'type': 'string', 'required': False}]})
        for typ in ('any', 'string', 'int', 'integer', 'float', 'number', 'bool', 'boolean',
                    'array', 'list', 'object', 'dict', 'null'):
            add('result channel type ' + typ, True, {'result_channels': [{'name': 'value', 'type': typ}]})
        for channels in (None, {}, [{'name': 'bad-name'}], [{'name': 'x'}, {'name': 'x'}],
                         [{'name': 'x', 'type': 'unknown'}], [{'name': 'x', 'required': 1}]):
            add('invalid result channels '+repr(channels), False, {'result_channels': channels})
        for typ, good, bad in [('string', 'hello', 1), ('int', 1, True), ('integer', 1, 1.5),
                               ('float', 1, True), ('number', 1.5, '1'), ('bool', True, 1),
                               ('boolean', False, 'false'), ('array', [], {}), ('list', [], ''),
                               ('object', {}, []), ('dict', {}, 1), ('any', {'a': 1}, None)]:
            add(typ+' default', True, {'args': [{'name': '_arg', 'type': typ, 'default': good}]})
            if typ != 'any':
                add(typ+' bad default', False, {'args': [{'name': 'arg', 'type': typ, 'default': bad}]})
        for typ in ('unknown', None, 1, []):
            add('bad type '+repr(typ), False, {'args': [{'name': 'arg', 'type': typ}]})
        add('nullable default', True, {'args': [{'name': 'arg', 'type': 'string', 'default': None}]})
        add('bad arg name', False, {'args': [{'name': '1arg'}]})
        add('bad enum', False, {'args': [{'name': 'arg', 'enum': {}}]})
        for field in ('inputs', 'outputs'):
            for method in ('stream', 'rpc'):
                add(field+method, True, {field: [{'name': 'port', 'method': method, 'type': 'bytes'}]})
            for method in ('unknown', None, 2, []):
                add(field+repr(method), False, {field: [{'name': 'port', 'type': 'bytes', 'method': method}]})
            add(field+' missing type', False, {field: [{'name': 'port'}]})
            for typ in ('', '  ', '\u3000', None, [], 1):
                add(field+' bad type '+repr(typ), False, {field: [{'name': 'port', 'type': typ}]})
        add('signals roundtrip', True, {'waits': [{'name': 'ready', 'timeout': 500}],
                                       'emits': [{'name': 'done', 'data': {'key': 'value'}}]})
        # Every shared declaration must produce the same verdict in both languages.
        cases = [(name+':'+lang, valid, dict(spec, **({'lang': lang} if spec.get('lang') == 'python' else {})))
                 for name, valid, spec in cases for lang in ('cpp', 'python')]
        request = {'type': 'object', 'additionalProperties': False,
                   'required': ['audio'], 'properties': {
                       'audio': {'type': 'object', 'required': ['samples'], 'properties': {
                           'samples': {'type': 'array', 'items': {'type': 'number'}}}},
                       'language': {'type': 'string', 'enum': ['zh', 'en'], 'default': 'zh',
                                    'title': '语言', 'description': '识别语言'}}}
        add('request contract roundtrip', True, {'request_schema': request})
        add('request arg collision', False, {'request_schema': request, 'args': [{'name': 'audio'}]})
        for bad in (None, [], {'type': 'array'}, {'type': 'object', 'minimum': 1},
                    {'type': 'object', 'properties': []}, {'type': 'object', 'required': ['missing']},
                    {'type': 'object', 'properties': {'__hidden': {}}},
                    {'type': 'object', 'properties': {'channel': {}}},
                    {'type': 'object', 'properties': {'bad-name': {}}},
                    {'type': 'object', 'properties': {'count': {'type': 'integer', 'default': True}}},
                    {'type': 'object', 'properties': {'choice': {'enum': [1], 'default': True}}},
                    {'type': 'object', 'properties': {'answer': {'enum': [{'v': 1}], 'default': {'v': True}}}},
                    {'type': 'object', 'properties': {'a': {}}, 'required': ['a', 'a']},
                    {'type': 'object', 'properties': {'x': {'description': 2}}}):
            add('invalid request '+repr(bad), False, {'request_schema': bad})
        config = {'type': 'object', 'additionalProperties': False, 'properties': {
            'device_name': {'type': 'string', 'default': 'usb:001'},
            'sample_rate': {'type': 'integer', 'enum': [16000, 48000], 'default': 16000}}}
        add('configuration contract roundtrip', True, {'config_schema': config})
        add('configuration argument collision', False, {'config_schema': config, 'args': [{'name': 'config'}]})
        add('configuration request collision', False, {'config_schema': config, 'request_schema': {
            'type': 'object', 'properties': {'config': {'type': 'object'}}}})
        for bad in (None, [], {'type': 'array'}, {'type': 'object', 'minimum': 1},
                    {'type': 'object', 'properties': {'rate': {'type': 'integer', 'default': True}}}):
            add('invalid configuration '+repr(bad), False, {'config_schema': bad})
        for bad in (None, [], {'type': 'object', 'properties': []}):
            add('configuration with invalid request '+repr(bad), False, {'config_schema': config, 'request_schema': bad})
        add('namespaced metadata', True, {'extensions': {'com.acme.model': {'revision': 'abc'}}})
        add('unsafe ignored permission', False, {'permissions': {'network': False}})
        add('unknown declaration typo', False, {'request_schmea': {}})
        add('semantic port', True, {'inputs': [{'name': 'pose', 'type': 'geometry_msgs/msg/Pose',
            'semantic': {'unit': 'm', 'frame': 'map', 'shape': [3], 'max_age_ms': 100, 'rate_hz': 30},
            'extensions': {'com.acme.note': 'sensor'}}]})
        add('unknown port permission', False, {'inputs': [{'name': 'pose', 'type': 'geometry_msgs/msg/Pose', 'permission': 'write'}]})
        add('execution contract', True, {'execution': {'side_effects': ['device-motion'], 'idempotent': False,
            'retry': 'never', 'cancellation': 'controller_confirmed'}})
        add('safe retry requires idempotence', False, {'execution': {'retry': 'safe'}})
        add('nested result', True, {'result_channels': [{'name': 'pose', 'type': 'object', 'schema': {
            'type': 'object', 'properties': {'x': {'type': 'number', 'minimum': -1, 'maximum': 1}},
            'required': ['x'], 'additionalProperties': False}}]})
        for key, value in [('minimum', 0), ('maximum', 1), ('exclusiveMinimum', 0), ('exclusiveMaximum', 1)]:
            add('numeric ' + key, True, {'request_schema': {'type': 'object', 'properties': {
                'speed': {'type': 'number', key: value}}}})
        add('string pattern', True, {'request_schema': {'type': 'object', 'properties': {
            'name': {'type': 'string', 'pattern': '^[A-Za-z0-9_-]{1,64}$', 'minLength': 1, 'maxLength': 64}}}})
        for pattern in ['(a+)+', '^.*$', '^[z-a]+$', '^[a-z]{3,1}$', '^[a-z]{9999999999}$']:
            add('unsupported pattern ' + pattern, False, {'request_schema': {'type': 'object', 'properties': {
                'name': {'type': 'string', 'pattern': pattern}}}})
        specs = [spec for _, _, spec in cases] + [None, [], 1, 'bad']
        proc = run(BUILD/'bin/spec_validation_probe', input=json.dumps(specs))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        results = json.loads(proc.stdout)
        for (name, valid, spec), result in zip(cases, results):
            with self.subTest(case=name):
                self.assertEqual(not validation.validate_spec(spec), valid)
                self.assertEqual(not result['errors'], valid, result['errors'])
                if name not in {'unsafe ignored permission', 'unknown declaration typo', 'unknown port permission', 'safe retry requires idempotence'} and not name.startswith('unsupported pattern'):
                    self.assertEqual(validation.validate_spec(spec), result['errors'])
                if valid:
                    self.assertEqual(validation.validate_spec(result['roundtrip']), [])
                    if 'scheduling' in spec:
                        self.assertEqual(result['roundtrip']['scheduling'], spec['scheduling'])
                    self.assertEqual(result['roundtrip']['waits'], spec['waits'])
                    if 'config_schema' in spec:
                        self.assertEqual(result['roundtrip']['config_schema'], spec['config_schema'])
                    self.assertEqual(result['roundtrip']['emits'], spec['emits'])
                    for field in ('execution', 'extensions', 'result_channels'):
                        if field in spec:
                            self.assertEqual(result['roundtrip'][field], spec[field])
                    for original, restored in zip(spec['inputs'], result['roundtrip']['inputs']):
                        for field in ('semantic', 'extensions'):
                            if field in original:
                                self.assertEqual(restored[field], original[field])
                    if 'request_schema' in spec:
                        self.assertEqual(result['roundtrip']['request_schema'], spec['request_schema'])
        for spec, result in zip(specs[-4:], results[-4:]):
            self.assertTrue(validation.validate_spec(spec))
            self.assertTrue(result['errors'])
        print(f'Validated {len(specs)} shared declarations')

    def test_cli_naming_and_metadata(self):
        cli = BUILD/'bin/r2r_cli'
        with tempfile.TemporaryDirectory(prefix='r2r-spec-cli-') as temp:
            root = Path(temp)
            for lang in ('cpp', 'python'):
                for ident in VALID_IDS + [i for i in INVALID_IDS if i]:
                    with self.subTest(lang=lang, ident=ident):
                        proc = run(cli, 'new', 'primitive', ident, '--lang', lang, '--dir', root/lang,
                                   '--version', '2.0.0', '--author', ident.split('__')[-1] if '__' in ident else 'Team9')
                        self.assertEqual(proc.returncode == 0, ident in VALID_IDS, proc.stdout+proc.stderr)
                for flag in ('--author', '--version'):
                    proc = run(cli, 'new', 'primitive', 'R2R.Test.InvalidMetadata', '--lang', lang,
                               '--dir', root/lang, flag, '\u3000 \t\n')
                    self.assertNotEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                proc = run(cli, 'new', 'primitive', 'R2R.Test.Wildcard', '--lang', lang,
                           '--dir', root/lang, '--author', 'acme', '--wait', '*:all signals', '--emit', '*:all signals')
                self.assertEqual(proc.returncode, 0, proc.stdout+proc.stderr)
            import yaml
            package = root/'cpp/R2R_Test_Echo__acme'
            manifest = yaml.safe_load((package/'r2r_package.yaml').read_text())
            self.assertEqual(manifest['author'], 'acme')
            self.assertEqual(manifest['version'], '2.0.0')
            self.assertEqual(manifest['waits'], [])
            self.assertEqual(manifest['emits'], [])
            proc = run(cli, 'new', 'primitive', 'R2R.Test.Signals__acme', '--lang', 'cpp',
                       '--dir', root/'cpp', '--wait', 'ready:ready signal', '--emit', 'done:done signal')
            self.assertEqual(proc.returncode, 0, proc.stdout+proc.stderr)
            signal_spec = yaml.safe_load((root/'cpp/R2R_Test_Signals__acme/r2r_package.yaml').read_text())
            self.assertEqual(signal_spec['waits'][0]['name'], 'ready')
            self.assertEqual(signal_spec['emits'][0]['name'], 'done')
            self.assertTrue(signal_spec['author'].strip())

    def test_cli_automatically_qualifies_author(self):
        import ast
        import yaml
        cli = BUILD/'bin/r2r_cli'
        with tempfile.TemporaryDirectory(prefix='r2r-author-cli-') as temp:
            root = Path(temp)
            for lang, package in (('python', False), ('python', True), ('cpp', True)):
                dest = root/(lang + ('-package' if package else '-file'))
                flags = ['--package'] if package else []
                proc = run(cli, 'new', 'primitive', 'R2R.Test.Author', '--lang', lang,
                           '--author', 'Acme9', '--dir', dest, *flags)
                self.assertEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                module = dest/'R2R_Test_Author__Acme9'
                if package:
                    manifest = yaml.safe_load((module/'r2r_package.yaml').read_text())
                    self.assertEqual(manifest['id'], 'R2R.Test.Author__Acme9')
                    self.assertEqual(manifest['author'], 'Acme9')
                if lang == 'python':
                    path = module/'primitive.py' if package else module.with_suffix('.py')
                    tree = ast.parse(path.read_text())
                    primitive = next(node for node in tree.body if isinstance(node, ast.ClassDef))
                    decorator = primitive.decorator_list[0]
                    metadata = {kw.arg: kw.value.value for kw in decorator.keywords
                                if kw.arg in ('name', 'author')}
                    self.assertEqual(metadata, {'name': 'R2R.Test.Author__Acme9', 'author': 'Acme9'})
                    self.assertEqual(primitive.name, 'R2R_Test_Author__Acme9')
                # Explicit full ID targets the same installation, without appending twice.
                proc = run(cli, '--locale', 'zh', 'new', 'primitive', 'R2R.Test.Author__Acme9', '--lang', lang,
                           '--author', 'Acme9', '--dir', dest, *flags)
                self.assertNotEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                self.assertIn('已存在' if lang == 'python' else 'already exists', proc.stdout+proc.stderr)

            for lang in ('python', 'cpp'):
                dest = root/(lang+'-defaults')
                # Use real local Git config: Ubuntu 20.04 Git predates GIT_CONFIG_COUNT.
                repo = root/(lang+'-git-project')
                env = {key: value for key, value in os.environ.items()
                       if not key.startswith('GIT_CONFIG_')}
                env.update(GIT_CONFIG_NOSYSTEM='1', GIT_CONFIG_GLOBAL=os.devnull)
                for command in [('git', 'init', '--quiet', str(repo)),
                                ('git', '-C', str(repo), 'config', 'user.name', 'default9')]:
                    proc = run(*command, env=env)
                    self.assertEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                for ident, author in [('R2R.Test.Default', 'default9'), ('R2R.Test.Explicit__123', '123')]:
                    proc = run(cli, 'new', 'primitive', ident, '--lang', lang, '--package',
                               '--dir', dest, env=env, cwd=repo)
                    self.assertEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                    expected = ident if '__' in ident else ident+'__'+author
                    manifest = yaml.safe_load((dest/expected.replace('.', '_')/'r2r_package.yaml').read_text())
                    self.assertEqual(manifest['id'], expected)
                    self.assertEqual(manifest['author'], author)
                # A display name cannot silently become a different author identifier.
                proc = run('git', '-C', repo, 'config', 'user.name', 'Team Name', env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                proc = run(cli, 'new', 'primitive', 'R2R.Test.BadDefault', '--lang', lang,
                           '--dir', dest, env=env, cwd=repo)
                self.assertNotEqual(proc.returncode, 0)
                self.assertIn('--author', proc.stdout+proc.stderr)

    def test_cli_rejects_invalid_author_without_writing(self):
        cli = BUILD/'bin/r2r_cli'
        with tempfile.TemporaryDirectory(prefix='r2r-author-invalid-') as temp:
            root = Path(temp)
            for lang in ('python', 'cpp'):
                dest = root/lang
                for author in ('', ' ', 'Team Name', ' acme', 'acme ', 'a_b', 'a-b', 'a.b',
                               '作者', 'é', 'a/b', 'a\\b', 'a\n', 'a\t', 'a\x7f'):
                    with self.subTest(lang=lang, author=repr(author)):
                        proc = run(cli, 'new', 'primitive', 'R2R.Test.InvalidAuthor', '--lang', lang,
                                   '--author', author, '--dir', dest)
                        self.assertNotEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                        self.assertIn('author', proc.stdout+proc.stderr)
                        self.assertFalse(dest.exists())
                for ident, author, flags in [('R2R.Test.Echo__acme', 'other', []),
                                              ('R2R.Test.Echo__acme', 'Acme', []),
                                              ('R2R.Test.Echo__acme', 'acme', ['--official'])]:
                    proc = run(cli, 'new', 'primitive', ident, '--lang', lang, '--author', author,
                               '--dir', dest, *flags)
                    self.assertNotEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                    self.assertFalse(dest.exists())

    def test_official_scaffold_keeps_display_author(self):
        import yaml
        cli = BUILD/'bin/r2r_cli'
        with tempfile.TemporaryDirectory(prefix='r2r-official-cli-') as temp:
            root = Path(temp)
            for lang in ('python', 'cpp'):
                author = 'R2R "开发" Team\\Lab'
                proc = run(cli, 'new', 'primitive', 'R2R.Test.Official', '--lang', lang, '--official',
                           '--author', author, '--package', '--dir', root/lang)
                self.assertEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                manifest = yaml.safe_load((root/lang/'R2R_Test_Official/r2r_package.yaml').read_text())
                self.assertEqual(manifest['id'], 'R2R.Test.Official')
                self.assertEqual(manifest['author'], author)

    def test_cmake_cannot_bypass_id_rule(self):
        with tempfile.TemporaryDirectory(prefix='r2r-spec-cmake-') as temp:
            root = Path(temp)
            (root/'primitive.cpp').write_text('#include <r2r/primitive.hpp>\n'
                'r2r::Json execute(r2r::Context&){return {}; }\nR2R_PRIMITIVE(execute)\n')
            (root/'CMakeLists.txt').write_text('cmake_minimum_required(VERSION 3.16)\n'
                'project(Test LANGUAGES CXX)\nfind_package(R2RPrimitiveSDK CONFIG REQUIRED)\n'
                'r2r_add_primitive(Test SOURCES primitive.cpp MANIFEST r2r_package.yaml)\n')
            for i, ident in enumerate(VALID_IDS + INVALID_IDS):
                with self.subTest(ident=ident):
                    (root/'r2r_package.yaml').write_text('id: '+json.dumps(ident)+'\n')
                    proc = run('/usr/bin/cmake', '-S', root, '-B', root/f'build{i}',
                               '-DCMAKE_PREFIX_PATH='+str(BUILD/'sdk'))
                    self.assertEqual(proc.returncode == 0, ident in VALID_IDS, proc.stdout+proc.stderr)

    def test_python_execution_validates_before_init(self):
        from r2r import primitive, R2RPrimitiveBase
        from primitive_instance_pool import PrimitiveInstancePool
        from unittest.mock import patch
        import types
        events = []

        @primitive(name='R2R.Test.Contract', version='1.0.0', author='tests', spec={
            'summary': '', 'args': [], 'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
        class Valid(R2RPrimitiveBase):
            def init(self, config):
                events.append('init')
                return {'success': True}

            def execute(self):
                return self.create_result(True, 'ok')

        pool = PrimitiveInstancePool()
        with patch.dict(sys.modules, {'R2R_Test_Contract': types.SimpleNamespace(UserPrimitive=Valid)}):
            Valid.__r2r_spec__['author'] = ' '
            with self.assertRaisesRegex(RuntimeError, 'author'):
                pool.get_or_create('R2R.Test.Contract')
            self.assertEqual(events, [])
            Valid.__r2r_spec__['author'] = 'tests'
            inst = pool.get_or_create('R2R.Test.Contract')
            self.assertEqual(events, ['init'])
            self.assertTrue(inst.execute({})['success'])
            pool.cleanup_all()
            Valid.__r2r_spec__['id'] = 'R2R.Test.Other'
            with self.assertRaisesRegex(RuntimeError, 'match requested'):
                pool.get_or_create('R2R.Test.Contract')


if __name__ == '__main__':
    unittest.main(verbosity=2)
