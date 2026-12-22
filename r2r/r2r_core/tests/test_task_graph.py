"""Shared migration cases and a non-overwriting command line workflow."""
import copy
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, os.environ.get('R2R_TEST_PYTHON_PACKAGE', str(ROOT / 'python_runtime')))
from r2r.task_graph import migrate_task_graph


class TaskGraphTests(unittest.TestCase):
    def test_shared_migration_cases(self):
        cases = json.loads((Path(__file__).parent / 'fixtures/graph-migration.json').read_text())
        for case in cases:
            original = copy.deepcopy(case['input'])
            with self.subTest(case=case['name']):
                result = migrate_task_graph(case['input'])
                self.assertEqual(result, case['expected'])
                self.assertEqual(case['input'], original)
                self.assertEqual(migrate_task_graph(result), result)

    def test_invalid_versions_and_ids(self):
        for value in (None, True, 0, 3, '2', [], {}):
            with self.subTest(value=value), self.assertRaises(ValueError):
                migrate_task_graph({'graph_version': value, 'steps': []})
        with self.assertRaises(ValueError):
            migrate_task_graph({'arbitration': {}, 'steps': [{'step_id': 'bad.name'}]})

    def test_migration_command_writes_a_new_document_and_preserves_original(self):
        with tempfile.TemporaryDirectory() as folder:
            source, output = Path(folder) / 'old.json', Path(folder) / 'new.json'
            source.write_text('{"steps":[]}')
            command = [sys.executable, '-m', 'r2r.task_graph', str(source), '--output', str(output)]
            env = dict(os.environ, PYTHONPATH=sys.path[0])
            first = subprocess.run(command, env=env, capture_output=True, text=True)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertEqual(json.loads(output.read_text()), {'graph_version': 2, 'steps': []})
            self.assertEqual(source.read_text(), '{"steps":[]}')
            second = subprocess.run(command, env=env, capture_output=True, text=True)
            self.assertNotEqual(second.returncode, 0)
            self.assertEqual(json.loads(output.read_text()), {'graph_version': 2, 'steps': []})


if __name__ == '__main__':
    unittest.main()
