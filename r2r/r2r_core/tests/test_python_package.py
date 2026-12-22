"""Single-file/package distribution parity without importing application dependencies."""
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CLI = Path(os.environ.get('R2R_TEST_CLI', ROOT / 'build-e2e/bin/r2r_cli'))
sys.path.insert(0, str(ROOT / 'r2r_core/python_runtime'))
import r2r_package_tool as tool

ID = 'R2R.Test.Single__demo'
MODULE = ID.replace('.', '_')
SOURCE = '''import r2r
import nonexistent_model_backend
raise RuntimeError("must not execute while packaging")
VERSION = "1.2.3"
SPEC = {"summary": "测试", "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "request_schema": {"type": "object", "properties": {"text": {"type": "string"}}},
        "config_schema": {"type": "object", "properties": {"weights": {"type": "string"}}},
        "result_channels": [{"name": "text", "type": "string"}]}
@r2r.primitive(name="R2R.Test.Single__demo", version=VERSION, author="demo", spec=SPEC)
class Single(r2r.R2RPrimitiveBase):
    def setup(self): pass
    def serve(self, request, context): return {"text": request.get("text", "")}
    def arbitrate(self, event, context): return {"kind": "unhandled"}
'''

class PythonPackageTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='r2r-package-tests-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.source = self.root / (MODULE + '.py')
        self.source.write_text(SOURCE)
        self.dest = self.root / 'installed'

    def cli(self, *args, success=True):
        result = subprocess.run([str(CLI), *map(str, args)], cwd=self.root,
                                capture_output=True, text=True, timeout=30)
        if success:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def pack(self):
        archive = self.root / 'single.tar.gz'
        self.cli('pack', self.source, '--out', archive)
        return archive

    def test_function_declaration_packs_without_importing_dependencies(self):
        declaration = SOURCE[:SOURCE.index('class Single')].replace(
            '@r2r.primitive(', '@r2r.primitive(request_handler=True,')
        self.source.write_text(declaration +
            'def format_text(text: str, *, context=None):\n'
            '    return {"text": text}\n')
        self.pack()
        self.cli('install', self.source, '--dir', self.dest)
        self.assertFalse((self.root / '__pycache__').exists())
        installed = self.dest / MODULE / '__init__.py'
        self.assertEqual(tool.declarations(installed)[0]['request_schema'],
                         tool.declarations(self.source)[0]['request_schema'])

    def test_invalid_function_mode_cannot_be_packaged(self):
        declaration = SOURCE[:SOURCE.index('class Single')]
        function = 'def format_text(text):\n    return {"text": text}\n'
        for mode in ('"yes"', 'True'):
            source = declaration.replace('@r2r.primitive(', '@r2r.primitive(request_handler=' + mode + ',')
            if mode == 'True':
                source = source.replace('"summary": "测试"', '"summary": "测试", "supports_service": False')
            self.source.write_text(source + function)
            archive = self.root / 'invalid-function.tar.gz'
            self.cli('pack', self.source, '--out', archive, success=False)
            self.assertFalse(archive.exists())

    def test_file_archive_install_and_id_resolution(self):
        before = self.source.read_bytes()
        archive = self.pack()
        self.cli('pack', ID, '--dir', self.root, '--out', self.root / 'by-id.tar.gz')
        self.assertEqual(self.source.read_bytes(), before)
        self.assertFalse((self.root / '__pycache__').exists())
        with tarfile.open(archive) as tar:
            self.assertEqual(tar.extractfile(MODULE + '/__init__.py').read(), before)
            self.assertIn(MODULE + '/r2r_package.yaml', tar.getnames())
        self.cli('install', archive, '--dir', self.dest)
        self.assertEqual((self.dest / MODULE / '__init__.py').read_bytes(), before)
        self.assertFalse((self.dest / (MODULE + '.py')).exists())
        self.assertIn('request_schema', (self.dest / MODULE / 'r2r_package.yaml').read_text())
        # Repacking an installed single-file primitive is the ordinary directory path.
        self.cli('pack', self.dest / MODULE, '--out', self.root / 'repacked.tar.gz')
        self.cli('install', self.source, '--dir', self.root / 'direct')

    def test_different_versions_install_together_without_force(self):
        self.cli('pack', self.source)
        self.assertTrue((self.root / (MODULE + '@1.2.3.tar.gz')).is_file())
        self.cli('install', self.source, '--dir', self.dest)
        original = (self.dest / MODULE / '__init__.py').read_bytes()
        self.source.write_text(SOURCE.replace('VERSION = "1.2.3"', 'VERSION = "2.0.0"'))
        self.cli('install', self.source, '--dir', self.dest)
        release = self.dest / (MODULE + '@2.0.0')
        self.assertTrue((release / '__init__.py').is_file())
        self.assertEqual((self.dest / MODULE / '__init__.py').read_bytes(), original)
        self.cli('install', self.source, '--dir', self.dest, success=False)
        self.cli('install', self.source, '--dir', self.dest, '--force')
        self.assertEqual((self.dest / MODULE / '__init__.py').read_bytes(), original)
        archive = self.root / 'release.tar.gz'
        self.cli('pack', ID + '@2.0.0', '--dir', self.dest, '--out', archive)
        self.cli('install', archive, '--dir', self.root / 'clean')
        self.assertTrue((self.root / 'clean' / (MODULE + '@2.0.0') / '__init__.py').is_file())
        self.assertFalse((self.root / 'clean' / (MODULE + '@2.0.0@2.0.0')).exists())
        self.cli('install', self.source, '--dir', self.root / 'clean', success=False)
        self.cli('install', self.source, '--dir', self.root / 'clean', '--force')
        self.assertFalse((self.root / 'clean' / MODULE).exists())

    def test_versioned_modules_keep_relative_imports_and_separate_instances(self):
        from primitive_instance_pool import PrimitiveInstancePool
        ident = 'R2R.Test.Isolated'
        stem = ident.replace('.', '_')
        self.dest.mkdir()
        for version, value in [('1.0.0', 1), ('2.0.0', 2)]:
            package = self.dest / (stem + '@' + version)
            package.mkdir()
            (package / 'helper.py').write_text('VALUE = ' + str(value) + '\n')
            spec = dict(id=ident, version=version, author='tests', lang='python', summary='',
                        args=[], inputs=[], outputs=[], waits=[], emits=[])
            (package / '__init__.py').write_text('from .helper import VALUE\nclass UserPrimitive:\n'
                + '    __r2r_spec__ = ' + repr(spec) + '\n    value = VALUE\n')
        sys.path.insert(0, str(self.dest))
        self.addCleanup(lambda: sys.path.remove(str(self.dest)))
        pool = PrimitiveInstancePool()
        a = pool.get_or_create(ident + '@1.0.0', {})
        b = pool.get_or_create(ident + '@2.0.0', {})
        self.assertEqual((a.instance.value, b.instance.value), (1, 2))
        self.assertIs(pool.get_or_create(ident + '@1.0.0', {}), a)
        self.assertIsNot(a, b)
        with self.assertRaises((ImportError, RuntimeError, ValueError)):
            pool.get_or_create(ident + '@3.0.0', {})
        with self.assertRaises(ValueError):
            pool.get_or_create(ident + '@../../escape', {})

    def test_force_transitions_and_invalid_update_preserves_old_source(self):
        self.dest.mkdir()
        old = self.dest / (MODULE + '.py')
        old.write_text('# installed file\n')
        archive = self.pack()
        self.cli('install', archive, '--dir', self.dest, success=False)
        self.assertEqual(old.read_text(), '# installed file\n')
        self.cli('install', archive, '--dir', self.dest, '--force')
        self.assertFalse(old.exists())
        installed = self.dest / MODULE / '__init__.py'
        before = installed.read_bytes()
        self.source.write_text(SOURCE.replace('version=VERSION', 'version=""'))
        self.cli('install', self.source, '--dir', self.dest, '--force', success=False)
        self.assertEqual(installed.read_bytes(), before)

    def test_invalid_spec_identity_and_syntax(self):
        for source in [SOURCE.replace('author="demo"', 'author=""'),
                       SOURCE.replace('R2R.Test.Single__demo', 'R2R.Test.Other__demo'),
                       SOURCE.replace('"args": []', '"args": "wrong"'),
                       SOURCE + '\ndef invalid(:\n',
                       'from .helper import value\n' + SOURCE]:
            self.source.write_text(source)
            archive = self.root / 'invalid.tar.gz'
            self.cli('pack', self.source, '--out', archive, success=False)
            self.assertFalse(archive.exists())

    def test_source_and_package_conflicts(self):
        package = self.root / MODULE
        package.mkdir()
        (package / '__init__.py').write_text(SOURCE)
        self.cli('pack', ID, '--dir', self.root, success=False)
        self.cli('new', 'primitive', ID, '--author', 'demo', '--package', '--dir', self.root, '--force', success=False)
        self.assertEqual(self.source.read_text(), SOURCE)

    def test_package_modules_and_assets(self):
        package = self.root / MODULE
        package.mkdir()
        (package / '__init__.py').write_text('from .primitive import Single as UserPrimitive\n')
        (package / 'primitive.py').write_text(SOURCE)
        (package / 'helper.py').write_text('VALUE = 42\n')
        (package / 'resource.json').write_text('{"calibration": 42}\n')
        (package / 'r2r_package.yaml').write_text(f'id: {ID}\nassets: [resource.json]\n')
        archive = self.root / 'package.tar.gz'
        self.cli('pack', package, '--out', archive)
        self.cli('install', archive, '--dir', self.dest)
        self.assertTrue((self.dest / MODULE / 'helper.py').is_file())
        (package / 'helper.py').write_text('def invalid(:\n')
        self.cli('pack', package, '--out', archive, success=False)
        (package / 'helper.py').write_text('VALUE = 42\n')
        (package / 'resource.json').unlink()
        self.cli('pack', package, '--out', archive, success=False)

    def test_archive_paths_cannot_overwrite_source(self):
        before = self.source.read_bytes()
        child = self.root / 'child'
        child.mkdir()
        self.cli('pack', self.source, '--out', child / '..' / self.source.name, success=False)
        self.assertEqual(self.source.read_bytes(), before)
        package = self.root / MODULE
        package.mkdir()
        (package / '__init__.py').write_text(SOURCE)
        alias = self.root / 'alias'
        alias.symlink_to(package, target_is_directory=True)
        self.cli('pack', package, '--out', alias / 'nested.tar.gz', success=False)
        self.assertFalse((package / 'nested.tar.gz').exists())

    def test_manifest_mismatch_does_not_replace_installed_package(self):
        archive = self.pack()
        self.cli('install', archive, '--dir', self.dest)
        installed = self.dest / MODULE / '__init__.py'
        before = installed.read_bytes()
        package = self.root / MODULE
        package.mkdir()
        (package / '__init__.py').write_text(SOURCE)
        (package / 'r2r_package.yaml').write_text('id: R2R.Test.Other__demo\n')
        invalid = self.root / 'mismatch.tar.gz'
        with tarfile.open(invalid, 'w:gz') as tar:
            tar.add(package, arcname=MODULE)
        self.cli('install', invalid, '--dir', self.dest, '--force', success=False)
        self.assertEqual(installed.read_bytes(), before)

    def test_links_and_special_entries_are_rejected(self):
        package = self.root / MODULE
        package.mkdir()
        (package / '__init__.py').write_text(SOURCE)
        (package / 'link').symlink_to(self.source)
        self.cli('pack', package, success=False)
        for name, kind in [('../outside.py', tarfile.REGTYPE),
                           (MODULE + '/link', tarfile.SYMTYPE),
                           (MODULE + '/fifo', tarfile.FIFOTYPE)]:
            archive = self.root / 'unsafe.tar.gz'
            with tarfile.open(archive, 'w:gz') as tar:
                entry = tarfile.TarInfo(name)
                entry.type = kind
                if kind == tarfile.SYMTYPE: entry.linkname = '../outside'
                tar.addfile(entry, io.BytesIO(b''))
            self.cli('install', archive, '--dir', self.dest, '--force', success=False)
        self.assertFalse((self.root / 'outside.py').exists())

    def test_checksum_and_duplicate_members(self):
        archive = self.pack()
        Path(str(archive) + '.sha256').write_text('0' * 64 + '  single.tar.gz\n')
        self.cli('install', archive, '--dir', self.dest, success=False)
        duplicate = self.root / 'duplicate.tar.gz'
        with tarfile.open(duplicate, 'w:gz') as tar:
            for _ in range(2):
                entry = tarfile.TarInfo(MODULE + '/__init__.py')
                entry.size = len(SOURCE.encode())
                tar.addfile(entry, io.BytesIO(SOURCE.encode()))
        self.cli('install', duplicate, '--dir', self.dest, success=False)

    def test_installed_entry_keeps_optional_service_and_arbitration_interfaces(self):
        self.source.write_text(SOURCE.replace('import nonexistent_model_backend\n', '')
                                    .replace('raise RuntimeError("must not execute while packaging")\n', ''))
        self.cli('install', self.source, '--dir', self.dest)
        script = """
import importlib, sys
sys.path[:0] = sys.argv[1:]
module = importlib.import_module('R2R_Test_Single__demo')
spec = module.UserPrimitive.__r2r_spec__
assert spec['supports_service'] is True
assert spec['supports_arbitration'] is True
assert 'weights' in spec['config_schema']['properties']
assert spec['request_schema']['properties']['text']['type'] == 'string'
"""
        result = subprocess.run([sys.executable, '-c', script, str(self.dest),
                                 str(ROOT / 'r2r_core/python_runtime')], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_legacy_function_and_stream_declarations_are_preserved(self):
        function_source = SOURCE[:SOURCE.index('class Single')] + 'def single(text=""):\n    return text\n'
        self.source.write_text(function_source)
        self.cli('install', self.pack(), '--dir', self.dest)
        self.source.write_text(SOURCE.replace('spec=SPEC)', 'spec=SPEC, stream_inputs=[{"id": "frame", "type": "image"}])'))
        stage = self.root / 'stream-stage'
        tool.prepare(self.source, stage)
        spec = json.loads((stage / 'description.json').read_text())['spec']
        self.assertEqual(spec['stream_inputs'], [{"id": "frame", "type": "image"}])
        self.source.write_text(SOURCE.replace('@r2r.primitive', 'SPEC = build_spec()\n@r2r.primitive'))
        self.cli('pack', self.source, success=False)

    def test_shared_declaration_contract_is_preserved(self):
        stage = self.root / 'stage'
        tool.prepare(self.source, stage)
        spec = json.loads((stage / 'description.json').read_text())['spec']
        self.assertEqual(spec['version'], '1.2.3')
        self.assertEqual(spec['author'], 'demo')
        for key in ('request_schema', 'config_schema', 'result_channels'):
            self.assertIn(key, spec)

if __name__ == '__main__':
    unittest.main()
