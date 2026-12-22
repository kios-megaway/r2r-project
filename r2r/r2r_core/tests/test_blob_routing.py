"""Regression: equal output names on distinct upstream steps are not aliases."""
import importlib.util
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import patch

path = Path(__file__).resolve().parents[1] / 'python_runtime/r2r_worker_stream.py'
spec = importlib.util.spec_from_file_location('blob_routing_worker', path)
worker = importlib.util.module_from_spec(spec)
spec.loader.exec_module(worker)


class BlobRoutingTests(unittest.TestCase):
    def setUp(self):
        self.primitive = SimpleNamespace(
            _blob_routes={'in_a': {'from_step': 'pa', 'from_port': 'out'},
                          'in_b': {'from_step': 'pb', 'from_port': 'out'}},
            _blob_input_indices={'in_a': 1, 'in_b': 0})

    def test_same_output_name_uses_exact_input_index(self):
        blobs = [{'tag': 'b', 'port': 'out'}, {'tag': 'a', 'port': 'out'}]
        for port, tag in [('in_a', 'a'), ('in_b', 'b')]:
            got = worker._primitive_blob_read(self.primitive, lambda index: blobs[index], port=port)
            self.assertEqual(got['tag'], tag)

    def test_mapped_missing_input_does_not_fall_back(self):
        self.primitive._blob_input_indices.pop('in_a')
        self.assertIsNone(worker._primitive_blob_read(self.primitive, lambda index: {'tag': 'b'}, port='in_a'))

    def test_explicit_index_and_zero_are_preserved(self):
        self.assertEqual(worker._primitive_blob_read(self.primitive, lambda index: index, index=0), 0)
        self.assertEqual(worker._primitive_blob_read(self.primitive, lambda index: index, index=2), 2)

    def test_legacy_unmapped_source_port_still_works(self):
        with patch.object(worker, '_blob_index_by_port', return_value=3):
            self.assertEqual(worker._primitive_blob_read(self.primitive, lambda index: index, port='legacy'), 3)


if __name__ == '__main__':
    unittest.main()
