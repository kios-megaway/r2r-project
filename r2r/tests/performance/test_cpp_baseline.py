"""Result acceptance checks for the optional C++ baseline runner."""
import copy
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('cpp_baseline', Path(__file__).with_name('run_cpp_baseline.py'))
baseline = importlib.util.module_from_spec(spec)
spec.loader.exec_module(baseline)


class ResultAcceptance(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='cpp-baseline-test-')
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.row = dict(backend='r2r', case='topic', samples=2, warmup=1, failures=0,
                       events=[dict(sequence=1, rtt_us=10), dict(sequence=2, rtt_us=20)],
                       p50_us=10, p95_us=10, p99_us=10, completions_per_s=50)
        self.run = dict(status='passed', samples=2, warmup=1, key='r2r/topic',
                        result='result.json', expected=dict(backend='r2r', case='topic'))

    def summarize(self, row=None, runs=None, expected=1):
        (self.directory / 'result.json').write_text(json.dumps(row or self.row))
        return baseline.summarize(dict(runs=runs or [self.run], expected_runs=expected), self.directory)

    def test_complete_result_and_independent_repeat_statistics(self):
        second = copy.deepcopy(self.row)
        second.update(p50_us=30, p95_us=30, p99_us=30)
        (self.directory / 'second.json').write_text(json.dumps(second))
        run = dict(self.run, result='second.json')
        summary = self.summarize(runs=[self.run, run], expected=2)
        self.assertTrue(summary['complete'])
        self.assertEqual(summary['completed_events'], 4)
        self.assertEqual(summary['cases']['r2r/topic']['metrics']['p50_us'], dict(median=20, min=10, max=30))

    def test_recorded_topic_policy_must_match_the_confirmed_delivery_selection(self):
        self.run['expected']['topic_congestion'] = 'block'
        self.assertTrue(self.summarize(dict(self.row, topic_congestion='block'))['complete'])
        for value in ('drop', 'n/a'):
            with self.subTest(policy=value), self.assertRaises(RuntimeError):
                self.summarize(dict(self.row, topic_congestion=value))

    def test_missing_duplicate_and_stale_results_rejected(self):
        for sequences in ([1], [1, 1], [0, 1], [1, 3]):
            with self.subTest(sequences=sequences):
                row = dict(self.row, events=[dict(sequence=value, rtt_us=10) for value in sequences])
                with self.assertRaises(RuntimeError):
                    self.summarize(row)

    def test_wrong_case_warmup_failure_and_latency_rejected(self):
        changes = [dict(case='service'), dict(warmup=2), dict(failures=1)]
        changes += [dict(events=[dict(sequence=1, rtt_us=value), dict(sequence=2, rtt_us=10)])
                    for value in (0, -1, float('nan'), float('inf'))]
        for change in changes:
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                self.summarize(dict(self.row, **change))

    def test_partial_matrix_is_marked_incomplete(self):
        summary = self.summarize(expected=2)
        self.assertFalse(summary['complete'])
        self.assertEqual(summary['passed_runs'], 1)
        failed = dict(self.run, status='failed')
        summary = self.summarize(runs=[self.run, failed], expected=2)
        self.assertFalse(summary['complete'])
        self.assertEqual(summary['completed_events'], 2)


if __name__ == '__main__':
    unittest.main()

class ResumeAcceptance(unittest.TestCase):
    def fixture(self):
        current = dict(status='running', arguments=dict(samples=5,retries=1,resume=True),
            binary=dict(sha256='binary'), libraries_sha256={'core':'core'}, cpu_affinity=[4,6],
            ros_packages={'rclcpp':'version'}, expected_runs=1, started_at_utc='new',
            source_sha256={'tests/performance/run_cpp_baseline.py':'new','payload.cpp':'fixed'},
            runs=[],failed_attempts=[])
        previous=copy.deepcopy(current)
        previous.update(status='failed',started_at_utc='old')
        previous['arguments'].update(retries=0,resume=False)
        previous['source_sha256']['tests/performance/run_cpp_baseline.py']='old'
        previous['runs']=[dict(status='passed',repeat=1),dict(status='failed',repeat=2)]
        return current,previous

    def test_resume_preserves_failures_and_records_orchestration_revision(self):
        current,previous=self.fixture()
        result=baseline.resume_measurements(current,previous)
        self.assertEqual(result['started_at_utc'],'old')
        self.assertEqual(result['runs'],[dict(status='passed',repeat=1)])
        self.assertEqual(result['failed_attempts'],[dict(status='failed',repeat=2)])
        self.assertEqual(result['resumes'][0]['source_changes'],['tests/performance/run_cpp_baseline.py'])
        self.assertEqual(previous['runs'][1]['status'],'failed')

    def test_resume_rejects_changed_workload_binary_affinity_or_payload(self):
        for category in ('arguments','binary','cpu_affinity','source_sha256'):
            current,previous=self.fixture()
            if category=='arguments':current[category]['samples']=6
            elif category=='binary':current[category]['sha256']='different'
            elif category=='cpu_affinity':current[category]=[4,8]
            else:current[category]['payload.cpp']='different'
            with self.subTest(category=category),self.assertRaises(RuntimeError):
                baseline.resume_measurements(current,previous)
