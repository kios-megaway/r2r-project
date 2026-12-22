import copy
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'r2r_core/python_runtime'))
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from r2r.operations import OperationPipeline
from r2r.observations import (ObservationWriter, project_episodes, read_source,
                              encoded, validate_envelope)
from episodes import attach_evidence, finite_episode, from_session_report


class ObservationsTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        (self.root / 'session').mkdir()
        self.steps = [{'step_id': 'pick', 'milestone': 'verify'}, {'step_id': 'pack'}]
        self.writer = ObservationWriter(self.root, 'session', 'coordinator', 'demo', self.steps)
        self.path = self.root / 'session/coordinator.observations.jsonl'
        self.commands = []
        self.clock = 0
        self.pipe = OperationPipeline('session', self.steps,
            lambda service, command: self.commands.append(command) or True,
            self.writer.write, clock=lambda: self.clock, require_protocol=True)
        for service in ('pick', 'verify', 'pack'):
            self.pipe.handle(dict(schema_version='r2r.operation.v1', session_id='session',
                status='READY', service_id=service, instance_id=service + '_instance',
                operation_protocol='r2r.operation.v1'))

    def tearDown(self):
        self.writer.close()
        self.temp.cleanup()

    def result(self, status='OPERATION_COMPLETED', **data):
        command = self.commands[-1]
        return dict({k: v for k, v in command.items() if k != 'payload'}, status=status, data=data)

    def complete(self, request='order'):
        self.pipe.submit(request, {'arbitrary': [1, 'goal', {'custom': True}]})
        self.pipe.handle(self.result(held=True))
        self.pipe.handle(self.result(verdict='PASS', evaluation_id='eval_test'))
        self.pipe.handle(self.result())

    def episodes(self):
        rows, issues = read_source(self.path)
        return project_episodes(rows, issues=issues)

    def test_success_is_request_scoped_not_whole_task_verified(self):
        self.complete()
        ep = self.episodes()[0]
        self.assertEqual(ep['execution']['status'], 'COMPLETED')
        self.assertEqual(ep['integrity']['event_chain'], 'complete')
        self.assertEqual(ep['verification']['coverage'], 'partial')
        self.assertEqual(ep['verification']['checks'][0]['verdict'], 'PASS')
        self.assertEqual(ep['learning']['eligibility'], 'diagnostic_only')
        self.assertNotIn('arbitrary', json.dumps(ep))
        self.assertEqual(len(self.commands), 3)

    def test_failed_action_has_not_evaluated_milestone(self):
        self.pipe.submit('order', {})
        self.pipe.handle(self.result('OPERATION_FAILED'))
        ep = self.episodes()[0]
        self.assertEqual(ep['execution']['status'], 'FAILED')
        self.assertEqual(ep['verification']['checks'][0]['verdict'], 'NOT_EVALUATED')
        self.assertEqual(len(self.commands), 1)

    def test_failed_verdict_is_not_evaluator_error(self):
        self.pipe.submit('order', {})
        self.pipe.handle(self.result())
        self.pipe.handle(self.result(verdict='FAIL', evaluation_id='eval_test'))
        ep = self.episodes()[0]
        self.assertEqual(ep['verification']['checks'][0]['verdict'], 'FAIL')
        self.assertEqual(ep['execution']['status'], 'FAILED')
        self.assertEqual(len(self.commands), 2)

    def test_evaluator_error_is_separate(self):
        self.pipe.submit('order', {}); self.pipe.handle(self.result())
        self.pipe.handle(self.result('OPERATION_FAILED', evaluation_id='eval_error'))
        self.assertEqual(self.episodes()[0]['verification']['checks'][0]['verdict'], 'ERROR')

    def test_duplicate_and_conflict_do_not_add_support_or_advance(self):
        self.pipe.submit('order', {})
        result = self.result(); self.pipe.handle(result)
        for _ in range(10): self.pipe.handle(result)
        changed = copy.deepcopy(result); changed['status'] = 'OPERATION_FAILED'
        self.pipe.handle(changed)
        ep = self.episodes()[0]
        self.assertEqual(ep['deliveries']['duplicate'], 10)
        self.assertEqual(ep['deliveries']['conflict'], 1)
        self.assertEqual(ep['integrity']['event_chain'], 'incomplete')
        self.assertEqual(len(self.commands), 2)

    def test_late_success_does_not_reverse_unknown_or_cancel(self):
        for cancel in (True, False):
            if not cancel:
                # New independent coordinator/source; no in-place resume.
                self.writer.close(); self.tearDown(); self.setUp()
            self.pipe.submit('order', {}); result = self.result()
            if cancel: self.pipe.cancel()
            else: self.clock = 40; self.pipe.tick()
            self.pipe.handle(result)
            ep = self.episodes()[0]
            self.assertEqual(ep['execution']['status'], 'CANCELLED' if cancel else 'UNKNOWN')
            self.assertEqual(ep['deliveries']['late'], 1)
            self.assertEqual(len(self.commands), 1)

    def test_two_requests_are_two_records_actor_is_not_session_terminal(self):
        self.complete('first'); self.complete('second')
        episodes = self.episodes()
        self.assertEqual(len(episodes), 2)
        self.assertNotEqual(episodes[0]['episode_id'], episodes[1]['episode_id'])
        self.assertFalse(self.pipe.poisoned)
        before = len(self.commands)
        self.pipe.submit('second', {'arbitrary': [1, 'goal', {'custom': True}]})
        self.assertEqual(len(self.commands), before)
        self.assertEqual(len(self.episodes()), 2)

    def test_wrong_ready_protocol_fails_closed_only_when_opted_in(self):
        p = OperationPipeline('session', ['pick'], lambda *a: None, lambda e: None, require_protocol=True)
        p.handle(dict(schema_version='r2r.operation.v1', session_id='session', service_id='pick',
                      instance_id='epoch', status='READY'))
        self.assertTrue(p.poisoned)
        with self.assertRaises(RuntimeError): p.submit('request', {})

    def test_replay_is_idempotent_and_gap_conflict_is_visible(self):
        self.complete()
        rows, issues = read_source(self.path)
        expected = project_episodes(rows)
        self.assertEqual(project_episodes(rows + rows), expected)
        self.assertEqual(project_episodes(rows[:3] + rows[4:])[0]['integrity']['event_chain'], 'incomplete')
        conflict = copy.deepcopy(rows[-1]); conflict['source_timestamp_ms'] += 1
        self.assertIn('delivery_conflict', project_episodes(rows + [conflict])[0]['learning']['reasons'])

    def test_truncated_tail_unknown_source_and_quota(self):
        self.complete(); self.writer.close()
        with self.path.open('ab') as stream: stream.write(b'{"partial":')
        rows, issues = read_source(self.path)
        self.assertIn('partial_record', issues)
        self.assertEqual(project_episodes(rows, issues=issues)[0]['integrity']['event_chain'], 'incomplete')
        other = copy.deepcopy(rows[-1]); other['reporter_instance_id'] = 'other'
        self.assertIn('source_identity_conflict', project_episodes(rows + [other])[0]['learning']['reasons'])

    def test_writer_refuses_restart_symlink_and_oversize_before_dispatch(self):
        with self.assertRaises(FileExistsError):
            ObservationWriter(self.root, 'session', 'coordinator', 'demo', self.steps)
        (self.root / 'alias').symlink_to(self.root / 'session', target_is_directory=True)
        with self.assertRaises(OSError): ObservationWriter(self.root, 'alias', 'other', 'demo', self.steps)
        with patch('r2r.observations.MAX_SOURCE', self.writer.size):
            with self.assertRaises(ValueError): self.pipe.submit('order', {})
        self.assertTrue(self.writer.failed)
        self.assertFalse(self.commands)

    def test_disk_error_stops_before_send(self):
        with patch('r2r.observations.os.write', side_effect=OSError('disk full')):
            with self.assertRaises(OSError): self.pipe.submit('order', {})
        self.assertFalse(self.commands)
        self.assertTrue(self.writer.failed)

    def test_invalid_and_duplicate_json_keys_are_not_silently_accepted(self):
        self.complete(); self.writer.close()
        with self.path.open('ab') as f: f.write(b'{"source_seq":1,"source_seq":2}\n')
        _, issues = read_source(self.path)
        self.assertIn('invalid_record', issues)
        rows, _ = read_source(self.path); rows[0]['source_seq'] = True
        with self.assertRaises(ValueError): validate_envelope(rows[0])

    def test_invalid_request_rejection_is_observable_without_poisoning_audit(self):
        from r2r.operations import result_event
        self.writer.write(result_event('session','REJECTED','request',request_id='../invalid',message='ValueError'))
        self.complete()
        self.assertFalse(self.writer.failed)
        self.assertEqual(len(self.episodes()),1)

    def test_report_pages_must_be_complete_before_projection(self):
        rows, _ = read_source(self.path)
        report = {'business': {'schema_version': 'r2r.business-page.v1', 'from_start': True,
                 'next_cursor': 'next', 'observations': rows}}
        with self.assertRaises(ValueError): from_session_report(report)

    def make_evidence(self, ep):
        artifacts = self.root / 'evidence'; folder = artifacts / 'eval_test'; folder.mkdir(parents=True)
        action = next(o for o in ep['operations'] if o['phase'] == 'action')
        verify = next(o for o in ep['operations'] if o['phase'] == 'milestone')
        image = b'fixture-not-camera'; (folder / 'image.png').write_bytes(image)
        report = dict(schema_version='r2r.milestone.v2', session_id='session', logical_step_id='pick',
            evaluation_id='eval_test', verdict='PASS', error_code=None,
            criteria=[{'id': 'held', 'verdict': 'PASS'}], model={'id': 'fixture', 'revision': None},
            operation=dict(request_id='order', operation_id=verify['operation_id'],
                           action_operation_id=action['operation_id'], action_instance_id=action['instance_id']),
            image={'mime_type': 'image/png'}, observation={'image_sha256': hashlib.sha256(image).hexdigest()})
        (folder / 'evaluation.json').write_text(json.dumps(report))
        return artifacts, folder, report

    def test_evidence_links_to_request_action_and_verifier_not_latest_image(self):
        self.complete(); ep = self.episodes()[0]; artifacts, folder, report = self.make_evidence(ep)
        attach_evidence([ep], artifacts)
        self.assertEqual(ep['integrity']['evidence'], 'available')
        self.assertEqual(ep['verification']['verified_steps'], ['pick'])
        self.assertEqual(ep['learning']['eligibility'], 'diagnostic_only')
        (folder / 'image.png').write_bytes(b'replaced')
        attach_evidence([ep], artifacts)
        self.assertEqual(ep['integrity']['evidence'], 'missing')
        self.assertFalse(ep['verification']['verified_steps'])

    def test_evidence_wrong_request_or_path_is_rejected(self):
        self.complete(); ep = self.episodes()[0]; artifacts, folder, report = self.make_evidence(ep)
        report['operation']['request_id'] = 'other'
        (folder / 'evaluation.json').write_text(json.dumps(report))
        attach_evidence([ep], artifacts)
        self.assertEqual(ep['integrity']['evidence'], 'missing')
        ep['verification']['checks'][0]['evaluation_id'] = '../secret'
        attach_evidence([ep], artifacts)
        self.assertEqual(ep['integrity']['evidence'], 'missing')

    def test_finite_gate_continue_is_not_semantic_pass(self):
        report = {'summary': {'session_id': 'finite', 'status': 'COMPLETED'}, 'events': [
            {'session_id': 'finite', 'status': 'COMPLETED', 'result': {'milestone': {
                'evaluation_id': 'eval_fail', 'logical_step_id': 'pick', 'verdict': 'FAIL', 'released': True}}}]}
        ep = finite_episode(report)[0]
        self.assertEqual(ep['execution']['status'], 'COMPLETED')
        self.assertEqual(ep['verification']['checks'][0]['verdict'], 'FAIL')
        self.assertEqual(ep['integrity']['event_chain'], 'unknown')
        self.assertEqual(ep['learning']['eligibility'], 'diagnostic_only')

    def test_completed_without_milestone_is_not_verified(self):
        report = {'summary': {'session_id': 'finite', 'status': 'COMPLETED'}, 'events': []}
        self.assertEqual(finite_episode(report)[0]['verification']['coverage'], 'none')

