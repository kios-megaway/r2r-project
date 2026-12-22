#!/usr/bin/env python3
"""Exercise CLI locale selection independently of host locale and running nodes."""
import json
import os
import platform
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

CLI = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else None


class CliInternationalization(unittest.TestCase):
    def run_cli(self, *args, env=None, success=True):
        environment = dict(os.environ)
        for key in ('R2R_LANG', 'LC_ALL', 'LC_MESSAGES', 'LANG'):
            environment.pop(key, None)
        environment.update(env or {})
        result = subprocess.run([str(CLI), *map(str, args)], env=environment,
                                capture_output=True, text=True, timeout=30)
        if success:
            self.assertEqual(result.returncode, 0, result.stderr)
        return result

    def test_explicit_locale_overrides_environment(self):
        en = self.run_cli('--locale', 'en', 'help', env={'R2R_LANG': 'zh'}).stdout
        zh = self.run_cli('--locale=zh', 'help', env={'R2R_LANG': 'en'}).stdout
        self.assertRegex(en, r'Usage|Commands|R2R')
        self.assertNotRegex(en, r'[\u3400-\u9fff]')
        self.assertRegex(zh, r'[\u3400-\u9fff]')
        self.assertNotEqual(en, zh)

    def test_environment_precedence_and_regional_locales(self):
        zh = self.run_cli('help', env={'R2R_LANG': 'zh_CN.UTF-8', 'LC_ALL': 'en_US.UTF-8'}).stdout
        self.assertRegex(zh, r'[\u3400-\u9fff]')
        for environment in ({'LC_ALL': 'en_US.UTF-8', 'LANG': 'zh_CN.UTF-8'},
                            {'LC_MESSAGES': 'en_US.UTF-8', 'LANG': 'zh_CN.UTF-8'},
                            {'LANG': 'C.UTF-8'}, {'LANG': 'fr_FR.UTF-8'}, {}):
            with self.subTest(environment=environment):
                self.assertNotRegex(self.run_cli('help', env=environment).stdout, r'[\u3400-\u9fff]')

    def test_invalid_explicit_locale_fails_before_connection(self):
        for args in (('--locale',), ('--locale', 'fr', 'status'), ('--locale=', 'help')):
            result = self.run_cli(*args, success=False)
            self.assertEqual(result.returncode, 2)
            self.assertIn('--locale', result.stderr)

    def test_offline_help_and_generated_source(self):
        for command in (('doctor', '--help'), ('new', 'primitive', '--help'),
                        ('project', '--help'), ('env', '--help'), ('pack', '--help')):
            with self.subTest(command=command):
                result = self.run_cli('--locale', 'en', *command)
                self.assertNotRegex(result.stdout + result.stderr, r'[\u3400-\u9fff]')
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            for locale in ('en', 'zh'):
                destination = directory / locale
                destination.mkdir()
                result = self.run_cli('--locale', locale, 'new', 'primitive',
                                      'R2R.Test.Hello', '--author', 'acme', '--version', '0.1.0',
                                      '--kind', 'execute', '--dir', destination,
                                      '--summary', '用户提供的说明')
                code = (destination / 'R2R_Test_Hello__acme.py').read_text()
                self.assertIn('R2R.Test.Hello__acme', code)
                self.assertIn('用户提供的说明', code)
                if locale == 'en':
                    self.assertNotRegex(result.stdout + result.stderr, r'[\u3400-\u9fff]')

    def test_replica_stage_instructions_and_task(self):
        for locale in ('en', 'zh'):
            with self.subTest(locale=locale), tempfile.TemporaryDirectory() as directory:
                result = self.run_cli('--locale', locale, 'new', 'primitive', 'R2R.Test.Compute',
                                      '--author', 'acme', '--kind', 'replica-stage', '--dir', directory)
                self.assertIn('load_compute()', result.stdout)
                self.assertIn('scheduling.enabled: true', result.stdout)
                self.assertNotIn('action:', result.stdout)
                task = self.run_cli('--locale', locale, 'new', 'task', '--id', 'scheduled',
                                    '--out-dir', directory, '--service', 'seg:R2R.Test.Compute__acme',
                                    '--bind-input', 'seg:frames=frames', '--bind-output', 'seg:results=results',
                                    '--service-scheduling', 'seg:{"enabled":true}', '--call', 'infer:seg')
                code = (Path(directory) / 'R2R_Test_Compute__acme.py').read_text()
                self.assertIn('@r2r.replica_stage', code)
                self.assertIn('enabled: true', (Path(directory) / 'scheduled_tasks.yaml').read_text())
                for text in (result.stdout, task.stdout, code):
                    if locale == 'en':
                        self.assertNotRegex(text, r'[\u3400-\u9fff]')
                    else:
                        self.assertRegex(text, r'[\u3400-\u9fff]')

    def test_packaged_library_restart_preserves_explicit_locale(self):
        # A package restart must retain argv until the loader has selected its
        # libraries; otherwise --locale is lost when its parser compacts argv.
        with tempfile.TemporaryDirectory(prefix='r2r locale ') as temp:
            root = Path(temp)
            (root / 'bin').mkdir()
            (root / 'lib').mkdir()
            (root / 'ENVIRONMENTS').touch()
            binary = root / 'bin/r2r_cli'
            shutil.copy2(CLI, binary)
            for library in (CLI.parent.parent / 'lib').glob('*.so*'):
                (root / 'lib' / library.name).symlink_to(library.resolve())
            for name in ('libstdc++.so.6', 'libgcc_s.so.1'):
                candidates = [Path('/usr/lib') / triplet / name for triplet in
                              (platform.machine() + '-linux-gnu', '')]
                library = next((path for path in candidates if path.is_file()), None)
                self.assertIsNotNone(library, 'system C++ runtime required for package test')
                target = root / 'lib' / name
                if target.is_symlink() or target.exists():
                    target.unlink()
                target.symlink_to(library.resolve())
            environment = dict(os.environ, R2R_LANG='zh', R2R_CXX_RUNTIME='system')
            environment.pop('LD_PRELOAD', None)
            result = subprocess.run([str(binary), '--locale', 'en', 'help'],
                                    env=environment, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotRegex(result.stdout + result.stderr, r'[\u3400-\u9fff]')

    def test_json_fields_do_not_depend_on_locale(self):
        with tempfile.TemporaryDirectory() as temp:
            config = Path(temp) / 'node.yaml'
            config.write_text('node:\n  uuid: test\n  manifest_path: manifest.yaml\nnetwork:\n  interface_ip: 127.0.0.1\n')
            (Path(temp) / 'manifest.yaml').write_text('uuid: test\ncapabilities: []\n')
            results = [self.run_cli('--locale', language, 'doctor', '--config', config,
                                    '--json', success=False) for language in ('en', 'zh')]
            objects = [json.loads(result.stdout) for result in results]
            self.assertEqual(set(objects[0]), set(objects[1]))
            self.assertEqual(results[0].returncode, results[1].returncode)


if __name__ == '__main__':
    unittest.main()
