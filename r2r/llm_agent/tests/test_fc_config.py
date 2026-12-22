"""Editable YAML configuration, legacy JSON compatibility, and shipped templates."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'r2r_core/python_runtime'))
from fc_config import load_config
from fc_simulation import Simulation


class ConfigurationTests(unittest.TestCase):
    def test_yaml_and_legacy_json_have_identical_values(self):
        data = {'robot_id': 'robot_01', 'mode': 'simulation', 'count': 2, 'enabled': True,
                'targets': {'瓶装水': {'arm': 'right'}}}
        with tempfile.TemporaryDirectory() as tmp:
            for name, text in [('config.yaml', yaml.safe_dump(data, allow_unicode=True)),
                               ('config.json', json.dumps(data))]:
                p = Path(tmp)/name
                p.write_text(text)
                self.assertEqual(load_config(p), data)

    def test_invalid_unsafe_duplicate_and_oversized_config_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp)/'config.yaml'
            for text in ('mode: real\nmode: simulation\n', '- not-a-mapping\n',
                         '!!python/object/apply:os.system ["echo unsafe"]', '0: value\n'):
                p.write_text(text)
                with self.assertRaises((ValueError, yaml.YAMLError)):
                    load_config(p)
            p.write_text('x: ' + 'a'*100)
            with self.assertRaises(ValueError):
                load_config(p, max_bytes=32)

    def test_robot_simulation_reads_yaml_directly(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp)/'robot.yaml'
            p.write_text(yaml.safe_dump({'mode': 'simulation', 'evidence_dir': tmp}))
            with patch.dict(os.environ, {'FC_ROBOT_CONFIG': str(p)}):
                self.assertEqual(Simulation('test_session').state()['packed'], [])

    def test_shipped_yaml_is_block_style_with_resolvable_node_paths(self):
        for folder in ('fulfillment', 'resident-operations'):
            for p in (ROOT/'config'/folder).glob('*.yaml'):
                self.assertFalse(p.read_text().lstrip().startswith(('{', '[')), str(p))
                self.assertIsInstance(load_config(p), dict)
        for p in (ROOT/'config/fulfillment').glob('*node.yaml'):
            cfg = load_config(p)
            for ref in (cfg['node']['manifest_path'], cfg['tasks']['config_path']):
                self.assertTrue((p.parent/ref).exists(), ref)
        cfg = load_config(ROOT/'config/fulfillment/goal.example.yaml')
        self.assertIn('robot_01_user_goal', cfg)


if __name__ == '__main__':
    unittest.main()
