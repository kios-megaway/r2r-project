"""Control composition, future events, admission and interruption boundaries."""
import asyncio
import copy
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from workflow import (EventInboxFull, FunctionAdapter, MockAdapter, RunStore, ValidationError,
                      WorkflowRuntime, compile_workflow)
from workflow.events import EventInbox
from workflow.tests.test_workflow import EMPTY, STRING, fixture, schema


def ref(path):
    return {'$ref': path}


def waiting(node_id='answer', correlation=ref('input.value'), seconds=.2):
    return dict(id=node_id, type='wait_event', event='answer', correlation=correlation, timeout_s=seconds)


def wait_fixture():
    w, c, b = fixture()
    w['events'] = {'answer': schema(value=STRING)}
    w['steps'] = [waiting()]
    w['outputs'] = ref('steps.answer')
    return w, c, b


def branch(branch_id, steps, outputs=None, output_schema=None):
    return dict(id=branch_id, steps=steps, output_schema=output_schema or schema(value=STRING),
                outputs=outputs if outputs is not None else {'value': branch_id})


def scoped(steps, **extra):
    return dict(id='guard', type='scope', timeout_s=.1, steps=steps,
                output_schema=schema(value=STRING), outputs={'value': 'normal'}, **extra)


class ControlContracts(unittest.TestCase):
    def test_wait_contract_and_scope_handler_scoping(self):
        w, c, b = wait_fixture()
        w['steps'][0]['event'] = 'undeclared'
        with self.assertRaisesRegex(ValidationError, 'event schema'):
            compile_workflow(w, c, b)
        w, c, b = wait_fixture()
        w['steps'] = [scoped([waiting()], on_timeout={'steps': [], 'outputs': ref('steps.answer')})]
        w['outputs'] = ref('steps.guard')
        with self.assertRaisesRegex(ValidationError, 'unavailable'):
            compile_workflow(w, c, b)

    def test_parallel_cross_branch_reference_and_duplicate_id_rejected(self):
        w, c, b = fixture()
        w['steps'] = [dict(id='p', type='parallel', mode='all', branches=[
            branch('a', [dict(id='echo_a', type='call', capability='echo', inputs=ref('input'))]),
            branch('b', [], outputs=ref('steps.echo_a'))])]
        w['output_schema'] = EMPTY
        w['outputs'] = {}
        with self.assertRaisesRegex(ValidationError, 'unavailable'):
            compile_workflow(w, c, b)
        w['steps'][0]['branches'][1] = branch('a', [])
        with self.assertRaisesRegex(ValidationError, 'duplicate branch'):
            compile_workflow(w, c, b)

    def test_parallel_first_output_types_must_agree(self):
        w, c, b = fixture()
        w['steps'] = [dict(id='p', type='parallel', mode='first', branches=[branch('a', []),
            branch('b', [], outputs=3, output_schema={'type': 'integer'})])]
        w['outputs'] = ref('input')
        with self.assertRaisesRegex(ValidationError, 'incompatible'):
            compile_workflow(w, c, b)

    def test_loop_scope_bound_and_unknown_fields(self):
        for bound in (0, 101, True):
            w, c, b = fixture()
            w['steps'] = [dict(id='loop', type='repeat', count=bound, steps=[], output_schema=EMPTY, outputs={})]
            w['outputs'] = ref('input')
            with self.assertRaisesRegex(ValidationError, 'bound'):
                compile_workflow(w, c, b)
        w, c, b = fixture()
        w['steps'][0]['inputs']['value'] = ref('loop.item')
        with self.assertRaises(ValidationError):
            compile_workflow(w, c, b)
        w, c, b = fixture()
        w['steps'] = [dict(id='loop', type='foreach', items=ref('input.value'), max_items=3,
                           steps=[], output_schema=EMPTY, outputs={})]
        w['outputs'] = ref('input')
        with self.assertRaisesRegex(ValidationError, 'array reference'):
            compile_workflow(w, c, b)

    def test_events_schema_consistent_across_subflows(self):
        w, c, b = wait_fixture()
        other = copy.deepcopy(w)
        other['id'] = 'other'
        other['events']['answer'] = STRING
        other['steps'] = []
        other['outputs'] = ref('input')
        with self.assertRaisesRegex(ValidationError, 'inconsistent'):
            compile_workflow(w, c, b, [other])


