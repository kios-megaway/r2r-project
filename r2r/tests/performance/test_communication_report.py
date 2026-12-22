"""Acceptance decisions must use all requested metrics and the stronger RMW."""
import copy
from pathlib import Path
import sys
import tempfile
from unittest.mock import patch
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import report_communication as report


class CommunicationAcceptance(unittest.TestCase):
    def summary(self):
        result = dict(cases={})
        for label in report.MAIN_LABELS:
            metrics = dict(p50_us=100, p95_us=120, completions_per_s=1000)
            if label == 'r2r-cpp':
                metrics.update(p50_us=40, p95_us=50, completions_per_s=2500)
            elif label == 'r2r-python':
                metrics.update(p50_us=45, p95_us=55, completions_per_s=2300)
            result['cases'][label+'/topic/256/window1/threads1'] = dict(metrics={
                name:dict(median=value) for name,value in metrics.items()})
        return result

    def test_all_goals_pass_only_when_all_individual_metrics_pass(self):
        decision = report.evaluate(self.summary())
        self.assertTrue(decision['goal_met'])
        self.assertEqual(len(decision['decisions']), 15)
        self.assertTrue(all(row['passed'] for row in decision['decisions']))

    def test_better_ros_backend_is_selected_per_metric(self):
        summary = self.summary()
        summary['cases']['rmw_fastrtps_cpp-cpp/topic/256/window1/threads1']['metrics']['p50_us']['median'] = 10
        summary['cases']['rmw_cyclonedds_cpp-cpp/topic/256/window1/threads1']['metrics']['completions_per_s']['median'] = 10000
        decision = report.evaluate(summary)
        self.assertFalse(decision['goal_met'])
        rows = [row for row in decision['decisions'] if row['goal']=='close_to_ros_cpp']
        self.assertTrue(all(row['reference_backend']=='rmw_fastrtps_cpp' for row in rows if row['metric']=='p50_us'))
        self.assertTrue(all(row['reference_backend']=='rmw_cyclonedds_cpp' for row in rows if row['metric']=='completions_per_s'))
        self.assertTrue(all(not row['passed'] for row in rows if row['metric']!='p95_us'))

    def test_python_cpp_tail_failure_is_not_hidden_by_median(self):
        summary = self.summary()
        summary['cases']['r2r-python/topic/256/window1/threads1']['metrics']['p95_us']['median']=100
        decision=report.evaluate(summary)
        self.assertFalse(decision['groups']['python_cpp_parity/R2R Python']['goal_met'])
        self.assertFalse(next(row for row in decision['decisions'] if row['goal']=='python_cpp_parity' and row['metric']=='p95_us')['passed'])

    def test_fixed_business_work_is_excluded_from_speedup_acceptance(self):
        summary=self.summary()
        for key,value in list(summary['cases'].items()):
            label=key.split('/')[0]
            summary['cases'][label+'/action_feedback/16/window1/threads1']=copy.deepcopy(value)
            summary['cases'][label+'/action_cancel/16/window1/threads1']=copy.deepcopy(value)
        decision=report.evaluate(summary)
        self.assertEqual(len(decision['decisions']),15)
        self.assertTrue(all(row['case'].startswith('topic/') for row in decision['decisions']))

    def test_topic_only_matrix_renders_without_requiring_service_or_action(self):
        summary = self.summary()
        summary.update(passed_runs=18, expected_runs=18, completed_events=6000, complete=True)
        for entry in summary['cases'].values():
            entry.update(repeats=3, samples_per_repeat=1000)
        manifest = dict(date='2026-12-01', source_head='test', source_sha256={}, libraries_sha256={},
            arguments=dict(repeats=3, cases=['topic'], sizes=[256], windows=[1], retries=0),
            cpu_affinity=[0], cpu_model='test CPU', platform='Linux', python=dict(version='Python test'),
            failed_attempts=[], resumes=[])
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory)
            with patch.object(report, 'load', return_value=(manifest, summary)):
                report.render(out/'measurements', None, out/'report')
            text = (out/'report/REPORT.md').read_text()
            self.assertIn('| topic | 256 |', text)
            self.assertNotIn('| service |', text)
            self.assertNotIn('| action_short |', text)
            self.assertIn('最多 0 次全新进程重试', text)
            self.assertTrue((out/'report/metrics.csv').is_file())


if __name__=='__main__':
    unittest.main()
