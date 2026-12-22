import asyncio
import copy
import json
from pathlib import Path
import sys
from types import SimpleNamespace as NS
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from daemon_client import TaskHandle
from request_agent import RequestAgentConfig, RequestAgentLoop

REF = {'id': 'selected', 'revision': 'a'*64, 'canonicalization': 'r2r.typed-json.v1'}


def tool(arguments='{"payload":{"target":"bottle"}}', name='submit_goal'):
    return NS(id='call-1', function=NS(name=name, arguments=arguments))


class Model:
    def __init__(self, calls=None, delay=0):
        self.calls = [tool()] if calls is None else calls
        self.requests = []
        self.delay = delay
        self.chat = NS(completions=NS(create=self.create))

    async def create(self, **kwargs):
        self.requests.append(kwargs)
        if self.delay: await asyncio.sleep(self.delay)
        return NS(choices=[NS(message=NS(content=None, tool_calls=self.calls))])


class Client:
    def __init__(self):
        self.calls = []
        self.terminal = 'COMPLETED'
        self.admission = 'accept'
        self.observation_error = False
        self.ready = True
        self.report_error = False
        self.wrong_result = False
        self.ref = REF

    async def session_report(self, sid, include_events=False):
        # The task deliberately NEVER reaches terminal. A session-wait bug hangs.
        return {'summary': {'session_id': sid, 'status': 'RUNNING', 'flow_ref': self.ref}}

    async def business_report(self, sid, source):
        if self.report_error: raise OSError('audit unavailable')
        return await self.session_report(sid)

    async def call(self, command, params):
        self.calls.append((command, copy.deepcopy(params)))
        if command == 'submit_goal':
            if self.admission == 'lost': raise OSError('lost after possible dispatch')
            if self.admission == 'busy': return {'accepted': False, 'code': 'BUSY'}
            return {'accepted': True}
        if command != 'goal_status': raise AssertionError('unexpected command '+command)
        if 'request_id' not in params:
            return {'ready': self.ready, 'busy': False, 'state': 'READY' if self.ready else 'INITIALIZING'}
        if self.observation_error: raise OSError('observation disconnected')
        return dict(params, scope='request', status=self.terminal,
                    **({'request_id': 'other'} if self.wrong_result else {}))


class RequestAgentTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.client = Client()
        self.model = Model()
        self.cfg = RequestAgentConfig('fixture', ready_timeout_s=.01, result_timeout_s=.01)

    def agent(self, **kwargs):
        return RequestAgentLoop(self.cfg, TaskHandle(self.client, 'session'), self.model,
                                goal_instructions='payload.target is the object requested.', **kwargs)

    def submits(self):
        return [p for c,p in self.client.calls if c == 'submit_goal']

    async def test_request_terminal_not_session_terminal(self):
        result = await asyncio.wait_for(self.agent().run('pick bottle', request_id='order-1'), 1)
        self.assertEqual(result.status, 'COMPLETED')
        self.assertEqual(result.flow_ref, REF)
        self.assertEqual(len(self.submits()), 1)
        self.assertEqual(self.submits()[0]['request_id'], 'order-1')
        self.assertEqual([t['function']['name'] for t in self.model.requests[0]['tools']], ['submit_goal'])
        self.assertEqual(result.messages[-1]['role'], 'tool')
        record = result.to_record()
        self.assertEqual(record['schema_version'], 'r2r.goal-run.v1')
        self.assertEqual(record['learning']['eligibility'], 'diagnostic_only')
        self.assertIsNone(record['auto_reward'])
        record['flow_ref']['id'] = 'changed'
        self.assertEqual(result.flow_ref, REF)

    async def test_terminal_failure_cancellation_unknown_do_not_replan(self):
        for terminal in ('FAILED', 'CANCELLED', 'UNKNOWN'):
            with self.subTest(terminal=terminal):
                self.client.terminal = terminal
                result = await self.agent().run('pick', request_id=terminal)
                self.assertEqual(result.status, terminal)
        self.assertEqual(len(self.submits()), 3)
        self.assertEqual(len(self.model.requests), 3)

    async def test_lost_admission_then_readonly_reconnect(self):
        self.client.admission = 'lost'
        agent = self.agent()
        result = await agent.run('pick', request_id='stable-id')
        self.assertEqual(result.status, 'UNKNOWN')
        resumed = await agent.observe(request_id='stable-id')
        self.assertEqual(resumed.status, 'COMPLETED')
        self.assertEqual(len(self.submits()), 1)
        self.assertEqual(len(self.model.requests), 1)

    async def test_busy_rejected_not_execution_failure(self):
        self.client.admission = 'busy'
        result = await self.agent().run('pick', request_id='r')
        self.assertEqual(result.status, 'REJECTED')
        self.assertEqual(result.result['code'], 'BUSY')
        self.assertEqual(len(self.submits()), 1)

    async def test_observation_loss_timeout_and_eviction_stay_unknown(self):
        for mode in ('disconnected', 'RUNNING', 'NOT_FOUND'):
            self.client.observation_error = mode == 'disconnected'
            self.client.terminal = mode
            result = await self.agent().run('pick', request_id='r')
            self.assertEqual(result.status, 'UNKNOWN')
            self.assertIsNone(result.result)
        self.assertEqual(len(self.submits()), 3)

    async def test_readiness_and_expected_revision_fail_before_model(self):
        self.client.ready = False
        result = await self.agent().run('pick', request_id='r')
        self.assertEqual(result.status, 'NOT_SUBMITTED')
        self.client.ready = True
        result = await self.agent(expected_flow_ref=dict(REF, revision='b'*64)).run('pick', request_id='r')
        self.assertEqual(result.status, 'NOT_SUBMITTED')
        self.assertFalse(self.model.requests)
        self.assertFalse(self.submits())

    async def test_reject_ambiguous_tools_and_invalid_json_before_dispatch(self):
        invalid = [[], [tool(), tool()], [tool(name='submit_plan')], [tool('not-json')],
                   [tool('{"payload":{},"plan":{}}')], [tool('{"payload":[],"payload":{}}')],
                   [tool('{"payload":[]}')], [tool('{"payload":{"x":NaN}}')],
                   [tool(json.dumps({'payload': {'large':'x'*32769}}))]]
        for calls in invalid:
            self.model.calls = calls
            result = await self.agent().run('pick', request_id='r')
            self.assertEqual(result.status, 'NOT_SUBMITTED')
        self.assertFalse(self.submits())

    async def test_invalid_identifier_before_network_or_model(self):
        with self.assertRaises(ValueError): await self.agent().run('pick', request_id='../invalid')
        self.assertFalse(self.client.calls)
        self.assertFalse(self.model.requests)

    async def test_model_timeout_cannot_dispatch(self):
        self.model.delay = .1
        self.cfg.model_timeout_s = .01
        result = await self.agent().run('pick', request_id='r')
        self.assertEqual(result.status, 'NOT_SUBMITTED')
        self.assertFalse(self.submits())

    async def test_model_error_and_synchronous_client(self):
        def broken(**kwargs): raise OSError('model unavailable')
        self.model.chat.completions.create = broken
        self.assertEqual((await self.agent().run('pick', request_id='r')).status, 'NOT_SUBMITTED')
        self.assertFalse(self.submits())
        self.model.chat.completions.create = lambda **kw: NS(choices=[NS(message=NS(content=None, tool_calls=[tool()]))])
        self.assertEqual((await self.agent().run('pick', request_id='r')).status, 'COMPLETED')

    async def test_report_loss_does_not_change_observed_action_result(self):
        self.client.report_error = True
        result = await self.agent().run('pick', request_id='r')
        self.assertEqual(result.status, 'COMPLETED')
        self.assertIsNone(result.episode)
        self.assertEqual(result.diagnostics[-1]['stage'], 'audit')

    async def test_only_matching_request_episode_is_attached(self):
        def ep(sid, rid): return {'identity': {'session_id': sid, 'request_id': rid, 'coordinator_step_id': 'r2r_task_service'}}
        with patch('request_agent.from_session_report', return_value=[ep('session','other'), ep('other','r'), ep('session','r')]):
            result = await self.agent().run('pick', request_id='r')
        self.assertEqual(result.episode, ep('session', 'r'))

    async def test_mismatched_result_identity_is_not_success(self):
        self.client.wrong_result = True
        result = await self.agent().run('pick', request_id='r')
        self.assertEqual(result.status, 'UNKNOWN')

    async def test_legacy_unversioned_task_not_given_invented_revision(self):
        self.client.ref = None
        result = await self.agent().run('pick', request_id='r')
        self.assertEqual(result.status, 'COMPLETED')
        self.assertIsNone(result.flow_ref)

    async def test_cancelled_client_does_not_cancel_robot_or_resubmit(self):
        self.client.terminal = 'RUNNING'
        self.cfg.result_timeout_s = 10
        running = asyncio.create_task(self.agent().run('pick', request_id='saved-id'))
        for _ in range(50):
            if self.submits(): break
            await asyncio.sleep(.002)
        running.cancel()
        with self.assertRaises(asyncio.CancelledError): await running
        self.assertEqual(len(self.submits()), 1)
        self.assertNotIn('cancel', [c for c,p in self.client.calls])


if __name__ == '__main__': unittest.main()
