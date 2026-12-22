"""Release identity, package contents and anonymous-clone regressions."""
import gzip
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
import build_source_release as source_release
import verify_release as release


class ReleaseVerification(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='r2r-release-test-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name) / 'source'
        self.root.mkdir()
        self.runtime = self.root / 'r2r'
        self.runtime.mkdir()
        self.git(self.root, 'init', '-q')
        self.git(self.root, 'config', 'user.name', 'Release Test')
        self.git(self.root, 'config', 'user.email', 'release@example.invalid')
        (self.runtime / 'VERSION').write_text('0.7.5\n')
        sdk = self.runtime / 'python_sdk/r2r'
        sdk.mkdir(parents=True)
        (sdk / '__init__.py').write_text('__version__ = "0.7.5"\n')
        (sdk / 'types.json').write_text('{}\n')
        example = self.runtime / 'config' / 'resident-operations' / 'flow.yaml'
        example.parent.mkdir(parents=True)
        example.write_text('steps: []\n')
        (self.root / 'README.md').write_text('Release test\n')
        self.git(self.root, 'add', '.')
        self.git(self.root, 'commit', '-qm', 'workspace')
        self.outer = self.git(self.root, 'rev-parse', 'HEAD')
        self.output = Path(self.temp.name) / 'release'
        source_release.build(self.output, root=self.root)
        self.write_runtime_zip('x86_64', 62)
        self.write_runtime_zip('aarch64', 183)
        self.wheel = self.output / 'r2r_sdk-0.7.5-py3-none-any.whl'
        self.write_wheel()

    def git(self, repo, *args):
        return subprocess.check_output(['git', '-C', str(repo), *args], text=True).strip()

    def write_runtime_zip(self, arch, machine, *, commit=None, workspace=None):
        name = f'r2r-0.7.5-linux-{arch}'
        with zipfile.ZipFile(self.output / (name + '.zip'), 'w') as package:
            package.writestr(name + '/VERSION', f'r2r_version=0.7.5\nsource_commit={commit or self.outer}\n'
                             f'workspace_commit={workspace or self.outer}\narch={arch}\n')
            header = bytearray(64)
            header[:6] = b'\x7fELF\x02\x01'
            header[18:20] = machine.to_bytes(2, 'little')
            package.writestr(name + '/bin/r2r_daemon', header)
            package.writestr(name + '/config/resident-operations/', '')
            package.writestr(name + '/config/resident-operations/flow.yaml', 'steps: []\n')

    def write_wheel(self, *, changed=False, extra=False, version='0.7.5'):
        with zipfile.ZipFile(self.wheel, 'w') as package:
            for file in sorted((self.runtime / 'python_sdk/r2r').glob('*')):
                data = file.read_bytes()
                package.writestr('r2r/' + file.name, data + b'# changed\n' if changed else data)
            if extra:
                package.writestr('r2r/unexpected.py', '')
            package.writestr('r2r_sdk-0.7.5.dist-info/METADATA', f'Name: r2r-sdk\nVersion: {version}\n')

    def verify(self):
        return release.verify_packages(self.output, self.outer, self.outer, root=self.root)

    def test_single_source_commit_and_valid_packages(self):
        self.assertEqual(release.identity(self.root), (self.outer, self.outer))
        self.assertEqual(len(self.verify()['artifacts']), 4)

    def test_source_archive_is_reproducible(self):
        other = Path(self.temp.name) / 'second'
        source_release.build(other, root=self.root)
        archive = 'r2r-0.7.5-source.tar.gz'
        self.assertEqual((self.output / archive).read_bytes(), (other / archive).read_bytes())

    def test_old_runtime_zip_is_rejected(self):
        self.write_runtime_zip('aarch64', 183, commit='0' * 40)
        with self.assertRaisesRegex(ValueError, 'was not built from'):
            self.verify()

    def test_old_workspace_zip_is_rejected_even_with_matching_runtime(self):
        self.write_runtime_zip('x86_64', 62, workspace='0' * 40)
        with self.assertRaisesRegex(ValueError, 'was not built from'):
            self.verify()

    def test_runtime_zip_cannot_include_local_session_journals(self):
        name = 'r2r-0.7.5-linux-x86_64'
        with zipfile.ZipFile(self.output / (name + '.zip'), 'a') as package:
            package.writestr(name + '/config/logs/sessions/test.jsonl', '{}\n')
        with self.assertRaisesRegex(ValueError, 'non-distributable configuration entry'):
            self.verify()

    def test_renamed_wrong_architecture_is_rejected(self):
        self.write_runtime_zip('aarch64', 62)
        with self.assertRaisesRegex(ValueError, 'different architecture'):
            self.verify()

    def test_changed_sdk_file_is_rejected(self):
        self.write_wheel(changed=True)
        with self.assertRaisesRegex(ValueError, 'SDK file differs'):
            self.verify()

    def test_unexpected_sdk_file_is_rejected(self):
        self.write_wheel(extra=True)
        with self.assertRaisesRegex(ValueError, 'SDK files differ'):
            self.verify()

    def test_wheel_metadata_is_checked(self):
        self.write_wheel(version='0.7.4')
        with self.assertRaisesRegex(ValueError, 'metadata'):
            self.verify()

    def test_source_provenance_is_checked(self):
        record = self.output / 'r2r-0.7.5-source.tar.gz.json'
        data = json.loads(record.read_text())
        data['workspace_commit'] = '0' * 40
        record.write_text(json.dumps(data))
        with self.assertRaisesRegex(ValueError, 'provenance mismatch: workspace_commit'):
            self.verify()

    def test_rehashed_source_changes_are_rejected(self):
        archive = self.output / 'r2r-0.7.5-source.tar.gz'
        with tarfile.open(fileobj=io.BytesIO(gzip.decompress(archive.read_bytes()))) as old:
            members = [(item, old.extractfile(item).read() if item.isfile() else None) for item in old]
        with tarfile.open(archive, 'w:gz') as target:
            for item, data in members:
                if item.name.endswith('/README.md'):
                    data = b'changed source\n'
                    item.size = len(data)
                target.addfile(item, io.BytesIO(data) if data is not None else None)
        record = archive.with_suffix('.gz.json')
        data = json.loads(record.read_text())
        data['sha256'] = release.sha256(archive)
        record.write_text(json.dumps(data))
        with self.assertRaisesRegex(ValueError, 'contents differ'):
            self.verify()

    def test_anonymous_clone_clears_git_config_and_checks_pinned_runtime(self):
        calls = []

        def fake_git(directory, *args, env=None):
            calls.append((args, env))
            if 'clone' in args:
                return ''
            return self.outer

        with patch.dict(os.environ, {'GIT_CONFIG_COUNT': '1', 'GIT_CONFIG_KEY_0': 'credential.helper'}), \
                patch.object(release, 'git', side_effect=fake_git), \
                patch.object(release, 'identity', return_value=(self.outer, self.outer)):
            release.verify_public('https://example.invalid/project.git', 'release', (self.outer, self.outer))
        clone_args, env = calls[0]
        self.assertNotIn('--recurse-submodules', clone_args)
        self.assertIn('credential.helper=', clone_args)
        self.assertEqual(env['GIT_CONFIG_GLOBAL'], os.devnull)
        self.assertEqual(env['GIT_TERMINAL_PROMPT'], '0')
        self.assertNotIn('GIT_CONFIG_COUNT', env)
        self.assertEqual(env['GIT_ALLOW_PROTOCOL'], 'https')
        self.assertNotEqual(env['HOME'], str(Path.home()))

    def test_anonymous_check_requires_credential_free_https(self):
        urls = ['ssh://example.invalid/project', '/tmp/project',
                'https://' + 'name' + ':secret@example.invalid/project']
        for url in urls:
            with self.subTest(url=url), self.assertRaises(ValueError):
                release.verify_public(url, 'release', (self.outer, self.outer))

    def test_packaging_gate_rejects_dirty_checkout_before_build(self):
        gate = Path(__file__).resolve().parents[1] / 'scripts/release_gate.sh'
        target = self.root / 'scripts'
        target.mkdir()
        (target / gate.name).write_bytes(gate.read_bytes())
        self.git(self.root, 'add', 'scripts')
        self.git(self.root, 'commit', '-qm', 'gate')
        env = dict(os.environ, R2R_RELEASE_PACKAGE='1', R2R_RELEASE_PYTHON='/bin/false',
                   R2R_RELEASE_WORK=str(Path(self.temp.name) / 'work'))
        for case in ('dirty runtime', 'staged runtime', 'dirty workspace'):
            if case == 'dirty runtime':
                (self.runtime / 'VERSION').write_text('0.7.6\n')
            elif case == 'staged runtime':
                self.git(self.root, 'add', 'r2r/VERSION')
                (self.runtime / 'VERSION').write_text('0.7.5\n')
            else:
                self.git(self.root, 'reset', '--hard', 'HEAD')
                (self.root / 'README.md').write_text('edited\n')
            result = subprocess.run(['bash', str(target / gate.name)], env=env, capture_output=True, text=True)
            with self.subTest(case=case):
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('clean checkout with tracked runtime sources', result.stderr)


if __name__ == '__main__':
    unittest.main()
