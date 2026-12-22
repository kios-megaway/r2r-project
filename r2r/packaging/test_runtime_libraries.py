"""Exercise C++ library selection with real ELF files and loader failures."""
import argparse
import json
import os
import platform
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest


class RuntimeLibraries(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for triplet in (platform.machine() + '-linux-gnu', ''):
            directory = Path('/usr/lib') / triplet
            if all((directory / name).is_file() for name in ('libstdc++.so.6', 'libgcc_s.so.1')):
                cls.system = directory
                break
        else:
            raise unittest.SkipTest('system C++ libraries are unavailable')

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='r2r-libraries-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name) / '安装目录 with spaces'
        (self.root / 'lib').mkdir(parents=True)
        (self.root / 'bin').mkdir()
        (self.root / 'ENVIRONMENTS').touch()
        self.binary = self.root / 'bin/probe'
        shutil.copy2(ARGS.probe, self.binary)
        for name in ('libstdc++.so.6', 'libgcc_s.so.1'):
            shutil.copy2(self.system / name, self.root / 'lib' / name)
        self.env = dict(os.environ)
        for name in ('LD_PRELOAD', 'R2R_CXX_RUNTIME'):
            self.env.pop(name, None)

    def invoke(self, binary, *args, env=None):
        return subprocess.run([str(binary), *map(str, args)], capture_output=True, text=True,
                              env=env or self.env, timeout=30)

    def inspect(self, path):
        result = self.invoke(ARGS.probe, '--inspect', path)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def select(self, directory):
        result = self.invoke(ARGS.probe, '--select', self.root, ARGS.probe, directory)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_system_pair_passes_symbol_versions_and_loader_probe(self):
        selected = self.select(self.system)
        self.assertIn(str(self.system / 'libstdc++.so.6'), selected)
        self.assertIn(str(self.system / 'libgcc_s.so.1'), selected)

    def test_older_or_wrong_architecture_libraries_are_rejected(self):
        directory = Path(self.temp.name) / 'older'
        directory.mkdir()
        shutil.copy2(self.system / 'libgcc_s.so.1', directory / 'libgcc_s.so.1')
        script = directory / 'versions.map'
        script.write_text('GLIBCXX_3.4 { global: old_symbol; };\n')
        source = directory / 'old.c'
        source.write_text('int old_symbol(void) { return 1; }\n')
        library = directory / 'libstdc++.so.6'
        subprocess.run(['cc', '-shared', '-fPIC', str(source), '-Wl,--version-script=' + str(script),
                        '-Wl,-soname,libstdc++.so.6', '-o', str(library)], check=True, capture_output=True)
        self.assertEqual(self.inspect(library)['versions'], ['GLIBCXX_3.4'])
        self.assertIsNone(self.select(directory))
        shutil.copy2(self.system / 'libstdc++.so.6', library)
        data = bytearray(library.read_bytes())
        machine = struct.unpack_from('<H', data, 18)[0]
        struct.pack_into('<H', data, 18, 183 if machine == 62 else 62)
        library.write_bytes(data)
        self.assertIsNone(self.select(directory))

    def test_matching_versions_with_missing_symbols_fail_loader_probe(self):
        directory = Path(self.temp.name) / 'broken'
        directory.mkdir()
        shutil.copy2(self.system / 'libgcc_s.so.1', directory / 'libgcc_s.so.1')
        versions = self.inspect(self.system / 'libstdc++.so.6')['versions']
        script = directory / 'versions.map'
        script.write_text('\n'.join(version + ' {};' for version in versions))
        source = directory / 'empty.c'
        source.write_text('int unrelated_symbol(void) { return 0; }\n')
        library = directory / 'libstdc++.so.6'
        subprocess.run(['cc', '-shared', '-fPIC', str(source), '-Wl,--version-script=' + str(script),
                        '-Wl,-soname,libstdc++.so.6', '-o', str(library)], check=True, capture_output=True)
        self.assertEqual(self.inspect(library)['versions'], versions)
        self.assertIsNone(self.select(directory))

    def test_damaged_files_and_missing_gcc_keep_the_fallback(self):
        directory = Path(self.temp.name) / 'partial'
        directory.mkdir()
        for content in (b'', b'not an ELF', (self.system / 'libstdc++.so.6').read_bytes()[:64]):
            path = directory / 'libstdc++.so.6'
            path.write_bytes(content)
            self.assertIsNone(self.inspect(path))
            self.assertIsNone(self.select(directory))
        shutil.copy2(self.system / 'libstdc++.so.6', path)
        self.assertIsNone(self.select(directory))

    def test_auto_reexec_keeps_pid_arguments_and_paths_with_spaces(self):
        process = subprocess.Popen([str(self.binary), '--report', 'argument with spaces', '中文'],
                                   env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        stdout, stderr = process.communicate(timeout=30)
        self.assertEqual(process.returncode, 0, stderr)
        result = json.loads(stdout)
        self.assertEqual(result['pid'], process.pid)
        self.assertEqual(result['arguments'], ['--report', 'argument with spaces', '中文'])
        self.assertIn('libstdc++.so.6', result['preload'])
        self.assertIn('libgcc_s.so.1', result['preload'])

    def test_bundled_policy_and_explicit_preload_are_preserved(self):
        env = dict(self.env, R2R_CXX_RUNTIME='bundled')
        result = self.invoke(self.binary, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['preload'], '')
        env = dict(self.env, LD_PRELOAD=str(self.system / 'libstdc++.so.6'))
        result = self.invoke(self.binary, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['preload'], env['LD_PRELOAD'])

    def test_auto_fallback_and_forced_system_failure(self):
        (self.root / 'lib/libstdc++.so.6').write_bytes(b'incomplete ELF')
        result = self.invoke(self.binary)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['preload'], '')
        result = self.invoke(self.binary, env=dict(self.env, R2R_CXX_RUNTIME='system'))
        self.assertEqual(result.returncode, 2)
        self.assertIn('No compatible system', result.stderr)

    def test_invalid_policy_is_rejected_for_zip_only(self):
        env = dict(self.env, R2R_CXX_RUNTIME='typo')
        result = self.invoke(self.binary, env=env)
        self.assertEqual(result.returncode, 2)
        self.assertIn('R2R_CXX_RUNTIME must be', result.stderr)
        result = self.invoke(ARGS.probe, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['preload'], '')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', type=Path, required=True)
    ARGS, rest = parser.parse_known_args()
    ARGS.probe = ARGS.probe.resolve()
    unittest.main(argv=[__file__, *rest])
