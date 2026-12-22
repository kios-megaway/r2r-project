"""Capability identity, bounded trace snapshots and offline evidence checks."""
import copy
import json
import os
from pathlib import Path
import sys
import unittest

sys.path.insert(0, os.environ.get('R2R_TEST_PYTHON_PACKAGE', str(Path(__file__).resolve().parents[1] / 'python_runtime')))
from r2r.harness import primitive_capability, export_catalog, export_trace, evaluate_trace


class TraceClient:
    TERMINAL = {'COMPLETED', 'FAILED', 'CANCELLED'}

    def __init__(self, *, running=False, gap=False, omitted=False):
        self.calls = []
        self.running, self.gap, self.omitted = running, gap, omitted

    def trace(self, session_id, **options):
        self.calls.append(options)
        after = options['after']
        event = dict(journal_cursor=after + 1, action='demo', status='COMPLETED')
        if self.omitted:
            event['payload_omitted'] = True
        return dict(schema_version='r2r.harness.trace.v1', trace_id=session_id,
                    summary={'status': 'RUNNING' if self.running and after == 0 else 'COMPLETED'},
                    page=dict(events=[event], through=2, total=2 if after == 0 else 3,
                              next_cursor=after + 1, has_more=after == 0, gap=self.gap))


class HarnessTests(unittest.TestCase):
    def test_shared_contract_fixture(self):
        fixture = json.loads((Path(__file__).with_name('fixtures') / 'capability_contract.json').read_text())
        self.assertEqual(primitive_capability(fixture['spec']), fixture['expected'])
        spec = copy.deepcopy(fixture['spec'])
        spec['script_path'] = '/different/install/location.py'
        self.assertEqual(primitive_capability(spec), fixture['expected'])
        spec['execution']['interruptible'] = False
        self.assertNotEqual(primitive_capability(spec)['contract_sha256'], fixture['expected']['contract_sha256'])
        spec['spec_declared'] = False
        with self.assertRaises(ValueError):
            primitive_capability(spec)

    def test_export_pins_first_watermark(self):
        client = TraceClient()
        trace = export_trace(client, 'sid', include_data=True)
        self.assertEqual(client.calls[1]['through'], 2)
        self.assertEqual(trace['through'], 2)
        self.assertTrue(trace['complete'])
        self.assertTrue(evaluate_trace(trace, required_actions=['demo'])['passed'])
        trace['events'][0]['action'] = 'tampered'
        self.assertFalse(evaluate_trace(trace)['checks']['integrity'])

    def test_running_export_never_upgrades_to_complete_during_pagination(self):
        trace = export_trace(TraceClient(running=True), 'sid')
        self.assertFalse(trace['complete'])
        self.assertEqual(trace['summary']['status'], 'RUNNING')

    def test_gap_and_omitted_payloads_remain_visible(self):
        trace = export_trace(TraceClient(gap=True, omitted=True), 'sid', include_data=True)
        self.assertFalse(trace['complete'])
        self.assertFalse(trace['payload_complete'])
        self.assertFalse(evaluate_trace(trace)['passed'])

    def test_offline_forbidden_and_required_actions(self):
        trace = export_trace(TraceClient(), 'sid')
        self.assertFalse(evaluate_trace(trace, forbidden_actions=['demo'])['passed'])
        self.assertEqual(evaluate_trace(trace, required_actions=['missing'])['missing_actions'], ['missing'])

    def test_unconfirmed_action_still_counts_as_attempted(self):
        trace = dict(schema_version='r2r.harness.trace.v1', complete=True,
                     summary={'status':'FAILED'},
                     events=[{'action':'move', 'status':'RESULT_UNCONFIRMED'}])
        assessment = evaluate_trace(trace, expected_status='FAILED', forbidden_actions=['move'])
        self.assertFalse(assessment['passed'])
        self.assertEqual(assessment['forbidden_actions'], ['move'])

    def test_pending_stop_prevents_complete_export(self):
        class Stopping(TraceClient):
            def trace(self, *args, **options):
                page = super().trace(*args, **options)
                page['summary']['stop_confirmation'] = 'UNKNOWN'
                return page
        self.assertFalse(export_trace(Stopping(), 'sid')['complete'])

    def test_catalog_reads_all_pages_and_rejects_stuck_cursor(self):
        class Catalog:
            def catalog(self, **options):
                after = options['after']
                return dict(items=[{'primitive_reference': 'b' if after else 'a'}], next_after=None if after else 'a')
        self.assertEqual(len(export_catalog(Catalog())['items']), 2)
        class Stuck:
            def catalog(self, **options):
                return dict(items=[], next_after='a')
        with self.assertRaises(RuntimeError):
            export_catalog(Stuck())


if __name__ == '__main__':
    unittest.main()
