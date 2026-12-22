"""Real Daemon/Workers exercise the Studio's executable mock service graphs."""
import copy
from pathlib import Path
import sys
import unittest
import yaml
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'r2r_core/tests'))
from test_arbitration_e2e import ArbitrationE2E, EXAMPLE, wait


class ReceptionDiagramE2E(ArbitrationE2E):
    worker_count = 18

    def setUp(self):
        super().setUp()
        filename = 'composed.yaml' if self._testMethodName.endswith('composed') else 'diagram.yaml'
        self.plan = yaml.safe_load((EXAMPLE / filename).read_text())['tasks'][0]
        self.plan['input'] = {'mock_report': str(self.root / 'mock.jsonl'), 'arbiter_report': str(self.root / 'arbiter.jsonl')}
        for service in self.plan['services'].values():
            if 'primitive' in service:
                service.setdefault('params', {})['report_path'] = str(self.root / 'mock.jsonl')
        def reports(value):
            if isinstance(value, dict):
                if str(value.get('action', '')).startswith('R2R.Mock.Reception.') and not value['action'].endswith('.Sample'):
                    value.setdefault('params', {})['report_path'] = str(self.root / 'mock.jsonl')
                if 'report_path' in value: value['report_path'] = str(self.root / 'mock.jsonl')
                for child in value.values(): reports(child)
            elif isinstance(value, list):
                for child in value: reports(child)
        reports(self.plan['services'])
        self.plan['arbitration'].setdefault('params', {})['report_path'] = str(self.root / 'arbiter.jsonl')

    def audio(self, sid, text, event_id=None):
        return self.send(sid, event_id=event_id, source='audio_segments', typ='audio.segment.complete', data={'audio': {'mock_transcript': text}})

    def reception(self):
        intro = next(s for s in self.plan['steps'] if s['step_id'] == 'company_intro')
        intro['steps'][0]['request']['section_ms'] = 500
        sid = self.launch()
        self.send(sid, source='arbitration_frame', typ='camera.frame', data={'image': {'frame_id': 'frame-1'}})
        self.send(sid, source='visitor_presence', typ='visitor.arrived', data={})
        self.expect(sid, 'ACTIVITY_WAITING', 'welcome')
        self.audio(sid, '我来拜访同事')
        self.expect(sid, 'ACTIVITY_WAITING', 'drink')
        for round_no in (2, 3):
            self.audio(sid, '还没想好')
            wait(lambda: any(e['status'] == 'ACTIVITY_WAITING' and e.get('result', {}).get('round') == round_no for e in self.events(sid)))
        self.audio(sid, '先介绍公司')
        wait(lambda: any(x.get('phase') == 'request' and x.get('request', {}).get('revision') == 'company-2026-11' for x in self.lines('mock.jsonl')))
        self.audio(sid, '来一杯水', event_id='water-audio')
        self.assertTrue(self.audio(sid, '来一杯水', event_id='water-audio')['duplicate'])
        self.expect(sid, 'ACTIVITY_COMPLETED', 'drink')
        self.expect(sid, 'ACTIVITY_RESUMED', 'company_intro')
        self.expect(sid, 'ACTIVITY_COMPLETED', 'company_intro')
        self.audio(sid, '带我参观展厅')
        self.expect(sid, 'ACTIVITY_COMPLETED', 'tour')
        self.audio(sid, '再见')
        self.assertEqual(self.terminal(sid)['summary']['status'], 'COMPLETED')
        records = self.lines('mock.jsonl')
        setups = [x for x in records if x.get('phase') == 'setup']
        self.assertEqual(len({(x['primitive'], x['owner']) for x in setups}), len(setups))
        for name in ('ASR', 'VLA', 'Camera', 'JointRead'):
            self.assertEqual(sum(x['primitive'].endswith('.' + name) for x in setups), 1, name)
        recognized = [x for x in records if x.get('phase') == 'request' and x['primitive'].endswith('.ASR')]
        self.assertEqual(sum(x['request']['audio']['mock_transcript'] == '来一杯水' for x in recognized), 1)
        self.assertTrue(all(x['request']['audio']['prepared'] for x in recognized))
        inference = [x for x in records if x.get('phase') == 'request' and x['primitive'].endswith('.VLA')]
        self.assertEqual(len(inference), 2)
        self.assertEqual(len({x['load_id'] for x in inference}), 1)
        for x in inference:
            for field in ('front_image', 'left_wrist_image', 'right_wrist_image', 'joints'):
                self.assertEqual(x['request'][field]['sample_id'], x['request'].get('sample_id') or x['invocation']['batch_id'])
        sections = [x['section'] for x in records if x.get('phase') == 'section' and x.get('revision') == 'company-2026-11']
        self.assertEqual(sections, [0, 1, 2, 3])
        self.assertFalse(self.call('task_devices')['actions'])
        self.assertTrue(any(x.get('phase') == 'controller_stopped' for x in records))

    def test_reception_diagram(self):
        self.reception()

    def test_reception_composed(self):
        self.reception()

    def test_reception_graph_v2(self):
        sys.path.insert(0, str(ROOT / 'r2r_core/python_runtime'))
        from r2r.task_graph import migrate_task_graph
        self.plan = migrate_task_graph(self.plan)
        self.reception()

    def parallel_nested_groups_graph_v2(self, interrupt=False):
        def capture(name, sample, delay=400):
            return {'step_id': name, 'action': 'R2R.Mock.Reception.Camera',
                    'params': {'sample_id': sample, 'delay_ms': delay, 'report_path': str(self.root / 'graph.jsonl')}}
        def group(name):
            return {'step_id': name, 'steps': [capture('capture', name)],
                    'result': {'frame': {'from': 'steps.capture.result.front_image'}}}
        body = [group('left'), group('right'), capture('loose', 'loose'),
                {**capture('join', 'joined', 0), 'depends_on': ['left', 'right', 'loose'],
                 'params': {'sample_id': {'from': 'steps.left.result.frame.sample_id'},
                            'report_path': str(self.root / 'joined.jsonl')}}]
        body[0]['context'] = {'sample': {'from': 'steps.seed.result.text'}}
        body[0]['steps'][0]['params']['sample_id'] = {'from': 'context.sample'}
        body = [body[-1], *body[:-1], {'step_id': 'seed', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': 'left'}}]
        plan = {'graph_version': 2, 'arbitration': {'primitive': 'R2R.Example.ReceptionArbiter', 'event_sources': ['visitor_speech']},
                'event_sources': {'visitor_speech': {'kind': 'event', 'binding': 'speech.final'}},
                'entry': 'run', 'finish_when': {'intent': 'run'},
                'steps': [{'step_id': 'run', 'on_intent': ['run'], 'steps': body},
                          {'step_id': 'company_intro', 'on_intent': ['company_intro'], 'steps': [
                              {'step_id': 'speak', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': 'interrupt'}}]}]}
        sid = self.launch(plan)
        if interrupt:
            wait(lambda: sum(x.get('phase') == 'request' for x in self.lines('graph.jsonl')) == 3)
            self.send(sid, '介绍公司')
            self.expect(sid, 'ACTIVITY_RESUMED', 'run')
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        records = self.lines('graph.jsonl')
        # Reruns only for incomplete branches at the time of recovery, and initial parallel checks keep the first request for each branch.
        started = {}
        for record in records:
            if record.get('phase') == 'request':
                started.setdefault(record['request']['sample_id'], record['started_ns'])
        finished = {r['sample_id']: r['finished_ns'] for r in records if r.get('phase') == 'sample_ready'}
        self.assertEqual(set(started), {'left', 'right', 'loose'})
        self.assertLess(max(started.values()), min(finished.values()))
        joined = next(r for r in self.lines('joined.jsonl') if r.get('phase') == 'request')
        self.assertGreaterEqual(joined['started_ns'], max(finished.values()))
        self.assertEqual(joined['request']['sample_id'], 'left')

    def test_parallel_nested_groups_graph_v2(self):
        self.parallel_nested_groups_graph_v2()

    def test_parallel_resume_graph_v2(self):
        self.parallel_nested_groups_graph_v2(interrupt=True)

    def test_nested_finite_and_composite_graph_v2(self):
        leaf = {'step_id': 'work', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': '  hello  '}}
        leaf['params']['text'] = {'from': 'context.text'}
        inner = {'step_id': 'inner', 'context': {'text': {'from': 'context.outer_text'}},
                 'steps': [leaf], 'result': {'text': {'from': 'steps.work.result.text'}}}
        outer = {'step_id': 'outer', 'context': {'outer_text': '  hello  '},
                 'steps': [inner], 'result': {'text': {'from': 'steps.inner.result.text'}}}
        for service in (False, True):
            plan = {'graph_version': 2, 'steps': [copy.deepcopy(outer),
                    {'step_id': 'consume', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': {'from': 'steps.outer.result.text'}}}]}
            if service:
                plan['services'] = {'wrapper': {'steps': [copy.deepcopy(outer)], 'result': {'text': {'from': 'steps.outer.result.text'}}}}
                plan['steps'][0] = {'step_id': 'outer', 'service': 'wrapper', 'request': {}}
            sid = self.launch(plan)
            report = self.terminal(sid)
            self.assertEqual(report['summary']['status'], 'COMPLETED', report)
            self.assertTrue(any(e.get('result') == {'text': 'hello'} and e['status'] == 'COMPLETED'
                                for e in report['events']))

    def test_intent_recursive_input_and_public_output(self):
        plan = {'graph_version': 2, 'input': {'suffix': 'served'},
                'arbitration': {'primitive': 'R2R.Example.ReceptionArbiter', 'params': {'report_path': str(self.root / 'contracts.jsonl')}, 'event_sources': ['speech']},
                'event_sources': {'speech': {'kind': 'event', 'binding': 'speech.final'}},
                'finish_when': {'intent': 'goodbye'}, 'steps': [
                    {'step_id': 'drink', 'on_intent': ['drink'],
                     'context': {'choice': {'from': 'context.intent.slots.beverage'}, 'suffix': {'from': 'input.suffix'}},
                     'result': {'choice': {'from': 'steps.prepare.result.choice'}, 'suffix': {'from': 'context.suffix'}},
                     'steps': [{'step_id': 'prepare', 'context': {'choice': {'from': 'context.choice'}},
                                'steps': [{'step_id': 'work', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': {'from': 'context.choice'}}}],
                                'result': {'choice': {'from': 'steps.work.result.text'}}}]},
                    {'step_id': 'goodbye', 'on_intent': ['goodbye'], 'steps': [
                        {'step_id': 'done', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': 'bye'}}]}]}
        sid = self.launch(plan)
        for event_id, text, expected in [('water-turn', '来杯水', 'water'), ('coffee-turn', '来杯咖啡', 'coffee')]:
            self.send(sid, text, source='speech', event_id=event_id)
            event = wait(lambda: next((line['event'] for line in self.lines('contracts.jsonl')
                         if line.get('event', {}).get('type') == 'activity.completed'
                         and line['event']['data'].get('intent') == 'drink'
                         and line['event']['data'].get('result', {}).get('choice') == expected), None))
            self.assertEqual(event['data']['result'], {'choice': expected, 'suffix': 'served'})
            completed = [e['result'] for e in self.events(sid) if e['status'] == 'ACTIVITY_COMPLETED'
                         and e.get('result', {}).get('activity', {}).get('intent') == 'drink']
            self.assertTrue(any(e.get('result') == {'choice': expected, 'suffix': 'served'} for e in completed))
        self.send(sid, '再见', source='speech')
        self.assertEqual(self.terminal(sid)['summary']['status'], 'COMPLETED')
        # Automatic nested entries use the same input mapping even though they
        # have no dependency-admission proxy step.
        nested = copy.deepcopy(plan)
        prepare = nested['steps'][0]['steps'][0]
        prepare['entry'] = 'normalize'
        prepare['result'] = {'choice': {'from': 'context.choice'}}
        prepare['steps'] = [{'step_id': 'normalize', 'on_intent': ['normalize'],
                             'context': {'text': {'from': 'context.choice'}},
                             'steps': [{'step_id': 'work', 'action': 'R2R.Mock.Reception.Text',
                                        'params': {'text': {'from': 'context.text'}, 'report_path': str(self.root / 'entry.jsonl')}}],
                             'result': {'choice': {'from': 'steps.work.result.text'}}}]
        sid = self.launch(nested)
        self.send(sid, '来杯水', source='speech')
        wait(lambda: any(line.get('phase') == 'request' and line.get('request', {}).get('text') == 'water'
                         for line in self.lines('entry.jsonl')))
        self.expect(sid, 'ACTIVITY_COMPLETED', 'drink')
        self.send(sid, '再见', source='speech')
        self.assertEqual(self.terminal(sid)['summary']['status'], 'COMPLETED')

    def test_unselected_group_and_join_graph_v2(self):
        plan = {'graph_version': 2, 'arbitration': {'primitive': 'R2R.Example.ReceptionArbiter'},
                'entry': 'run', 'finish_when': {'intent': 'run'}, 'steps': [{
                    'step_id': 'run', 'on_intent': ['run'], 'steps': [
                        {'step_id': 'pick', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': 'yes'},
                         'branches': {'field': 'text', 'cases': {'yes': 'yes', 'no': 'no'}}},
                        {'step_id': 'chosen', 'waits': {'start': 'pick.yes'},
                         'steps': [{'step_id': 'work', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': 'chosen'}}],
                         'result': {'text': {'from': 'steps.work.result.text'}},
                         'branches': {'field': 'text', 'cases': {'ok': 'chosen', 'other': 'other'}}},
                        {'step_id': 'unused', 'waits': {'start': 'pick.no'},
                         'steps': [{'step_id': 'work', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': 'unused'}}]},
                        {'step_id': 'join', 'depends_on': ['chosen.ok', 'unused.__settled__'],
                         'action': 'R2R.Mock.Reception.Text', 'params': {'text': {'from': 'steps.chosen.result.text'}}},
                        {'step_id': 'excluded', 'waits': {'start': 'chosen.other'},
                         'action': 'R2R.Mock.Reception.Text', 'params': {'text': 'excluded'}}]}]}
        sid = self.launch(plan)
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        self.assertFalse(any(e['status'] == 'COMPLETED' and e.get('result', {}).get('text') in ('unused', 'excluded')
                             for e in report['events']))
        self.assertTrue(any(e['status'] == 'SKIPPED' for e in report['events']))

    def local_arbitration_preserves_parallel_sibling_graph_v2(self, event='tour'):
        def camera(name, delay):
            return {'step_id': name, 'action': 'R2R.Mock.Reception.Camera',
                    'params': {'sample_id': name, 'delay_ms': delay, 'report_path': str(self.root / 'local_graph.jsonl')}}
        local = {'step_id': 'local', 'arbitration': {'primitive': 'R2R.Example.ReceptionArbiter',
                 'event_sources': ['visitor_speech'], 'on_error': 'fail_scope'}, 'steps': [camera('local_capture', 500),
                 {'step_id': 'explain', 'on_intent': ['tour'], 'steps': [
                     {'step_id': 'speak', 'action': 'R2R.Mock.Reception.Text', 'params': {'text': 'local handled'}}]}]}
        plan = {'graph_version': 2, 'arbitration': {'primitive': 'R2R.Example.ReceptionArbiter'},
                'event_sources': {'visitor_speech': {'kind': 'event', 'binding': 'speech.final'}},
                'entry': 'run', 'finish_when': {'intent': 'run'},
                'steps': [{'step_id': 'run', 'on_intent': ['run'], 'steps': [local,
                           {'step_id': 'sibling', 'steps': [camera('sibling_capture', 1800)]}]}]}
        sid = self.launch(plan)
        wait(lambda: sum(x.get('phase') == 'request' for x in self.lines('local_graph.jsonl')) == 2)
        if event == 'error':
            self.send(sid, typ='test.error')
        else:
            self.send(sid, '参观展厅' if event == 'tour' else '取消')
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        if event == 'tour':
            self.assertTrue(any(e['status'] == 'COMPLETED' and e.get('result') == {'text': 'local handled'} for e in report['events']))
        else:
            self.assertTrue(any(e['status'] == 'ACTIVITY_CANCELLED' for e in report['events']))
        self.assertEqual(sum(x.get('phase') == 'request' and x.get('request', {}).get('sample_id') == 'sibling_capture'
                             for x in self.lines('local_graph.jsonl')), 1)
        # Resolve the sibling activity from its scope definition, independent of scheduling order.
        starts = [e for e in report['events'] if e['status'] == 'ACTIVITY_COMPLETED' and
                  set(e.get('result', {}).get('results', {})) == {'sibling_capture'}]
        self.assertEqual(len(starts), 1)
        sibling_id = starts[0]['result']['activity']['instance_id']
        self.assertFalse(any(e['status'] == 'ACTIVITY_PAUSING' and e.get('result', {}).get('instance_id') == sibling_id
                             for e in report['events']))

    def test_local_arbitration_preserves_parallel_sibling_graph_v2(self):
        self.local_arbitration_preserves_parallel_sibling_graph_v2()

    def test_local_cancel_preserves_parallel_sibling_graph_v2(self):
        self.local_arbitration_preserves_parallel_sibling_graph_v2(event='cancel')

    def test_local_fail_scope_preserves_parallel_sibling_graph_v2(self):
        self.local_arbitration_preserves_parallel_sibling_graph_v2(event='error')

    def test_asr_concurrent_requests(self):
        plan = {'services': {k: copy.deepcopy(v) for k, v in self.plan['services'].items() if k in ('audio', 'audio_prepare', 'asr_model', 'asr')},
                'steps': [{'step_id': name, 'service': 'asr', 'request': {'audio': {'mock_transcript': name}}} for name in ('first', 'second')]}
        plan['services']['asr'].pop('on_event')
        sid = self.launch(plan)
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        results = {e['step_id']: e['result'] for e in report['events'] if e['status'] == 'COMPLETED'}
        self.assertEqual(results['first'], {'text': 'first'})
        self.assertEqual(results['second'], {'text': 'second'})
        self.assertEqual(sum(x.get('phase') == 'setup' and x['primitive'].endswith('.ASR') for x in self.lines('mock.jsonl')), 1)

    def test_request_contracts_reject_bad_inputs_before_business_code(self):
        prepared = {'mock_transcript': '你好', 'prepared': True, 'sample_rate': 16000}
        direct = {'steps': [{'step_id': 'recognize', 'action': 'R2R.Mock.Reception.ASR',
                            'params': {'audio': prepared, 'report_path': str(self.root / 'direct.jsonl')}}]}
        sid = self.launch(direct)
        self.assertEqual(self.terminal(sid)['summary']['status'], 'COMPLETED')
        requests = [x for x in self.lines('direct.jsonl') if x.get('phase') == 'request']
        self.assertEqual(requests[0]['request'], {'audio': prepared, 'delay_ms': 0, 'fail': False})
        for service in (False, True):
            if service:
                plan = {'services': {'asr': {'primitive': 'R2R.Mock.Reception.ASR', 'params': {'report_path': str(self.root / 'mock.jsonl')}}},
                        'steps': [{'step_id': 'recognize', 'service': 'asr', 'request': {'audio': {'prepared': True}}}]}
            else:
                plan = copy.deepcopy(direct)
                plan['steps'][0]['params']['audio'] = {'prepared': True}
            validation = self.call('validate_plan', {'plan': plan})
            self.assertFalse(validation['valid'], validation)
            self.assertIn('mock_transcript', str(validation))
        # A dynamic binding is valid to author, but its resolved type is checked before invocation.
        plan = copy.deepcopy(direct)
        plan['input'] = {'audio': 'invalid audio'}
        plan['steps'][0]['params']['audio'] = {'from': 'input.audio'}
        plan['steps'][0]['params']['report_path'] = str(self.root / 'invalid.jsonl')
        sid = self.launch(plan)
        self.assertEqual(self.terminal(sid)['summary']['status'], 'FAILED')
        self.assertFalse(self.lines('invalid.jsonl'))
        # Composite public contracts reject malformed data before running audio/preprocess/model steps.
        plan = {'input': {'audio': 'invalid audio'},
                'services': {k: copy.deepcopy(v) for k, v in self.plan['services'].items()
                             if k in ('audio', 'audio_prepare', 'asr_model', 'asr')},
                'steps': [{'step_id': 'recognize', 'service': 'asr', 'request': {'audio': {'from': 'input.audio'}}}]}
        plan['services']['asr'].pop('on_event')
        sid = self.launch(plan)
        self.assertEqual(self.terminal(sid)['summary']['status'], 'FAILED')
        self.assertFalse([x for x in self.lines('mock.jsonl') if x.get('phase') == 'request'])

    def test_service_failure_and_timeout(self):
        for patch in ('failure', 'timeout'):
            plan = copy.deepcopy(self.plan)
            if patch == 'failure':
                plan['services']['asr']['steps'][2]['params']['fail'] = True
            else:
                plan['services']['asr']['timeout_ms'] = 50
                plan['services']['asr']['steps'][0]['params']['delay_ms'] = 300
            sid = self.launch(plan)
            self.audio(sid, '来一杯水')
            self.expect(sid, 'COMPOSITION_EVENT_FAILED')
            self.assertFalse(self.seen(sid, 'ACTIVITY_STARTED', 'drink'))
            self.call('cancel', {'session_id': sid})
            self.terminal(sid)

    def test_parallel_vla_capture(self):
        """Prove overlap from worker records rather than a fragile total-duration limit."""
        names = ('camera', 'vla')
        plan = {'services': {name: copy.deepcopy(self.plan['services'][name]) for name in names},
                'steps': [{'step_id': 'plan', 'service': 'vla', 'request': {'goal': 'press_door_button'}}]}
        # Keep both reads in flight long enough to observe overlap on a busy runner.
        capture, joints, infer = plan['services']['vla']['steps']
        capture['request']['delay_ms'] = 400
        joints['params']['delay_ms'] = 400
        sid = self.launch(plan)
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        records = self.lines('mock.jsonl')
        def sensor(name):
            return next(x for x in records if x['phase'] == 'request' and x['primitive'].endswith('.' + name))
        camera, joint = sensor('Camera'), sensor('JointRead')
        ready = {x['primitive'].rsplit('.', 1)[1]: x for x in records if x['phase'] == 'sample_ready'}
        self.assertLess(camera['started_ns'], ready['JointRead']['finished_ns'])
        self.assertLess(joint['started_ns'], ready['Camera']['finished_ns'])
        self.assertEqual(camera['invocation']['batch_id'], joint['invocation']['batch_id'])
        self.assertNotEqual(camera['invocation']['invocation_id'], joint['invocation']['invocation_id'])
        model = next(x for x in records if x['phase'] == 'request' and x['primitive'].endswith('.VLA'))
        for field in ('front_image', 'left_wrist_image', 'right_wrist_image', 'joints'):
            self.assertEqual(model['request'][field]['sample_id'], camera['invocation']['batch_id'])
        self.assertFalse(self.call('task_devices')['actions'])

    def test_internal_instances_and_concurrent_batches(self):
        plan = {'graph_version': 2,
                'services': {name: copy.deepcopy(self.plan['services'][name]) for name in ('camera', 'vla')},
                'steps': [{'step_id': name, 'service': 'vla', 'request': {'goal': 'press_door_button'}}
                          for name in ('first', 'second')]}
        sid = self.launch(plan)
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        records = self.lines('mock.jsonl')
        for primitive in ('Camera', 'JointRead', 'VLA'):
            events = [r for r in records if r['primitive'].endswith('.' + primitive)]
            self.assertEqual(sum(r['phase'] == 'setup' for r in events), 1)
            calls = [r for r in events if r['phase'] == 'request']
            self.assertEqual(len(calls), 2)
            self.assertEqual(len({r['load_id'] for r in calls}), 1)
            self.assertEqual({r['invocation']['batch_id'] for r in calls}, {sid+'/first', sid+'/second'})
            self.assertEqual(len({r['invocation']['invocation_id'] for r in calls}), 2)
        results = {e['step_id']: e['result'] for e in report['events'] if e['status'] == 'COMPLETED'}
        self.assertEqual(results['first']['command']['sample_id'], sid+'/first')
        self.assertEqual(results['second']['command']['sample_id'], sid+'/second')

    def test_separate_internal_nodes_and_execute_only_fallback(self):
        primitive = {'action': 'R2R.Mock.Reception.Text', 'params': {
            'report_path': str(self.root / 'isolated.jsonl'), 'text': {'from': 'request.text'}}}
        plan = {'graph_version': 2, 'services': {
            'pipeline': {'steps': [dict(copy.deepcopy(primitive), step_id='a'),
                                   dict(copy.deepcopy(primitive), step_id='b'),
                                   {'step_id': 'once', 'action': 'R2R.Mock.Reception.Sample'}],
                         'result': {'a': {'from': 'steps.a.result.text'}, 'b': {'from': 'steps.b.result.text'},
                                    'nonce': {'from': 'steps.once.result.sample_id'}}}},
            'steps': [{'step_id': key, 'service': 'pipeline', 'request': {'text': key}} for key in ('first', 'second')]}
        sid = self.launch(plan)
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        records = self.lines('isolated.jsonl')
        self.assertEqual(sum(x['phase'] == 'setup' for x in records), 2)
        calls = [x for x in records if x['phase'] == 'request']
        self.assertEqual(len(calls), 4)
        self.assertEqual(len({x['load_id'] for x in calls}), 2)
        results = {e['step_id']: e['result'] for e in report['events'] if e['status'] == 'COMPLETED'}
        self.assertEqual(results['first']['a'], 'first')
        self.assertEqual(results['second']['b'], 'second')
        self.assertNotEqual(results['first']['nonce'], results['second']['nonce'])

    def test_primitive_service_event_publication_and_recovery(self):
        plan = copy.deepcopy(self.plan)
        plan['services']['asr'] = {'primitive': 'R2R.Mock.Reception.ASR',
            'params': {'report_path': str(self.root / 'primitive-asr.jsonl')},
            'on_event': {"trigger": 'audio_segments', 'request': {'audio': {'from': 'event.data.audio'},
                'fail': {'from': 'event.data.fail', 'default': False}}}}
        sid = self.launch(plan)
        # A failed call publishes no transcript; the resident instance remains usable.
        audio = {'mock_transcript': '再见', 'prepared': True, 'sample_rate': 16000}
        self.send(sid, source='audio_segments', typ='audio.segment.complete', data={'audio': audio, 'fail': True})
        self.expect(sid, 'COMPOSITION_EVENT_FAILED')
        self.assertFalse(self.seen(sid, 'ACTIVITY_STARTED', 'goodbye'))
        self.send(sid, source='audio_segments', typ='audio.segment.complete', data={'audio': audio})
        self.expect(sid, 'ACTIVITY_COMPLETED', 'goodbye')
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        wait(lambda: any(x['phase'] == 'teardown' for x in self.lines('primitive-asr.jsonl')))
        records = self.lines('primitive-asr.jsonl')
        self.assertEqual(sum(x['phase'] == 'setup' for x in records), 1)
        self.assertEqual(sum(x['phase'] == 'teardown' for x in records), 1)
        requests = [x for x in records if x['phase'] == 'request']
        self.assertEqual(len(requests), 2)
        self.assertEqual(len({x['load_id'] for x in requests}), 1)
        self.assertEqual(len({x['invocation']['batch_id'] for x in requests}), 2)

    def test_ordinary_vla_repeated_rounds_without_numbering_step(self):
        report_path = str(self.root / 'ordinary-vla.jsonl')
        steps = [
            {'step_id': 'capture', 'action': 'R2R.Mock.Reception.Camera', 'params': {'report_path': report_path}},
            {'step_id': 'joints', 'action': 'R2R.Mock.Reception.JointRead', 'params': {'report_path': report_path}},
            {'step_id': 'infer', 'action': 'R2R.Mock.Reception.VLA', 'params': {
                'report_path': report_path, 'goal': 'press_door_button',
                **{key: {'from': 'steps.capture.result.'+key} for key in ('front_image', 'left_wrist_image', 'right_wrist_image')},
                'joints': {'from': 'steps.joints.result.joints'}}}]
        plan = {'graph_version': 2, 'steps': [{'step_id': 'cycle', 'repeat': 2, 'steps': steps}]}
        sid = self.launch(plan)
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        records = self.lines('ordinary-vla.jsonl')
        for primitive in ('Camera', 'JointRead', 'VLA'):
            calls = [x for x in records if x['phase'] == 'request' and x['primitive'].endswith('.'+primitive)]
            self.assertEqual(len(calls), 2)
            self.assertEqual({x['invocation']['batch_id'] for x in calls}, {sid+'/cycle/1', sid+'/cycle/2'})
            self.assertTrue(all(x['invocation']['parent_id'] == '' for x in calls))

    def test_bad_samples_and_ordinary_text(self):
        plan = {'services': {'model': {'primitive': 'R2R.Mock.Reception.VLA', 'params': {'report_path': str(self.root / 'mock.jsonl')}}},
                'steps': [{'step_id': 'infer', 'service': 'model', 'request': {
                    'sample_id': 'round-a', 'front_image': {}, 'left_wrist_image': {},
                    'right_wrist_image': {}, 'joints': {}}}]}
        sid = self.launch(plan)
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'FAILED', report)
        self.assertFalse(self.call('task_devices')['actions'])
        sid = self.launch({'steps': [{'step_id': 'trim', 'action': 'R2R.Mock.Reception.Text',
                                     'params': {'text': '  hello  '}}]})
        report = self.terminal(sid)
        self.assertEqual(report['summary']['status'], 'COMPLETED', report)
        self.assertEqual(next(e['result'] for e in report['events'] if e['status'] == 'COMPLETED'), {'text': 'hello'})


def load_tests(loader, tests, pattern):
    names = ('test_intent_recursive_input_and_public_output', 'test_reception_diagram', 'test_reception_composed', 'test_asr_concurrent_requests', 'test_service_failure_and_timeout', 'test_bad_samples_and_ordinary_text', 'test_parallel_vla_capture', 'test_reception_graph_v2', 'test_parallel_nested_groups_graph_v2', 'test_parallel_resume_graph_v2', 'test_nested_finite_and_composite_graph_v2', 'test_unselected_group_and_join_graph_v2', 'test_local_arbitration_preserves_parallel_sibling_graph_v2', 'test_local_cancel_preserves_parallel_sibling_graph_v2', 'test_local_fail_scope_preserves_parallel_sibling_graph_v2', 'test_request_contracts_reject_bad_inputs_before_business_code', 'test_internal_instances_and_concurrent_batches', 'test_separate_internal_nodes_and_execute_only_fallback', 'test_primitive_service_event_publication_and_recovery', 'test_ordinary_vla_repeated_rounds_without_numbering_step')
    return unittest.TestSuite(ReceptionDiagramE2E(name) for name in names)

if __name__ == '__main__':
    unittest.main()
