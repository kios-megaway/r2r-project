"""Check module documentation and exported-template boundaries in a small workspace."""
import contextlib
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

SPEC = importlib.util.spec_from_file_location(
    'developer_docs', Path(__file__).resolve().parents[1] / 'scripts/check_developer_docs.py')
DOCS = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DOCS)


class DeveloperDocumentation(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        for name in ('README.md', 'docs/README.md', 'docs/developer-guide/README.md',
                     'r2r/README.md', 'CONTRIBUTING.md', 'SECURITY.md'):
            self.write(name, '# Documentation\n')

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def check(self):
        output = io.StringIO()
        with patch.object(DOCS, 'ROOT', self.root), \
                patch.object(DOCS, 'HANDBOOK', self.root / 'docs/developer-guide'), \
                contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            result = DOCS.check()
        return result, output.getvalue()

    def test_module_and_example_links_are_checked(self):
        for name in ('r2r/studio/RUNTIME.md', 'r2r/packaging/README.md',
                     'r2r/python_sdk/README.md', 'r2r/examples/demo/README.md'):
            with self.subTest(name=name):
                self.write(name, '[Missing](missing.md)\n')
                result, output = self.check()
                self.assertEqual(result, 1)
                self.assertIn(f'{name}: missing target missing.md', output)
                self.write(name, '# Fixed\n')

    def test_module_heading_links_are_checked(self):
        self.write('r2r/studio/README.md', '[Bridge](RUNTIME.md#installation)\n')
        self.write('r2r/studio/RUNTIME.md', '# Bridge\n')
        self.assertIn('missing heading RUNTIME.md#installation', self.check()[1])
        self.write('r2r/studio/RUNTIME.md', '# Bridge\n\n## Installation\n')
        self.assertEqual(self.check()[0], 0)

    def test_package_template_is_left_to_the_exported_layout_checker(self):
        self.write('r2r/packaging/templates/README.md',
                   '[Handbook](docs/developer-guide/README.md)\n')
        self.assertEqual(self.check()[0], 0)

    def test_english_handbook_requires_valid_links_and_navigation(self):
        self.write('docs/en/developer-guide/README.md', '# English handbook\n')
        self.write('docs/developer-guide/README.md', '[主题](topic.md)\n')
        self.write('docs/developer-guide/topic.md', '# 主题\n')
        self.write('docs/en/developer-guide/topic.md', '# Topic\n')
        self.assertIn('not reachable from the handbook index', self.check()[1])
        self.write('docs/en/developer-guide/README.md', '[Topic](topic.md)\n')
        self.assertEqual(self.check()[0], 0)
        self.write('docs/en/developer-guide/topic.md', '[Missing](absent.md)\n')
        self.assertIn('missing target absent.md', self.check()[1])

    def test_bilingual_handbooks_need_matching_topics_and_screenshots(self):
        self.write('docs/en/developer-guide/README.md', '# English handbook\n')
        self.write('docs/developer-guide/only-zh.md', '# 主题\n')
        self.write('docs/en/developer-guide/images/demo.png', 'fixture')
        result, output = self.check()
        self.assertEqual(result, 1)
        self.assertIn('docs/en/developer-guide/only-zh.md: missing bilingual counterpart', output)
        self.assertIn('docs/developer-guide/images/demo.png: missing bilingual counterpart', output)

    def test_nested_handbook_page_requires_navigation(self):
        self.write('docs/developer-guide/system/installation.md', '# Installation\n')
        self.assertIn('not reachable from the handbook index', self.check()[1])
        self.write('docs/developer-guide/README.md', '[Install](system/installation.md)\n')
        self.assertEqual(self.check()[0], 0)


if __name__ == '__main__':
    unittest.main()