class ControlsRuntime(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.store = RunStore(Path(self.tmp.name) / 'runs.sqlite')
        self.runtime = WorkflowRuntime(self.store, {'mock': MockAdapter()})

    async def asyncTearDown(self):
        await self.runtime.close()
        self.store.close()
        self.tmp.cleanup()

    async def started(self, docs=None, inputs=None, key='test'):
        compiled = compile_workflow(*(docs or wait_fixture()))
        return self.runtime.start(compiled, inputs or {'value': 'visitor_a'}, request_key=key)

    async def ready(self, run_id, count=1):
        for _ in range(1000):
            if sum(e['kind'] == 'EVENT_WAITING' for e in self.store.events(run_id, limit=1000)) >= count:
                return
            if self.store.get(run_id)['state'] not in ('PENDING', 'RUNNING'):
                self.fail(self.store.get(run_id))
            await asyncio.sleep(.001)
        self.fail('event wait not ready')

    def publish(self, id='e1', correlation='visitor_a', payload=None, name='answer', **kw):
        return self.runtime.publish_event(name, correlation, payload or {'value': 'yes'}, event_id=id, **kw)

    async def test_future_only_correlation_and_event_identity(self):
        self.publish('past')
        rid = await self.started()
        await self.ready(rid)
        self.publish('other_visitor', 'visitor_b')
        duplicate = self.publish('past')
        self.assertTrue(duplicate['duplicate'])
        await asyncio.sleep(.005)
        self.assertEqual(self.store.get(rid)['state'], 'RUNNING')
        self.publish('future')
        result = await self.runtime.wait(rid)
        self.assertEqual(result['output'], {'value': 'yes'})
        received = [e for e in self.store.events(rid) if e['kind'] == 'EVENT_RECEIVED']
        self.assertEqual(received[0]['payload']['event_id'], 'future')
        self.assertEqual(len(self.runtime.inbox._waiters), 0)

    async def test_run_start_window_accepts_early_confirmation_but_not_old_state(self):
        w, c, b = wait_fixture()
        w['steps'][0]['since'] = 'run_start'
        compiled = compile_workflow(w, c, b)
        self.publish('before_run')
        rid = self.runtime.start(compiled, {'value': 'visitor_a'}, request_key='early')
        self.publish('after_run', payload={'value': 'confirmed'})
        result = await self.runtime.wait(rid)
        self.assertEqual(result['output'], {'value': 'confirmed'})
        received = [e for e in self.store.events(rid) if e['kind'] == 'EVENT_RECEIVED']
        self.assertEqual(received[0]['payload']['event_id'], 'after_run')

    async def test_parallel_does_not_lose_immediate_action_confirmation(self):
        async def press(inputs, context, config):
            self.runtime.publish_event('answer', 'door', {'value': 'open'}, event_id='immediate')
            return {'value': 'pressed'}
        self.runtime.adapters['function'] = FunctionAdapter({'press': press})
        w, c, b = wait_fixture()
        b['capabilities']['echo'] = {'adapter': 'function', 'config': {'handler': 'press'}}
        sensor = waiting('sensor', 'door')
        sensor['since'] = 'run_start'
        w['steps'] = [dict(id='door', type='parallel', mode='all', branches=[
            branch('press', fixture()[0]['steps']),
            branch('sensor', [sensor], ref('steps.sensor'))])]
        w['outputs'] = ref('steps.door.sensor')
        rid = await self.started((w, c, b))
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'COMPLETED', result)
        self.assertEqual(result['output'], {'value': 'open'})

    async def test_event_duplicate_conflict_ttl_and_capacity(self):
        now = [100.0]
        inbox = EventInbox(self.store, capacity=1, clock=lambda: now[0])
        first, created = inbox.publish('answer', 'v', {}, event_id='one', ttl_s=2)
        self.assertTrue(created)
        now[0] = 101
        second, created = inbox.publish('answer', 'v', {}, event_id='one', ttl_s=30)
        self.assertFalse(created)
        self.assertEqual(first['expires'], second['expires'])
        with self.assertRaisesRegex(ValueError, 'different content'):
            inbox.publish('answer', 'v', {'different': True}, event_id='one')
        with self.assertRaises(EventInboxFull):
            inbox.publish('answer', 'v', {}, event_id='two')
        now[0] = 103
        with self.assertRaisesRegex(ValueError, 'expired'):
            inbox.get('one')
        _, created = inbox.publish('answer', 'v', {}, event_id='two')
        self.assertTrue(created)

    async def test_bad_event_payload_fails_at_typed_wait(self):
        rid = await self.started()
        await self.ready(rid)
        self.publish(payload={'value': 1})
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'FAILED')
        self.assertEqual(result['error']['code'], 'CONTRACT_VIOLATION')

    async def test_event_wait_timeout_is_known_failure(self):
        w, c, b = wait_fixture()
        w['steps'][0]['timeout_s'] = .01
        rid = await self.started((w, c, b))
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'FAILED')
        self.assertEqual(result['error']['code'], 'WAIT_TIMEOUT')
        self.assertFalse(self.runtime.inbox._waiters)

    async def test_broadcast_to_existing_waits(self):
        first = await self.started(key='first')
        second = await self.started(key='second')
        await self.ready(first)
        await self.ready(second)
        self.publish()
        self.assertEqual((await self.runtime.wait(first))['state'], 'COMPLETED')
        self.assertEqual((await self.runtime.wait(second))['state'], 'COMPLETED')

    async def test_event_admission_deduplicates_and_rejects_second_visitor(self):
        compiled = compile_workflow(*wait_fixture())
        self.publish('arrival')
        one = self.runtime.admit_event(compiled, {'value': 'visitor_a'}, event_id='arrival',
                                      trigger_id='arrivals', dedup_key='visit_a')
        self.publish('arrival_again')
        duplicate = self.runtime.admit_event(compiled, {'value': 'visitor_a'}, event_id='arrival_again',
                                            trigger_id='arrivals', dedup_key='visit_a')
        self.assertTrue(duplicate['duplicate'])
        self.assertEqual(one['run_id'], duplicate['run_id'])
        self.publish('arrival_b', 'visitor_b')
        two = self.runtime.admit_event(compiled, {'value': 'visitor_b'}, event_id='arrival_b',
                                      trigger_id='arrivals', dedup_key='visit_b')
        self.assertEqual(two, {'accepted': False, 'code': 'BUSY'})
        self.assertEqual(len(self.store.list()), 1)
        await self.ready(one['run_id'])
        self.publish('answer_a')
        await self.runtime.wait(one['run_id'])
        accepted = self.runtime.admit_event(compiled, {'value': 'visitor_b'}, event_id='arrival_b',
                                           trigger_id='arrivals', dedup_key='visit_b')
        self.assertTrue(accepted['accepted'])
        await self.ready(accepted['run_id'])
        self.publish('answer_b', 'visitor_b')
        await self.runtime.wait(accepted['run_id'])

    async def test_admission_unknown_run_holds_capacity(self):
        w, c, b = wait_fixture()
        w['steps'] = fixture()[0]['steps']
        w['outputs'] = ref('steps.first')
        b['capabilities']['echo']['config']['failure'] = 'unknown'
        compiled = compile_workflow(w, c, b)
        self.publish('a')
        first = self.runtime.admit_event(compiled, {'value': 'v'}, event_id='a', trigger_id='t', dedup_key='a')
        self.assertEqual((await self.runtime.wait(first['run_id']))['state'], 'NEEDS_ATTENTION')
        self.publish('b')
        second = self.runtime.admit_event(compiled, {'value': 'v'}, event_id='b', trigger_id='t', dedup_key='b')
        self.assertFalse(second['accepted'])

    async def test_scope_timeout_and_error_handlers_export_typed_values(self):
        for source, handler in [('wait', 'on_timeout'), ('failure', 'on_error')]:
            w, c, b = wait_fixture()
            inner = [waiting(seconds=.5)] if source == 'wait' else fixture()[0]['steps']
            if source == 'failure':
                b['capabilities']['echo']['config']['failure'] = 'failed'
            w['steps'] = [scoped(inner, **{handler: {'steps': [], 'outputs': {'value': handler}}})]
            w['steps'][0]['timeout_s'] = .02
            w['outputs'] = ref('steps.guard')
            rid = await self.started((w, c, b), key=source)
            result = await self.runtime.wait(rid)
            self.assertEqual(result['state'], 'COMPLETED', result)
            self.assertEqual(result['output'], {'value': handler})
            self.assertFalse(self.runtime.inbox._waiters)

    async def test_scope_does_not_catch_unknown_outcome(self):
        w, c, b = fixture()
        b['capabilities']['echo']['config']['failure'] = 'unknown'
        w['steps'] = [scoped(w['steps'], on_error={'steps': [], 'outputs': {'value': 'unsafe'}})]
        w['outputs'] = ref('steps.guard')
        rid = await self.started((w, c, b))
        self.assertEqual((await self.runtime.wait(rid))['state'], 'NEEDS_ATTENTION')
        self.assertFalse(any(e['kind'] == 'SCOPE_HANDLED' for e in self.store.events(rid)))

    async def test_scope_interrupting_external_action_stays_unknown(self):
        async def action(inputs, context, config):
            try:
                await asyncio.sleep(10)
            except asyncio.CancelledError:
                return {'value': 'late_success'}  # Cooperative cancellation is not a device acknowledgement.
        self.runtime.adapters['function'] = FunctionAdapter({'device': action})
        w, c, b = fixture()
        b['capabilities']['echo'] = {'adapter': 'function', 'config': {'handler': 'device'}}
        w['steps'] = [scoped(w['steps'], on_timeout={'steps': [], 'outputs': {'value': 'unsafe'}})]
        w['steps'][0]['timeout_s'] = .01
        w['outputs'] = ref('steps.guard')
        rid = await self.started((w, c, b))
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'NEEDS_ATTENTION')
        self.assertFalse(any(e['kind'] == 'SCOPE_HANDLED' for e in self.store.events(rid)))

    async def test_parallel_all_exports_isolated_branch_results(self):
        w, c, b = fixture()
        w['steps'] = [dict(id='p', type='parallel', mode='all', branches=[
            branch('a', [dict(id='a_wait', type='wait_event', event='answer', correlation='a', timeout_s=.3)], ref('steps.a_wait')),
            branch('b', [dict(id='b_wait', type='wait_event', event='answer', correlation='b', timeout_s=.3)], ref('steps.b_wait'))])]
        w['events'] = {'answer': schema(value=STRING)}
        w['output_schema'] = schema(a=schema(value=STRING), b=schema(value=STRING))
        w['outputs'] = ref('steps.p')
        rid = await self.started((w, c, b))
        await self.ready(rid, count=2)
        self.publish('a', 'a', {'value': 'A'})
        self.publish('b', 'b', {'value': 'B'})
        result = await self.runtime.wait(rid)
        self.assertEqual(result['output'], {'a': {'value': 'A'}, 'b': {'value': 'B'}})

    async def test_parallel_first_cleans_waiting_losers(self):
        w, c, b = wait_fixture()
        w['steps'] = [dict(id='p', type='parallel', mode='first', branches=[
            branch('a', [waiting('a_wait', 'a')], ref('steps.a_wait')),
            branch('b', [waiting('b_wait', 'b')], ref('steps.b_wait'))])]
        w['outputs'] = ref('steps.p.result')
        rid = await self.started((w, c, b))
        await self.ready(rid, 2)
        self.publish('b_wins', 'b')
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'COMPLETED', result)
        self.assertEqual(result['output'], {'value': 'yes'})
        self.assertFalse(self.runtime.inbox._waiters)
        self.assertTrue(any(e['kind'] == 'PARALLEL_SELECTED' and e['payload']['branch'] == 'b'
                            for e in self.store.events(rid)))

    async def test_parallel_failure_stops_other_waits(self):
        w, c, b = wait_fixture()
        b['capabilities']['echo']['config']['failure'] = 'failed'
        w['steps'] = [dict(id='p', type='parallel', mode='all', branches=[
            branch('fail', fixture()[0]['steps']), branch('wait', [waiting()])])]
        w['outputs'] = ref('input')
        rid = await self.started((w, c, b))
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'FAILED', result)
        self.assertFalse(self.runtime.inbox._waiters)

    async def test_foreach_outputs_and_unique_invocation_ids(self):
        w, c, b = fixture()
        w['input_schema'] = schema(values={'type': 'array', 'items': STRING})
        body = [dict(id='each', type='call', capability='echo', inputs={'value': ref('loop.item')})]
        w['steps'] = [dict(id='items', type='foreach', items=ref('input.values'), max_items=3,
                           steps=body, output_schema=schema(value=STRING), outputs=ref('steps.each'))]
        w['output_schema'] = {'type': 'array', 'items': schema(value=STRING)}
        w['outputs'] = ref('steps.items')
        rid = await self.started((w, c, b), {'values': ['A', 'B', 'C']})
        result = await self.runtime.wait(rid)
        self.assertEqual(result['output'], [{'value': s} for s in ('A', 'B', 'C')])
        issued = [e['payload']['invocation_id'] for e in self.store.events(rid) if e['kind'] == 'CALL_ISSUED']
        self.assertEqual(len(set(issued)), 3)
        over = await self.started((w, c, b), {'values': ['A'] * 4}, key='over')
        self.assertEqual((await self.runtime.wait(over))['state'], 'FAILED')
        self.assertFalse(any(e['kind'] == 'CALL_ISSUED' for e in self.store.events(over)))

    async def test_repeat_until_and_exhaustion(self):
        for equals in (1, 9):
            w, c, b = fixture()
            w['steps'] = [dict(id='attempt', type='repeat', count=3, steps=[],
                               output_schema={'type': 'integer'}, outputs=ref('loop.index'),
                               until=({'value': ref('loop.index'), 'equals': equals} if equals == 1 else
                                      {'value': ref('input.value'), 'equals': 'never'}))]
            w['output_schema'] = {'type': 'array', 'items': {'type': 'integer'}}
            w['outputs'] = ref('steps.attempt')
            rid = await self.started((w, c, b), key='repeat_' + str(equals))
            result = await self.runtime.wait(rid)
            if equals == 1:
                self.assertEqual(result['output'], [0, 1])
            else:
                self.assertEqual(result['error']['code'], 'LOOP_EXHAUSTED')

    async def test_nested_loop_budget_stops_expansion(self):
        self.runtime.node_budget = 3
        w, c, b = fixture()
        w['steps'] = [dict(id='loop', type='repeat', count=10, steps=fixture()[0]['steps'],
                           output_schema=schema(value=STRING), outputs=ref('steps.first'))]
        w['output_schema'] = {'type': 'array', 'items': schema(value=STRING)}
        w['outputs'] = ref('steps.loop')
        rid = await self.started((w, c, b))
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'FAILED')
        self.assertEqual(sum(e['kind'] == 'CALL_ISSUED' for e in self.store.events(rid)), 2)

    async def test_interrupt_payload_is_validated(self):
        w, c, b = wait_fixture()
        w['events']['departed'] = EMPTY
        w['steps'] = [scoped([waiting(seconds=.5)], interrupt={'event': 'departed', 'correlation': ref('input.value')},
                            on_interrupt={'steps': [], 'outputs': {'value': 'left'}})]
        w['steps'][0]['timeout_s'] = .5
        w['outputs'] = ref('steps.guard')
        rid = await self.started((w, c, b))
        await self.ready(rid)
        self.publish('departure', name='departed', payload={'invalid': True})
        result = await self.runtime.wait(rid)
        self.assertEqual(result['state'], 'FAILED')
        self.assertEqual(result['error']['code'], 'CONTRACT_VIOLATION')

    async def test_interrupt_handler_and_no_late_continuation(self):
        w, c, b = wait_fixture()
        w['events']['departed'] = EMPTY
        w['steps'] = [scoped([waiting(seconds=.5)], interrupt={'event': 'departed', 'correlation': ref('input.value')},
                            on_interrupt={'steps': [], 'outputs': {'value': 'left'}})]
        w['steps'][0]['timeout_s'] = .5
        w['outputs'] = ref('steps.guard')
        rid = await self.started((w, c, b))
        await self.ready(rid)
        self.runtime.publish_event('departed', 'other', {}, event_id='other_departure')
        await asyncio.sleep(.005)
        self.assertEqual(self.store.get(rid)['state'], 'RUNNING')
        self.runtime.publish_event('departed', 'visitor_a', {}, event_id='departure')
        result = await self.runtime.wait(rid)
        self.assertEqual(result['output'], {'value': 'left'})
        self.publish('late_answer')
        self.assertFalse(self.runtime.inbox._waiters)
        self.assertEqual(self.store.get(rid)['output'], {'value': 'left'})

    async def test_parallel_first_cannot_hide_uncertain_loser(self):
        started = asyncio.Event()
        async def external(inputs, context, config):
            started.set()
            await asyncio.sleep(10)
        self.runtime.adapters['function'] = FunctionAdapter({'device': external})
        w, c, b = wait_fixture()
        b['capabilities']['echo'] = {'adapter': 'function', 'config': {'handler': 'device'}}
        w['steps'] = [dict(id='p', type='parallel', mode='first', branches=[
            branch('device', fixture()[0]['steps']), branch('event', [waiting()], ref('steps.answer'))])]
        w['outputs'] = ref('steps.p.result')
        rid = await self.started((w, c, b))
        await self.ready(rid)
        await started.wait()
        self.publish()
        self.assertEqual((await self.runtime.wait(rid))['state'], 'NEEDS_ATTENTION')
        self.assertFalse(any(e['kind'] == 'PARALLEL_SELECTED' for e in self.store.events(rid)))

    async def test_persistent_admission_dedup_after_reopen(self):
        w, c, b = wait_fixture()
        w['steps'] = []
        w['outputs'] = ref('input')
        compiled = compile_workflow(w, c, b)
        self.publish('source')
        first = self.runtime.admit_event(compiled, {'value': 'a'}, event_id='source', trigger_id='trigger', dedup_key='visit')
        await self.runtime.wait(first['run_id'])
        await self.runtime.close()
        path = self.store.path
        self.store.close()
        self.store = RunStore(path)
        self.runtime = WorkflowRuntime(self.store, {'mock': MockAdapter()})
        self.publish('source_again')
        again = self.runtime.admit_event(compiled, {'value': 'a'}, event_id='source_again', trigger_id='trigger', dedup_key='visit')
        self.assertTrue(again['duplicate'])
        self.assertEqual(first['run_id'], again['run_id'])
        self.assertEqual(len(self.store.list()), 1)

    async def test_uncooperative_adapter_is_bounded_and_quarantined(self):
        release, started = asyncio.Event(), asyncio.Event()
        async def external(inputs, context, config):
            started.set()
            while not release.is_set():
                try:
                    await release.wait()
                except asyncio.CancelledError:
                    continue
            return {'value': 'late'}
        self.runtime.cancellation_grace_s = .01
        self.runtime.adapters['function'] = FunctionAdapter({'device': external})
        w, c, b = fixture()
        b['capabilities']['echo'] = {'adapter': 'function', 'config': {'handler': 'device'}}
        w['steps'][0]['timeout_s'] = .02
        compiled = compile_workflow(w, c, b)
        rid = self.runtime.start(compiled, {'value': 'v'}, request_key='uncooperative')
        try:
            await started.wait()
            result = await asyncio.wait_for(self.runtime.wait(rid), .5)
            self.assertEqual(result['state'], 'NEEDS_ATTENTION')
            self.assertTrue(self.runtime._quarantined)
            with self.assertRaisesRegex(RuntimeError, 'acknowledge cancellation'):
                self.runtime.start(compiled, {'value': 'v'}, request_key='next')
        finally:
            release.set()
            if self.runtime._abandoned:
                await asyncio.gather(*list(self.runtime._abandoned), return_exceptions=True)
        self.assertFalse(any(e['kind'] == 'NODE_COMPLETED' for e in self.store.events(rid)))
        self.assertEqual(self.store.get(rid)['state'], 'NEEDS_ATTENTION')

    async def test_close_removes_event_waiters(self):
        rid = await self.started()
        await self.ready(rid)
        await self.runtime.close()
        self.assertEqual(self.store.get(rid)['state'], 'NEEDS_ATTENTION')
        self.assertFalse(self.runtime.inbox._waiters)


