"""Regression coverage for the public workspace boundary checker."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('public_workspace', ROOT / 'scripts/check_public_workspace.py')
CHECK = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = CHECK
SPEC.loader.exec_module(CHECK)


class BoundaryRules(unittest.TestCase):
    def test_root_private_directories(self):
        for name in ('configs/node.yaml', 'archive/result.md', 'artifacts/trace.json',
                     'test_reports/run.txt', '.local/node.yaml', 'docs/curriculum/lesson.md',
                     'lab-backend/app.py', 'media/demo.mp4', 'docs/handoffs/notes.md'):
            with self.subTest(name=name):
                self.assertTrue(CHECK.path_issues(name, False))

    def test_templates_and_source_are_allowed(self):
        for name in ('config/node.example.yaml', 'config/README.md', 'README.md',
                     'scripts/check_public_workspace.py', 'tests/test_public_workspace.py'):
            with self.subTest(name=name):
                self.assertEqual(CHECK.path_issues(name, False), [])

    def test_local_config_cannot_be_forced_into_index(self):
        for name in ('config/node.local.yaml', 'config/node.yaml', 'config/secret.yaml'):
            self.assertTrue(CHECK.path_issues(name, False))

    def test_credential_files(self):
        for name in ('private.key', 'certs/node.crt', '.env', '.env.production', 'id_ed25519'):
            self.assertTrue(CHECK.path_issues(name, True))
        for name in ('.env.example', '.env.sample'):
            self.assertEqual(CHECK.path_issues(name, True), [])

    def test_generated_outputs(self):
        for name in ('build/output.txt', 'node_modules/a/index.js', 'x/model.onnx',
                     'x/trace.pcapng', 'x/state.sqlite3', 'x/result.log', 'x/release.zip'):
            self.assertTrue(CHECK.path_issues(name, True))

    def test_runtime_source_excludes_compiled_dependencies(self):
        self.assertEqual(CHECK.path_issues('primitives/python/R2R_Demo.py', True), [])
        self.assertEqual(CHECK.path_issues('config/node.yaml', True), [])
        self.assertTrue(CHECK.path_issues('deps/zenoh-c/lib/libzenohc.so', True))
        self.assertTrue(CHECK.path_issues('new/libnative.so', True))
        self.assertTrue(CHECK.path_issues('deps/zenoh-c/lib/libzenohc.so', False))

    def test_generated_hidden_config(self):
        self.assertTrue(CHECK.path_issues('config/.e2e_node.yaml', True))

    def test_migration_primitive_is_source_not_venv_payload(self):
        name = 'examples/migration_demo/venvs/compute/primitives/R2R_Demo_Stats.py'
        self.assertEqual(CHECK.path_issues(name, False), [])
        self.assertTrue(CHECK.path_issues(name.replace('R2R_Demo_Stats.py', 'other.py'), False))

    def test_private_key_content(self):
        value = b'-----BEGIN ' + b'PRIVATE KEY-----\nexample\n'
        self.assertIn('private key marker', CHECK.content_issues('notes.txt', value, False))

    def test_personal_paths_but_not_variable_home(self):
        value = b'/home/' + b'alice/project/config.yaml'
        self.assertIn('personal absolute path', CHECK.content_issues('sample.sh', value, True))
        for value in (b'$W/home/s.json', b'${W}/' + b'home/config.yaml', b'avoid /home/' + b'... paths'):
            self.assertNotIn('personal absolute path', CHECK.content_issues('sample.sh', value, True))

    def test_fixture_exception_is_not_blanket_suppression(self):
        fixture = 'llm_agent/tests/test_task_goals.py'
        self.assertEqual(CHECK.content_issues(fixture, b'/home/' + b'test/.local/state', True), [])
        self.assertTrue(CHECK.content_issues(fixture, b'/home/' + b'alice/project', True))

    def test_model_url_rejection_fixture_exception_is_exact(self):
        fixture = 'r2r_core/tests/test_model_arbitration.py'
        example = b'http://' + b'user:password@host/chat'
        self.assertEqual(CHECK.content_issues(fixture, example, True), [])
        other = b'https://' + b'user:secret@example.invalid'
        self.assertIn('credentials embedded in URL', CHECK.content_issues(fixture, other, True))
        self.assertIn('credentials embedded in URL', CHECK.content_issues('config/node.yaml', example, True))

    def test_url_credentials_and_tokens(self):
        value = b'https://' + b'user:password@example.invalid'
        self.assertIn('credentials embedded in URL', CHECK.content_issues('sample.yaml', value, False))
        value = b'ghp_' + b'a' * 36
        self.assertIn('potential access token', CHECK.content_issues('sample.yaml', value, False))

    def test_remote_password_defaults(self):
        value = b'REMOTE_' + b'PW="${REMOTE_' + b'PW:-' + b'not-a-real-password}"'
        self.assertIn('hardcoded remote password default', CHECK.content_issues('test.sh', value, True))
        self.assertNotIn('hardcoded remote password default', CHECK.content_issues('test.sh', b'REMOTE_PW="${REMOTE_PW:-}"', True))

    def test_documentation_addresses(self):
        for address in ('127.0.0.1', '0.0.0.0', '192.0.2.10', '198.51.100.1', '203.0.113.2'):
            self.assertEqual(CHECK.content_issues('config/node.example.yaml', address.encode(), False), [])
        address = '.'.join(('192', '168', '20', '10')).encode()
        self.assertIn('non-documentation network address', CHECK.content_issues('config/node.example.yaml', address, False))


class GitIndexRules(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.git('init', '-q')

    def tearDown(self):
        self.temp.cleanup()

    def git(self, *args):
        return subprocess.check_output(['git', '-C', str(self.root), *args], stderr=subprocess.PIPE)

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(data)
        return path

    def test_staged_mode_reads_index_not_clean_worktree(self):
        path = self.write('notes.txt', '/home/' + 'alice/private\n')
        self.git('add', '--', 'notes.txt')
        path.write_text('public\n')
        staged = CHECK.source_files(self.root, True)
        current = CHECK.source_files(self.root, False)
        self.assertTrue(CHECK.content_issues(staged[0].path, staged[0].data, False))
        self.assertFalse(CHECK.content_issues(current[0].path, current[0].data, False))

    def test_unstaged_deletion_does_not_hide_staged_content(self):
        path = self.write('notes.txt', 'private\n')
        self.git('add', '--', 'notes.txt')
        path.unlink()
        self.assertEqual(len(CHECK.source_files(self.root, True)), 1)
        self.assertEqual(CHECK.source_files(self.root, False), [])

    def test_staged_removal_is_excluded(self):
        self.write('notes.txt', 'private\n')
        self.git('add', '--', 'notes.txt')
        self.git('rm', '--cached', '--', 'notes.txt')
        self.assertEqual(CHECK.source_files(self.root, True), [])

    def test_ignored_new_files_are_not_candidates(self):
        self.write('.gitignore', '.local/\n')
        self.write('.local/node.yaml', 'private\n')
        self.write('public.txt', 'public\n')
        self.assertNotIn('.local/node.yaml', CHECK.candidate_paths(self.root, False))
        self.assertIn('public.txt', CHECK.candidate_paths(self.root, False))

    def test_force_added_ignored_file_is_detected(self):
        self.write('.gitignore', '.local/\n')
        self.write('.local/node.yaml', 'private\n')
        self.git('add', '-f', '--', '.local/node.yaml')
        entries = CHECK.source_files(self.root, True)
        self.assertTrue(CHECK.path_issues(entries[0].path, False))

    def test_external_symlink_is_rejected(self):
        (self.root / 'escape').symlink_to(self.root.parent / 'outside')
        problems, _ = CHECK.inspect(self.root, False, False)
        self.assertTrue(any('symlink outside repository' in value for value in problems))

    def test_submodule_gitlink_is_detected_and_rejected(self):
        # A gitlink stores a commit identity independently of local checkout state.
        self.git('update-index', '--add', '--cacheinfo', '160000,' + '1' * 40 + ',r2r')
        entries = CHECK.source_files(self.root, True)
        self.assertEqual(entries, [CHECK.SourceFile('r2r', '160000', b'')])
        problems, _ = CHECK.inspect(self.root, False, True)
        self.assertIn('r2r: unexpected nested Git repository', problems)

    def test_runtime_paths_are_checked_inside_the_same_index(self):
        self.write('r2r/config/manifest.yaml', 'name: example')
        self.write('r2r/config/local.key', 'not a real key')
        self.git('add', 'r2r')
        problems, _ = CHECK.inspect(self.root, False, True)
        self.assertTrue(any(p.startswith('r2r/config/local.key:') for p in problems))
        self.assertFalse(any(p.startswith('r2r/config/manifest.yaml:') for p in problems))


if __name__ == '__main__':
    unittest.main()
