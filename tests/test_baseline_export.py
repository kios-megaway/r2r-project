"""Portable performance evidence retains measurements and rejects private paths."""
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('baseline_export', ROOT / 'r2r/tests/performance/export_baseline.py')
BASELINE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BASELINE)


class BaselineExport(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.workspace = self.root / 'workspace'
        self.source = self.root / 'private.json'
        self.output = self.root / 'public.json'

    def export(self, value):
        self.source.write_text(json.dumps(value))
        BASELINE.export(self.source, self.output, self.workspace)
        return json.loads(self.output.read_text())

    def test_paths_in_keys_commands_and_lists_are_portable(self):
        path = str(self.workspace)
        value = {path + '/bin/test': [path, f'cd "{path}"', {'command': path + '/probe --count 3'}],
                 'p95_us': 32.5, 'samples': 128, 'sha256': 'abc123'}
        result = self.export(value)
        self.assertEqual(result['${WORKSPACE}/bin/test'],
                         ['${WORKSPACE}', 'cd "${WORKSPACE}"', {'command': '${WORKSPACE}/probe --count 3'}])
        self.assertEqual(result['p95_us'], value['p95_us'])
        self.assertEqual(result['samples'], value['samples'])
        self.assertEqual(result['sha256'], value['sha256'])

    def test_similarly_named_sibling_is_preserved(self):
        self.workspace = Path('/opt/r2r-workspace')
        sibling = str(self.workspace) + '-other/bin'
        self.assertEqual(self.export([sibling]), [sibling])

    def test_personal_sibling_is_rejected(self):
        self.workspace = Path('/home') / 'developer/workspace'
        with self.assertRaises(ValueError):
            self.export([str(self.workspace) + '-other/bin'])
        self.assertFalse(self.output.exists())

    def test_other_personal_paths_are_rejected_without_output(self):
        for prefix in ('/home', '/Users', '/root'):
            with self.subTest(prefix=prefix), self.assertRaises(ValueError):
                self.export({'command': prefix + '/developer/private/program'})
        self.assertFalse(self.output.exists())

    def test_normalized_key_collisions_are_rejected(self):
        with self.assertRaisesRegex(ValueError, 'duplicate keys'):
            self.export({str(self.workspace): 1, '${WORKSPACE}': 2})


if __name__ == '__main__':
    unittest.main()