class ScenarioTests(unittest.IsolatedAsyncioTestCase):
    async def test_event_reception_scenarios_and_inspection(self):
        from examples.reception_workflow.run_events import run_scenario
        scenarios = [('coffee', {'drink': 'coffee', 'clarify_first': True}, 'COMPLETED'),
                     ('beverage', {'drink': 'beverage'}, 'COMPLETED'),
                     ('none', {'drink': 'none'}, 'COMPLETED'),
                     ('unclear', {'drink': 'unclear'}, 'FAILED'),
                     ('timeout', {'timeout': True}, 'FAILED'),
                     ('depart', {'depart': True}, 'COMPLETED'),
                     ('inspection', {'inspection': True}, 'COMPLETED')]
        with tempfile.TemporaryDirectory() as tmp:
            for name, options, expected in scenarios:
                with self.subTest(scenario=name):
                    path = Path(tmp) / (name + '.sqlite')
                    result = await run_scenario(path, **options)
                    self.assertEqual(result['state'], expected, result)
                    with RunStore(path, read_only=True) as store:
                        events = store.events(result['run_id'], limit=1000)
                    calls = [e['payload']['capability'] for e in events if e['kind'] == 'CALL_ISSUED']
                    if name == 'coffee':
                        self.assertEqual(result['answers'], 2)
                        self.assertIn('make_coffee', calls)
                        self.assertNotIn('fetch_beverage', calls)
                    elif name == 'beverage':
                        self.assertIn('fetch_beverage', calls)
                        self.assertNotIn('make_coffee', calls)
                    elif name in ('depart', 'unclear', 'timeout'):
                        self.assertNotIn('tour', calls)
                        self.assertNotIn('make_coffee', calls)
                        self.assertNotIn('fetch_beverage', calls)
                    if name == 'depart':
                        self.assertEqual(result['output']['status'], 'visitor_left')
                    if name == 'unclear':
                        self.assertEqual(result['error']['code'], 'LOOP_EXHAUSTED')
                        self.assertEqual(result['answers'], 3)
                    if name == 'timeout':
                        self.assertEqual(result['error']['code'], 'WAIT_TIMEOUT')
                    if name != 'inspection':
                        self.assertTrue(result['duplicate_arrival']['duplicate'])
                        self.assertEqual(result['second_visitor']['code'], 'BUSY')

    async def test_control_yaml_json_roundtrip_keeps_revision(self):
        import json
        from examples.reception_workflow.run_events import definition
        from workflow.__main__ import load
        compiled = definition()
        doc = compiled.document
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'entry.json'
            path.write_text(json.dumps(doc['workflows'][doc['entry']]))
            again = compile_workflow(load(path), doc['capabilities'], doc['bindings'],
                                     [w for name, w in doc['workflows'].items() if name != doc['entry']])
        self.assertEqual(compiled.revision, again.revision)


if __name__ == '__main__':
    unittest.main()
