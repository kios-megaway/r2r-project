"""Regressions for package contents, recursive rewriting and source boundaries."""
import importlib.util
import hashlib
import json
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

spec = importlib.util.spec_from_file_location('release_docs', Path(__file__).with_name('copy_developer_docs.py'))
docs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(docs)


spec = importlib.util.spec_from_file_location('release_check', Path(__file__).with_name('check_developer_release.py'))
release_check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release_check)


class ReleaseSourcePaths(unittest.TestCase):
    def test_archive_ignores_generated_environments_and_keeps_source_credentials(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            generated = ('.local/developer', '.venv', 'venv', 'venvs/test', 'build-release')
            for directory in generated:
                path = root / directory / 'site-packages/cacert.pem'
                path.parent.mkdir(parents=True)
                path.write_text('generated dependency certificate')
            for name in ('certs/server.pem', 'examples/model.pt', 'examples/demo.py'):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('source material')
            with mock.patch.object(release_check.subprocess, 'run',
                                   return_value=mock.Mock(returncode=1)):
                paths = release_check.release_material_paths(root)
            self.assertEqual(set(paths), {'certs/server.pem', 'examples/model.pt', 'examples/demo.py'})

    def test_git_index_keeps_tracked_files_in_generated_directories_visible(self):
        result = mock.Mock(returncode=0, stdout=b'.local/cert.pem\0venv/model.pt\0')
        with mock.patch.object(release_check.subprocess, 'run', return_value=result):
            paths = release_check.release_material_paths(Path('/unused'))
        self.assertIn('.local/cert.pem', paths)
        self.assertIn('venv/model.pt', paths)


class OfflineDocuments(unittest.TestCase):
    def setUp(self):
        base = Path(__file__).resolve().parents[2] / 'artifacts/packaging-tests'
        base.mkdir(parents=True, exist_ok=True)
        self.temp = tempfile.TemporaryDirectory(dir=base)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.runtime = self.root / 'r2r'
        self.stage = self.root / 'package'
        self.write('docs/developer-guide/quick-reference.md', '# Quick reference\n')
        self.write('r2r/VERSION', '0.7.5')
        self.write('r2r/docs/developer/api.md', '# API\n')
        self.write('r2r/docs/developer/changes-0.7.5.md', '# Changes\n')

    def write(self, name, value):
        p = self.root / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(value)
        return p

    def test_recursive_documents_and_example_files(self):
        self.write('docs/developer-guide/README.md', '[example](../../r2r/examples/demo/README.md)\n')
        self.write('docs/developer-guide/quick-reference.md', '![CLI](assets/cli.png)\n')
        image = self.write('docs/developer-guide/assets/cli.png', 'screenshot-fixture')
        self.write('r2r/examples/demo/README.md', '[task](tasks.yaml) [guide](../../../docs/extra/next.md)\n')
        self.write('docs/extra/next.md', '[leaf](../leaf.md)\n')
        self.write('docs/leaf.md', '[API](../r2r/docs/developer/api.md)\n')
        self.write('r2r/examples/demo/tasks.yaml', 'tasks: {}\n')
        self.write('r2r/examples/demo/build/secret.txt', 'local build output')
        docs.copy_examples(self.runtime, self.stage)
        docs.copy_docs(self.runtime, self.stage)
        docs.check_links(self.stage)
        self.assertEqual((self.stage / 'docs/developer-guide/assets/cli.png').read_bytes(), image.read_bytes())
        self.assertTrue((self.stage / 'examples/demo/tasks.yaml').is_file())
        self.assertFalse((self.stage / 'examples/demo/build').exists())
        self.assertIn('(developer/api.md)', (self.stage / 'docs/leaf.md').read_text())

    def test_english_export_keeps_navigation_assets_and_distinct_root_readmes(self):
        self.write('docs/developer-guide/README.md', '# Chinese handbook\n')
        self.write('README.en.md', '[English handbook](docs/en/developer-guide/README.md)\n')
        self.write('docs/en/developer-guide/README.md',
                   '[Quick reference](quick-reference.md) [Source](../../../README.en.md)\n')
        self.write('docs/en/developer-guide/quick-reference.md', '![CLI](assets/cli.png)\n')
        image = self.write('docs/en/developer-guide/assets/cli.png', 'English screenshot')
        docs.copy_docs(self.runtime, self.stage, language='en')
        docs.check_links(self.stage)
        self.assertIn('en/developer-guide/quick-reference.md',
                      (self.stage / 'docs/README.md').read_text())
        self.assertEqual((self.stage / 'docs/en/developer-guide/assets/cli.png').read_bytes(),
                         image.read_bytes())
        self.assertTrue((self.stage / 'docs/source/workspace-README.en.md').is_file())
        metadata = json.loads((self.stage / 'docs/DOCUMENTS.json').read_text())
        self.assertEqual(metadata['language'], 'en')

    def test_invalid_document_language_is_rejected(self):
        with self.assertRaisesRegex(ValueError, 'zh or en'):
            docs.copy_docs(self.runtime, self.stage, language='invalid')

    def test_escaping_link_rejected(self):
        self.write('docs/developer-guide/README.md', '[outside](../../../../outside.md)\n')
        with self.assertRaisesRegex(ValueError, 'escapes source tree'):
            docs.copy_docs(self.runtime, self.stage)

    def test_private_material_rejected(self):
        self.write('docs/developer-guide/README.md', '[private](../../.local/session.json)\n')
        self.write('.local/session.json', '{}')
        with self.assertRaisesRegex(ValueError, 'nonpublic material'):
            docs.copy_docs(self.runtime, self.stage)

    def test_root_readmes_have_distinct_destinations_and_cycles_terminate(self):
        self.write('docs/developer-guide/README.md', '[outer](../../README.md) [runtime](../../r2r/README.md)\n')
        self.write('README.md', '[handbook](docs/developer-guide/README.md)\n')
        self.write('r2r/README.md', '[outer](../README.md)\n')
        docs.copy_docs(self.runtime, self.stage)
        docs.check_links(self.stage)
        self.assertNotEqual((self.stage / 'docs/source/workspace-README.md').read_text(),
                            (self.stage / 'docs/source/runtime-README.md').read_text())

    def test_contribution_guides_keep_distinct_paths_and_valid_hashes(self):
        self.write('docs/developer-guide/README.md',
                   '[workspace](../../CONTRIBUTING.md) [runtime](../../r2r/CONTRIBUTING.md)\n')
        self.write('CONTRIBUTING.md', '# Workspace contributions\n')
        self.write('r2r/CONTRIBUTING.md', '# Runtime contributions\n')
        docs.copy_docs(self.runtime, self.stage)
        docs.check_links(self.stage)
        records = json.loads((self.stage / 'docs/DOCUMENTS.json').read_text())['documents']
        self.assertEqual(len(records), len({record['path'] for record in records}))
        self.assertEqual((self.stage / 'docs/source/workspace-CONTRIBUTING.md').read_text(),
                         '# Workspace contributions\n')
        self.assertEqual((self.stage / 'CONTRIBUTING.md').read_text(), '# Runtime contributions\n')
        for record in records:
            self.assertEqual(hashlib.sha256((self.stage / record['path']).read_bytes()).hexdigest(),
                             record['sha256'])

    def test_final_gate_rejects_broken_example_link_but_ignores_fenced_sample(self):
        self.write('package/examples/demo/README.md', '```md\n[example](fake.yaml)\n```\n[missing](absent.yaml)\n')
        with self.assertRaisesRegex(ValueError, 'absent.yaml'):
            docs.check_links(self.stage)


class CargoGraph(unittest.TestCase):
    def test_dev_only_packages_are_excluded_but_build_dependencies_recurse(self):
        spec = importlib.util.spec_from_file_location('cargo_materials', Path(__file__).with_name('collect_cargo_materials.py'))
        cargo = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cargo)
        def dep(name, kind):
            return {'pkg':name, 'dep_kinds':[{'kind':kind}]}
        metadata = {'resolve':{'root':'root', 'nodes':[
            {'id':'root', 'deps':[dep('runtime', None), dep('build', 'build'), dep('dev', 'dev')]},
            {'id':'runtime', 'deps':[dep('shared', None)]},
            {'id':'build', 'deps':[dep('shared', None)]},
            {'id':'shared', 'deps':[]}, {'id':'dev', 'deps':[]}]}}
        self.assertEqual(cargo.production_ids(metadata), {'root','runtime','build','shared'})


if __name__ == '__main__':
    unittest.main()
