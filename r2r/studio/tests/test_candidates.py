import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from runtime_bridge import Bridge
from candidates import Candidates, Store, diff
from flow_assets import make_lock, prepare_plan, verify_lock, digest
from task_operations import SERVICE


def fixture(milestone=False):
    plan = {'id': 'candidate_demo', 'operations': {'steps': ['pick']}, 'steps': [
        {'step_id': 'pick', 'action': 'Test.Pick', 'params': {'speed': 1.0}}]}
    specs = [{'id': name, 'spec_declared': True, 'resident': True, 'args': []}
             for name in ['Test.Pick', SERVICE]]
    if milestone:
        plan['steps'].append({'step_id': 'verify_pick', 'action': 'Test.Verify'})
        plan['operations']['steps'] = [{'step_id': 'pick', 'milestone': 'verify_pick'}]
        specs.append({'id': 'Test.Verify', 'spec_declared': True, 'resident': True, 'args': []})
    return make_lock(plan, 'pick_flow', specs)


class Target:
    def __init__(self, lock):
        self.lock = lock
        self.calls = []
        self.valid = True
        self.ready = True
        self.status = 'COMPLETED'
        self.sid = 'test_session'
        self.rid = None
        self.checks = []
        self.lose_start = self.lose_submit = False
        self.accepted = True
        self.context = ''
        self.wrong_ref = False
        self.reports_fail = False

    def episode(self, sid, rid):
        return {'episode_id': 'ep_' + rid, 'identity': {'session_id': sid, 'request_id': rid},
                'flow_ref': verify_lock(self.lock), 'execution': {'status': self.status},
                'integrity': {'event_chain': 'complete'}, 'verification': {'checks': self.checks}, 'operations': [], 'goal': {'not_persisted': 'private'}}

    async def dispatch(self, command, p):
        self.calls.append((command, copy.deepcopy(p)))
        if command == 'validate': return {'valid': self.valid, 'errors': [] if self.valid else ['bad config']}
        if command == 'start':
            self.lock = p['plan']['metadata']['flow_lock']; self.context = p['context_id']
            if self.lose_start: raise TimeoutError()
            return {'session_id': self.sid}
        if command == 'sessions': return {'sessions': [{'session_id': self.sid, 'context_id': self.context}]}
        if command == 'status': return {'session_id': self.sid, 'ready': self.ready, 'busy': False}
        if command == 'submit':
            self.rid = p['request_id']
            if self.lose_submit: raise TimeoutError()
            return {'accepted': self.accepted, 'session_id': self.sid, 'request_id': self.rid}
        if command == 'result': return {'session_id': self.sid, 'request_id': self.rid, 'scope': 'request', 'status': self.status}
        if command == 'report':
            if self.reports_fail: raise TimeoutError()
            sid = p['session_id']
            episodes = [self.episode(sid, rid) for rid in (['r1', 'r2'] if sid == 'original' else [self.rid])]
            ref = verify_lock(self.lock)
            if self.wrong_ref: ref = dict(ref, revision='0' * 64)
            return {'summary': {'session_id': sid, 'flow_ref': ref}, 'episodes': episodes}
        raise AssertionError(command)


class CandidateTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.lock = fixture()
        self.source = Target(self.lock)
        self.target = Target(self.lock)
        self.db = Path(self.tmp.name) / 'candidates.sqlite'
        self.service = Candidates(self.db, self.source, {'sim': {'label': 'Local fixture', 'kind': 'simulation',
                                                              'identity': 'fixture1', 'bridge': self.target}})

    async def create(self, **changes):
        p = {'plan_text': json.dumps(prepare_plan(self.lock)), 'session_id': 'original', 'request_ids': ['r1', 'r2']}
        p.update(changes)
        self.detail = await self.service.dispatch('candidate_create', p)
        self.cid = self.detail['candidate']['id']; self.vid = self.detail['versions'][-1]['id']
        return self.detail

    async def command(self, command, **kwargs):
        self.detail = await self.service.dispatch(command, kwargs)
        return self.detail

    async def check_run(self):
        args = {'candidate_id': self.cid, 'version_id': self.vid, 'environment_id': 'sim'}
        await self.command('candidate_check', **args)
        await self.command('candidate_run', **args, confirmed=True)
        return self.detail['attempts'][-1]['id']

    async def test_create_copies_verified_sources_preserves_original_and_typed_numbers(self):
        before = digest(self.lock)
        data = await self.create()
        self.assertEqual(digest(self.lock), before)
        self.assertEqual(len(data['candidate']['origins']), 2)
        self.assertNotIn('private', json.dumps(data))
        self.assertIn('speed: 1.0', data['versions'][0]['plan_text'])
        self.assertEqual(self.target.calls, [])
        self.assertEqual([c for c, _ in self.source.calls], ['report'])
        restored = Candidates(self.db, self.source, self.service.environments)
        self.assertEqual(restored.detail(self.cid), data)

    def test_diff_ignores_map_order_but_preserves_sequence_and_number_types(self):
        self.assertEqual(diff({'a': 1, 'b': 2}, {'b': 2, 'a': 1}), '')
        self.assertIn('+  1.0', diff([1], [1.0]))
        self.assertNotEqual(diff(['pick', 'pack'], ['pack', 'pick']), '')

    async def test_export_keeps_typed_lock_and_is_read_only(self):
        await self.create()
        exported = await self.service.dispatch('candidate_export', {'candidate_id': self.cid})
        self.assertIn('"speed": 1.0', exported['content'])
        report = json.loads(exported['content'])
        self.assertEqual(verify_lock(report['versions'][0]['lock']), verify_lock(self.lock))
        self.assertEqual(report['verification'][self.vid]['runtime']['status'], 'UNTESTED')
        self.assertFalse(self.target.calls)

    async def test_reject_wrong_original_missing_duplicate_and_unversioned_requests(self):
        for changes in ({'request_ids': []}, {'request_ids': ['r1', 'r1']}, {'request_ids': ['missing']},
                        {'plan_text': json.dumps(self.lock['plan'])}):
            with self.subTest(changes=changes), self.assertRaises(ValueError): await self.create(**changes)
        self.source.wrong_ref = True
        with self.assertRaises(ValueError): await self.create()
        self.source.wrong_ref = False
        p = prepare_plan(self.lock); p['steps'][0]['params']['speed'] = 99
        with self.assertRaises(ValueError): await self.create(plan_text=json.dumps(p))
        self.assertEqual(self.service.store.all('candidates'), [])

    async def test_immutable_versions_diff_stale_writes_and_no_implicit_validation(self):
        await self.create(); old = copy.deepcopy(self.detail['versions'][0])
        changed = old['plan_text'].replace('speed: 1.0', 'speed: 2.0')
        await self.command('candidate_save', candidate_id=self.cid, parent_version=self.vid, plan_text=changed)
        current = self.detail['versions'][-1]
        self.assertEqual(self.detail['versions'][0], old)
        self.assertNotEqual(current['lock']['revision'], self.lock['revision'])
        self.assertIn('+        "speed": 2.0', current['diff_base'])
        self.assertEqual(self.detail['attempts'], [])
        with self.assertRaisesRegex(ValueError, 'reload'):
            await self.command('candidate_save', candidate_id=self.cid, parent_version=self.vid, plan_text=changed)
        self.assertFalse(self.target.calls)

    async def test_invalid_config_secrets_unknown_primitives_and_cross_candidate_version(self):
        await self.create(); cid, vid = self.cid, self.vid
        for value in ('[1]', 'a: 1\na: 2', 'steps: &x []\noperations: *x',
                      self.detail['versions'][0]['plan_text'].replace('speed: 1.0', 'api_key: secret'),
                      self.detail['versions'][0]['plan_text'].replace('Test.Pick', 'Test.Unknown')):
            with self.subTest(value=value), self.assertRaises(ValueError):
                await self.command('candidate_save', candidate_id=cid, parent_version=vid, plan_text=value)
        await self.create()
        with self.assertRaises(ValueError):
            await self.command('candidate_check', candidate_id=self.cid, version_id=vid, environment_id='sim')

    async def test_explicit_environment_confirmation_and_static_gate(self):
        await self.create()
        args = {'candidate_id': self.cid, 'version_id': self.vid, 'environment_id': 'sim'}
        for changes in ({'confirmed': False}, {'confirmed': True}, {'confirmed': True, 'environment_id': 'http://evil'}):
            with self.assertRaises(ValueError): await self.command('candidate_run', **(args | changes))
        self.target.valid = False
        await self.command('candidate_check', **args)
        self.assertEqual(self.detail['attempts'][-1]['status'], 'FAILED')
        self.assertFalse(any(c == 'start' for c, _ in self.target.calls))

    async def test_ready_submit_report_bound_to_revision_and_new_revision_untested(self):
        await self.create(); aid = await self.check_run()
        self.assertFalse(any(c == 'submit' for c, _ in self.target.calls))
        self.target.ready = False
        with self.assertRaises(ValueError): await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)
        self.target.ready = True
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['phase'], 'READY')
        await self.command('candidate_submit', attempt_id=aid, payload={'target': 'bottle'}, confirmed=True)
        with self.assertRaises(ValueError): await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['status'], 'PASSED')
        self.assertEqual(self.detail['attempts'][-1]['evidence']['identity']['request_id'], self.target.rid)
        await self.command('candidate_save', candidate_id=self.cid, parent_version=self.vid,
                           plan_text=self.detail['versions'][0]['plan_text'].replace('speed: 1.0', 'speed: 3.0'))
        new_id = self.detail['versions'][-1]['id']
        self.assertFalse(any(a['version_id'] == new_id for a in self.detail['attempts']))

    async def test_lost_start_and_submit_are_query_only_even_after_restart(self):
        await self.create(); self.target.lose_start = True
        aid = await self.check_run()
        self.assertEqual(self.detail['attempts'][-1]['status'], 'UNKNOWN')
        args = {'candidate_id': self.cid, 'version_id': self.vid, 'environment_id': 'sim', 'confirmed': True}
        with self.assertRaisesRegex(ValueError, 'unfinished'): await self.command('candidate_run', **args)
        self.service = Candidates(self.db, self.source, self.service.environments)
        await self.command('candidate_refresh', attempt_id=aid)
        self.target.lose_submit = True
        await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)
        self.service = Candidates(self.db, self.source, self.service.environments)
        with self.assertRaises(ValueError): await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['status'], 'PASSED')
        self.assertEqual([c for c, _ in self.target.calls].count('start'), 1)
        self.assertEqual([c for c, _ in self.target.calls].count('submit'), 1)

    async def test_environment_changes_cannot_query_another_daemon(self):
        await self.create(); aid = await self.check_run()
        self.service.environments['sim']['identity'] = 'different'
        with self.assertRaisesRegex(ValueError, 'configuration changed'):
            await self.command('candidate_refresh', attempt_id=aid)

    async def test_identity_mismatch_and_missing_milestone_do_not_pass(self):
        self.lock = fixture(True); self.source.lock = self.lock
        await self.create(); aid = await self.check_run()
        await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)
        self.target.wrong_ref = True
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['status'], 'UNKNOWN')
        self.target.wrong_ref = False
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['phase'], 'EVIDENCE_INCOMPLETE')
        self.target.checks = [{'logical_step_id': 'pick', 'evaluation_id': 'eval1', 'verdict': 'PASS', 'evidence': 'missing'}]
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['status'], 'UNKNOWN')
        self.target.checks[0]['evidence'] = 'available'
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['status'], 'PASSED')

    async def test_failure_cancellation_rejection_never_pass_or_resubmit(self):
        for status in ('FAILED', 'CANCELLED', 'REJECTED'):
            await self.create(); aid = await self.check_run()
            self.target.status = status
            self.target.accepted = status != 'REJECTED'
            await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)
            await self.command('candidate_refresh', attempt_id=aid)
            self.assertEqual(self.detail['attempts'][-1]['status'], 'FAILED')

    async def test_effect_identities_are_persisted_before_dispatch(self):
        await self.create()
        original = self.target.dispatch
        async def inspected(command, params):
            if command in ('start', 'submit'):
                attempt = self.service.store.all('attempts', self.cid)[-1]
                self.assertEqual(attempt['status'], 'UNKNOWN')
                if command == 'start': self.assertEqual(attempt['context_id'], params['context_id'])
                else:
                    self.assertTrue(attempt['submitted'])
                    self.assertEqual(attempt['request_id'], params['request_id'])
            return await original(command, params)
        self.target.dispatch = inspected
        aid = await self.check_run()
        await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)

    async def test_incomplete_event_chain_cannot_pass_and_static_is_not_tested(self):
        await self.create()
        self.assertEqual(self.detail['verification'][self.vid]['runtime']['status'], 'UNTESTED')
        aid = await self.check_run()
        await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)
        original = self.target.episode
        self.target.episode = lambda *args: dict(original(*args), integrity={'event_chain': 'incomplete'})
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['status'], 'UNKNOWN')
        self.assertEqual(self.detail['verification'][self.vid]['static']['status'], 'PASSED')
        self.assertEqual(self.detail['verification'][self.vid]['runtime']['status'], 'UNKNOWN')

    async def test_report_transport_failure_keeps_known_execution_failure(self):
        await self.create(); aid = await self.check_run()
        await self.command('candidate_submit', attempt_id=aid, payload={}, confirmed=True)
        self.target.status = 'FAILED'; self.target.reports_fail = True
        await self.command('candidate_refresh', attempt_id=aid)
        self.assertEqual(self.detail['attempts'][-1]['status'], 'FAILED')
        self.assertNotIn('evidence', self.detail['attempts'][-1])

    async def test_allowlist_and_disabled_feature(self):
        with self.assertRaises(ValueError): await self.service.dispatch('candidate_delete', {})
        with self.assertRaises(ValueError): await self.service.dispatch('candidate_list', {'token': 'bad'})
        bridge = Bridge('ws://localhost', 'secret', 'long-enough-bridge-test-token')
        with self.assertRaisesRegex(ValueError, '未启用'): await bridge.dispatch('candidate_list', {})
        bridge = Bridge('ws://localhost', 'secret', 'long-enough-bridge-test-token', candidate_db=self.db)
        self.assertEqual((await bridge.dispatch('candidate_list', {}))['environments'], [])

    async def test_environment_configuration_never_returns_credentials(self):
        item = {'id': 'sim', 'label': 'Fixture', 'kind': 'simulation', 'daemon_url': 'ws://localhost:1', 'token_env': 'FIXTURE_TOKEN'}
        with patch.dict('os.environ', FIXTURE_TOKEN='never-return-this-secret'):
            bridge = Bridge('ws://localhost', 'secret', 'long-enough-bridge-test-token', candidate_db=self.db, test_environments=[item])
        listed = await bridge.dispatch('candidate_list', {})
        self.assertEqual(listed['environments'], [{'id': 'sim', 'label': 'Fixture', 'kind': 'simulation'}])
        self.assertNotIn('never-return-this-secret', json.dumps(listed))
        with self.assertRaises(ValueError):
            Bridge('ws://localhost', 'secret', 'long-enough-bridge-test-token', candidate_db=self.db, test_environments=[item | {'kind': 'anything'}])


if __name__ == '__main__': unittest.main()