class ObservationBoundaryTests(unittest.TestCase):
    def test_two_coordinators_same_request_have_different_identity(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root); (root / 'session').mkdir()
            episodes = []
            for coordinator in ('first', 'second'):
                writer = ObservationWriter(root, 'session', coordinator, coordinator, [{'step_id': 'act'}])
                commands = []
                p = OperationPipeline('session', ['act'], lambda s, c: commands.append(c) or True, writer.write)
                p.handle(dict(schema_version='r2r.operation.v1',session_id='session',service_id='act',instance_id='epoch',status='READY'))
                p.submit('same_request', {})
                result = {k:v for k,v in commands[-1].items() if k != 'payload'}
                p.handle(dict(result,status='OPERATION_COMPLETED',data={}))
                writer.close()
                records, issues = read_source(root / 'session' / (coordinator + '.observations.jsonl'))
                episodes.extend(project_episodes(records,issues=issues))
            self.assertEqual(len(episodes),2)
            self.assertNotEqual(episodes[0]['episode_id'],episodes[1]['episode_id'])

    def test_source_without_terminal_does_not_claim_complete(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root);(root / 'session').mkdir()
            writer=ObservationWriter(root,'session','coordinator','channel',[{'step_id':'pick'}])
            p=OperationPipeline('session',['pick'],lambda *args:True,writer.write)
            p.handle(dict(schema_version='r2r.operation.v1',session_id='session',service_id='pick',instance_id='epoch',status='READY'))
            p.submit('order',{});writer.close()
            records,issues=read_source(root/'session/coordinator.observations.jsonl')
            ep=project_episodes(records,issues=issues)[0]
            self.assertEqual(ep['execution']['status'],'RUNNING')
            self.assertEqual(ep['integrity']['event_chain'],'unknown')
            self.assertIn('request_not_terminal',ep['learning']['reasons'])

    def test_cli_export_never_overwrites_or_creates_training_labels(self):
        import subprocess
        with tempfile.TemporaryDirectory() as root:
            root=Path(root)
            source=root/'session.json';output=root/'episodes.jsonl'
            source.write_text(json.dumps({'summary':{'session_id':'finite','status':'COMPLETED'},'events':[]}))
            script=Path(__file__).resolve().parents[1]/'episodes.py'
            cmd=[sys.executable,str(script),'--session-report',str(source),'--output',str(output)]
            subprocess.run(cmd,check=True,capture_output=True)
            data=output.read_bytes()
            self.assertEqual(json.loads(data)['learning']['eligibility'],'diagnostic_only')
            self.assertNotEqual(subprocess.run(cmd,capture_output=True).returncode,0)
            self.assertEqual(output.read_bytes(),data)


if __name__ == '__main__':
    unittest.main()
