"""Real Task workers, cross-session device exclusion and daemon restart."""
import copy
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest
import uuid
from test_task_control_e2e import BUILD, EXAMPLE, port, wait


class DeviceAuthorityE2E(unittest.TestCase):
    def test_exclusion_unknown_restart_reconciliation_and_model_reuse(self):
        with tempfile.TemporaryDirectory(prefix='r2r-device-e2e-') as temp:
            root = Path(temp)
            primitives = root / 'primitives'
            primitives.mkdir()
            for name in ['R2R_Example_InterruptibleAction.py', 'R2R_Example_SharedVLM.py']:
                (primitives / name).write_bytes((EXAMPLE / 'primitives' / name).read_bytes())
            names = ['R2R.Example.InterruptibleAction', 'R2R.Example.SharedVLM']
            vla_example = EXAMPLE.parent / 'vla_task'
            for source in (vla_example / 'primitives').glob('R2R_*.py'):
                (primitives / source.name).write_bytes(source.read_bytes())
                names.append(source.stem.replace('_', '.'))
            reception_example = EXAMPLE.parent / 'reception_service_task'
            for source in (reception_example / 'primitives').glob('R2R_*.py'):
                (primitives / source.name).write_bytes(source.read_bytes())
                names.append(source.stem.replace('_', '.'))
            manifest = {'uuid': 'device_' + uuid.uuid4().hex, 'morphology': {'type': 'Generic'},
                        'capabilities': [{'id': name, 'implementations': [{'name': 'python', 'driver': 'python',
                        'profiles': [{'name': 'default', 'quality': 1., 'costs': {'latency': .01, 'energy': 0, 'compute': .01}}]}]}
                        for name in names]}
            (root / 'manifest.json').write_text(json.dumps(manifest))
            config = {'security': {'local_auth': False}, 'node': {'manifest_path': 'manifest.json', 'log_level': 'info'},
                'network': {'interface_ip': '127.0.0.1', 'zenoh': {'mode': 'peer', 'connect': [], 'listen_port': port()},
                            'visualization': {'port': port()}},
                'tasks': {'config_path': 'tasks.json', 'journal_dir': str(root / 'sessions')},
                'extensions': {'python_primitive_dir': str(primitives), 'worker_pool_size': 4, 'worker_pool_min': 4, 'worker_pool_max': 4},
                'collaboration': {'bidding_window_ms': 50, 'silent_threshold': 0, 'safety': {'min_battery_soc': 0}},
                'time_sync': {'enabled': False}, 'daemon': {'socket_path': str(root / 'daemon.sock')}}
            (root / 'node.json').write_text(json.dumps(config))
            (root / 'tasks.json').write_text('{"tasks":[]}')
            env = dict(os.environ, R2R_STATE_FILE=str(root / 'state.json'), XDG_STATE_HOME=str(root / 'state'),
                       XDG_CONFIG_HOME=str(root / 'config'), R2R_WEBSOCKET_HOST='127.0.0.1')
            for key in ['R2R_DAEMON_TOKEN', 'R2R_PROCESS_POOL_SIZE', 'R2R_WORKER_COUNT', 'R2R_WORKER_BIN']:
                env.pop(key, None)
            env['PYTHONHOME'] = os.environ.get('R2R_TEST_PYTHON_HOME', '/usr')
            proc = None
            log = open(root / 'daemon.log', 'a')

            def call(command, params=None, success=True):
                body = json.dumps({'command': command, 'params': params or {}}).encode()
                with socket.socket(socket.AF_UNIX) as client:
                    client.settimeout(15)
                    client.connect(str(root / 'daemon.sock'))
                    client.sendall(struct.pack('!I', len(body)) + body)
                    def read(count):
                        data = b''
                        while len(data) < count:
                            part = client.recv(count - len(data))
                            if not part:
                                raise EOFError(command)
                            data += part
                        return data
                    response = json.loads(read(struct.unpack('!I', read(4))[0]))
                    self.assertEqual(response['success'], success, response)
                    return response.get('data', {}) if success else response

            def start():
                nonlocal proc
                proc = subprocess.Popen([str(BUILD / 'bin/r2r_daemon'), str(root / 'node.json')],
                    cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
                def ready():
                    if proc.poll() is not None:
                        raise RuntimeError('daemon exited at startup')
                    try:
                        return call('status').get('ready')
                    except (ConnectionError, FileNotFoundError, OSError):
                        return False
                wait(ready)

            def launch(plan):
                before = {item['session_id'] for item in call('list_sessions', {'limit': 100}).get('sessions', [])}
                call('inject_plan', {'plan': plan})
                return wait(lambda: next((item['session_id'] for item in call('list_sessions', {'limit': 100}).get('sessions', [])
                                          if item['session_id'] not in before), None))

            def terminal(sid):
                def query():
                    report = call('session_report', {'session_id': sid})
                    return report if report['summary']['status'] in ['COMPLETED', 'FAILED', 'CANCELLED'] else None
                return wait(query)

            def held():
                return call('task_devices')['actions']

            def action_plan(filename, duration=100, confirm=True):
                return {'steps': [{'step_id': 'move', 'action': names[0], 'devices': ['robot.arm'],
                        'params': {'report': str(root / filename), 'duration_ms': duration, 'confirm_stop': confirm}}]}

            def receipt(action):
                return {'schema_version': 'r2r.stop.v1', 'activation_id': action['activation_id'], 'stopped': True,
                        'grants': copy.deepcopy(action['grants']), 'evidence': {'controller_state': 'STOPPED', 'queried_action': action['activation_id']}}

            try:
                start()
                # The same implementations run once or as three resident services.
                import yaml
                vla_tasks = yaml.safe_load((vla_example / 'tasks.yaml').read_text())['tasks']
                self.assertEqual({task['id'] for task in vla_tasks},
                                 {'vla_once', 'vla_services'})
                implementations = {}
                for task in vla_tasks:
                    if task['id'] == 'vla_once':
                        implementations[task['id']] = {
                            step['step_id']: step['action'] for step in task['steps']}
                    else:
                        implementations[task['id']] = {
                            step_id: service['primitive']
                            for step_id, service in task['services'].items()}
                self.assertEqual(implementations['vla_once'], {
                    'capture': 'R2R.Example.Observation',
                    'infer': 'R2R.Example.VLA',
                    'move': 'R2R.Example.JointWrite'})
                self.assertEqual(implementations['vla_services'], {
                    'sensors': 'R2R.Example.Observation',
                    'policy': 'R2R.Example.VLA',
                    'arm': 'R2R.Example.JointWrite'})
                for plan in vla_tasks:
                    plan['input']['data_dir'] = str(root / plan['id'])
                    validation = call('validate_plan', {'plan': plan})
                    self.assertTrue(validation['valid'], validation)
                    vla_sid = launch(plan)
                    vla_report = terminal(vla_sid)
                    self.assertEqual(vla_report['summary']['status'], 'COMPLETED', vla_report)
                    records = [json.loads(line) for line in
                        (Path(plan['input']['data_dir']) / 'commands.jsonl').read_text().splitlines()]
                    expected = 1 if plan['id'] == 'vla_once' else 2
                    self.assertEqual(len(records), expected)
                    self.assertEqual(len({item['sample_id'] for item in records}), expected)
                    self.assertEqual([item['activation']['round'] for item in records],
                                     list(range(1, expected + 1)))
                    self.assertFalse(held())
                    results = [e['result'] for e in vla_report['events']
                        if e['status'] == 'COMPLETED' and isinstance(e.get('result'), dict)
                        and 'runtime' in e['result']]
                    self.assertEqual(len(results), expected)
                    self.assertEqual(len({item['runtime']['load_id'] for item in results}), 1)
                    self.assertEqual([item['runtime']['call_index'] for item in results], list(range(1, expected + 1)))
                    self.assertEqual(len({item['request_id'] for item in results}), expected)

                import yaml
                reception_tasks = yaml.safe_load(
                    (reception_example / 'tasks.yaml').read_text())['tasks']
                reception = reception_tasks[0]

                def run_reception(label, *, purpose, purpose_clarification,
                                  drink, drink_clarification, failures=None,
                                  policy=None):
                    plan = copy.deepcopy(reception)
                    base = root / ('reception-' + label)
                    plan['input'].update({
                        'visitor_id': 'visitor-' + label,
                        'purpose_utterance': purpose,
                        'purpose_clarification': purpose_clarification,
                        'drink_utterance': drink,
                        'drink_clarification': drink_clarification,
                    })
                    for name in ['dialogue', 'intent', 'vla', 'robot']:
                        plan['input'][name + '_report'] = str(base / (name + '.jsonl'))
                    if failures:
                        plan['input']['failures'].update(failures)
                    if policy:
                        plan['input']['policy'].update(policy)
                    validation = call('validate_plan', {'plan': plan})
                    self.assertTrue(validation['valid'], validation)
                    session = launch(plan)
                    report = terminal(session)
                    self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                    self.assertFalse(held())
                    return base, report

                # Unclear drink wording is clarified once, normalized to a
                # fixed intent, then routed through VLA planning and arm service.
                base, report = run_reception(
                    'clarify-coffee', purpose='想看看展厅',
                    purpose_clarification='想参观 AI 展区',
                    drink='something warm', drink_clarification='咖啡')
                intent_records = [json.loads(line) for line in
                                  (base / 'intent.jsonl').read_text().splitlines()]
                self.assertEqual([item['phase'] for item in intent_records],
                                 ['purpose', 'purpose_summary', 'drink', 'drink'])
                self.assertEqual([item['outcome'] for item in intent_records],
                                 ['understood', 'understood', 'needs_clarification', 'coffee'])
                self.assertEqual(len({item['load_id'] for item in intent_records}), 1)
                self.assertEqual([item['call_index'] for item in intent_records], [1, 2, 3, 4])
                vla_records = [json.loads(line) for line in
                               (base / 'vla.jsonl').read_text().splitlines()]
                self.assertEqual([item['command']['action'] for item in vla_records],
                                 ['press_door_button', 'prepare_coffee'])
                self.assertEqual(len({item['runtime']['load_id'] for item in vla_records}), 1)
                dialogue_records = [json.loads(line) for line in
                                    (base / 'dialogue.jsonl').read_text().splitlines()]
                self.assertEqual(len({item['load_id'] for item in dialogue_records}), 1)
                self.assertEqual(len({item['request_id'] for item in dialogue_records}),
                                 len(dialogue_records))
                robot_records = [json.loads(line) for line in
                                 (base / 'robot.jsonl').read_text().splitlines()]
                self.assertTrue(all(item['stop_receipt']['stopped'] for item in robot_records))
                self.assertEqual(len({item['runtime']['load_id'] for item in robot_records}), 1)
                self.assertEqual({item['visitor_id'] for item in robot_records},
                                 {'visitor-clarify-coffee'})
                self.assertEqual(next(item['target'] for item in robot_records
                                      if item['action'] == 'tour'), 'exhibition_tour')

                # The other supported drink outcomes select their own routes;
                # declining a drink skips manipulation and continues to the tour.
                for label, drink, expected_action in [
                        ('beverage', '请给我一瓶水', 'fetch_beverage'),
                        ('no-drink', '不需要饮品', None)]:
                    base, report = run_reception(
                        label, purpose='想参观展厅', purpose_clarification='',
                        drink=drink, drink_clarification='')
                    planned = [json.loads(line) for line in
                               (base / 'vla.jsonl').read_text().splitlines()]
                    commands = [item['command']['action'] for item in planned]
                    if expected_action:
                        self.assertEqual(commands,
                                         ['press_door_button', expected_action])
                    else:
                        self.assertEqual(commands, ['press_door_button'])
                    robot_actions = [json.loads(line)['action'] for line in
                                     (base / 'robot.jsonl').read_text().splitlines()]
                    self.assertIn('tour', robot_actions)
                    self.assertEqual(expected_action in robot_actions,
                                     expected_action is not None)

                # A controller-reported action failure follows the same
                # handoff route and prevents the tour from starting.
                base, report = run_reception(
                    'handoff-coffee-failure', purpose='参观展厅',
                    purpose_clarification='', drink='coffee',
                    drink_clarification='', failures={'coffee': True})
                robot_actions = [json.loads(line)['action'] for line in
                                 (base / 'robot.jsonl').read_text().splitlines()]
                self.assertIn('prepare_coffee', robot_actions)
                self.assertNotIn('tour', robot_actions)
                self.assertTrue(any(event['step_id'] == 'handoff' and
                                    event['status'] == 'COMPLETED'
                                    for event in report['events']))

                base, report = run_reception(
                    'handoff-vla-rejected', purpose='参观展厅',
                    purpose_clarification='', drink='coffee',
                    drink_clarification='', policy={'allow_door_button': False})
                plans = [json.loads(line) for line in
                         (base / 'vla.jsonl').read_text().splitlines()]
                self.assertEqual([item['status'] for item in plans], ['rejected'])
                self.assertEqual([json.loads(line)['action'] for line in
                                  (base / 'robot.jsonl').read_text().splitlines()],
                                 ['navigate'])
                self.assertTrue(any(event['step_id'] == 'handoff' and
                                    event['status'] == 'COMPLETED'
                                    for event in report['events']))

                # A second unclear purpose is never guessed; the flow calls
                # staff handoff and does not start drink service or a tour.
                base, report = run_reception(
                    'handoff-unclear', purpose='...', purpose_clarification='',
                    drink='', drink_clarification='')
                self.assertTrue((base / 'dialogue.jsonl').exists())
                vla_records = [json.loads(line) for line in
                               (base / 'vla.jsonl').read_text().splitlines()]
                self.assertEqual([item['command']['action'] for item in vla_records],
                                 ['press_door_button'])
                self.assertTrue(any(event['step_id'] == 'handoff' and
                                    event['status'] == 'COMPLETED'
                                    for event in report['events']))

                base, report = run_reception(
                    'handoff-no-drink-response', purpose='参观展厅',
                    purpose_clarification='', drink='', drink_clarification='')
                intent_records = [json.loads(line) for line in
                                  (base / 'intent.jsonl').read_text().splitlines()]
                self.assertEqual([item['outcome'] for item in intent_records],
                                 ['understood', 'understood',
                                  'needs_clarification', 'needs_staff'])
                robot_actions = [json.loads(line)['action'] for line in
                                 (base / 'robot.jsonl').read_text().splitlines()]
                self.assertNotIn('tour', robot_actions)
                self.assertTrue(any(event['step_id'] == 'handoff' and
                                    event['status'] == 'COMPLETED'
                                    for event in report['events']))

                # A failed approach routes to handoff; no door-button command
                # or other physical action is issued after the failure.
                base, report = run_reception(
                    'handoff-navigation', purpose='参观', purpose_clarification='',
                    drink='不需要', drink_clarification='',
                    failures={'approach': True})
                robot_records = [json.loads(line) for line in
                                 (base / 'robot.jsonl').read_text().splitlines()]
                self.assertEqual([item['action'] for item in robot_records], ['navigate'])
                self.assertEqual(robot_records[0]['status'], 'failed')
                self.assertTrue(any(event['step_id'] == 'handoff' and
                                    event['status'] == 'COMPLETED'
                                    for event in report['events']))

                departure = copy.deepcopy(reception_tasks[1])
                departure['input']['visitor_id'] = 'visitor-left'
                departure['input']['robot_report'] = str(root / 'departure-robot.jsonl')
                departure['input']['dialogue_report'] = str(root / 'departure-dialogue.jsonl')
                validation = call('validate_plan', {'plan': departure})
                self.assertTrue(validation['valid'], validation)
                sid = launch(departure)
                departure_report = terminal(sid)
                self.assertEqual(departure_report['summary']['status'], 'COMPLETED',
                                 departure_report)
                self.assertTrue(any(event['step_id'] == 'visit_phase' and
                                    event['status'] == 'COMPLETED' and
                                    event['result'].get('outcome') == 'INTERRUPTED'
                                    for event in departure_report['events']), departure_report)
                self.assertTrue(any(event['step_id'] == 'visit_phase__1__escort' and
                                    event['status'] == 'CANCELLED'
                                    for event in departure_report['events']), departure_report)
                departure_records = [json.loads(line) for line in
                                     (root / 'departure-robot.jsonl').read_text().splitlines()]
                self.assertEqual(len(departure_records), 1)
                self.assertEqual(departure_records[0]['status'], 'cancelled')
                self.assertTrue(departure_records[0]['stop_receipt']['stopped'])
                self.assertEqual(departure_records[0]['stop_receipt']['activation_id'],
                                 sid + '/visit_phase__1__escort')
                self.assertTrue(any(event['step_id'] == 'departure_notice' and
                                    event['status'] == 'COMPLETED'
                                    for event in departure_report['events']))
                self.assertFalse(held())

                sid = launch(action_plan('normal.jsonl'))
                report = terminal(sid)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertEqual(held(), [])
                self.assertTrue(any(event['status'] == 'DEVICE_RELEASED' for event in report['events']))
                first = next(event['result']['grants'] for event in report['events'] if event['status'] == 'DEVICE_GRANTED')
                cli = subprocess.run([str(BUILD / 'bin/r2r_cli'), '--socket', str(root / 'daemon.sock'), '--json',
                                      'device', 'list'], env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(cli.returncode, 0, cli.stdout + cli.stderr)
                self.assertEqual(json.loads(cli.stdout)['data']['actions'], [])


                # A second session never executes while the first owns the arm.
                sid = launch(action_plan('busy.jsonl', duration=5000))
                active = wait(lambda: next((item for item in held() if item['session_id'] == sid), None))
                wait(lambda: (root / 'busy.jsonl').exists())
                call('reconcile_task_device', {'activation_id': active['activation_id'], 'receipt': receipt(active)}, success=False)
                other = launch(action_plan('must-not-start.jsonl'))
                self.assertEqual(terminal(other)['summary']['status'], 'FAILED')
                self.assertFalse((root / 'must-not-start.jsonl').exists())
                call('cancel', {'session_id': sid})
                terminal(sid)
                wait(lambda: held() == [])
                self.assertIn('stopped', (root / 'busy.jsonl').read_text())

                # A returned action without a correlated receipt stays occupied.
                sid = launch(action_plan('unknown.jsonl', duration=5000, confirm=False))
                active = wait(lambda: next((item for item in held() if item['session_id'] == sid), None))
                wait(lambda: (root / 'unknown.jsonl').exists())
                call('cancel', {'session_id': sid})
                terminal(sid)
                active = wait(lambda: next((item for item in held() if item['session_id'] == sid and not item['in_flight']), None))
                self.assertEqual(active['state'], 'UNKNOWN')
                old_count = len((root / 'unknown.jsonl').read_text().splitlines())
                call('shutdown')
                proc.wait(timeout=15)
                start()
                restored = next(item for item in held() if item['activation_id'] == active['activation_id'])
                self.assertEqual(restored['state'], 'UNKNOWN')
                self.assertEqual(restored['grants'], active['grants'])
                self.assertEqual(len((root / 'unknown.jsonl').read_text().splitlines()), old_count)
                other = launch(action_plan('restart-must-not-start.jsonl'))
                self.assertEqual(terminal(other)['summary']['status'], 'FAILED')
                self.assertFalse((root / 'restart-must-not-start.jsonl').exists())
                wrong = receipt(restored)
                wrong['grants'][0]['fence'] += 1
                call('reconcile_task_device', {'activation_id': restored['activation_id'], 'receipt': wrong}, success=False)
                correct = receipt(restored)
                receipt_file = root / 'controller-receipt.json'
                receipt_file.write_text(json.dumps(correct))
                cli = subprocess.run([str(BUILD / 'bin/r2r_cli'), '--socket', str(root / 'daemon.sock'), '--json',
                                      'device', 'reconcile', restored['activation_id'], '@' + str(receipt_file)],
                                     env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(cli.returncode, 0, cli.stdout + cli.stderr)
                self.assertEqual(json.loads(cli.stdout)['data']['action']['state'], 'RELEASED')
                self.assertEqual(held(), [])
                sid = launch(action_plan('after-reconcile.jsonl'))
                report = terminal(sid)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                latest = next(event['result']['grants'] for event in report['events'] if event['status'] == 'DEVICE_GRANTED')
                self.assertGreater(latest[0]['generation'], first[0]['generation'])
                self.assertGreater(latest[0]['fence'], first[0]['fence'])

                # The same handler primitive also works as an ordinary finite
                # action with downstream dependencies, without a resident loop.
                direct_log = root / 'direct-handler.jsonl'
                sid = launch({'steps': [
                    {'step_id': 'direct', 'action': names[1], 'devices': ['robot.arm'],
                     'params': {'report': str(direct_log), 'weights': 'direct-model',
                                'prompt': 'open door directly', 'confirm_stop': True}},
                    {'step_id': 'after', 'action': names[0], 'depends_on': 'direct',
                     'params': {'duration_ms': 10}}]})
                report = terminal(sid)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertEqual(held(), [])
                record = json.loads(direct_log.read_text())
                self.assertEqual(record['prompt'], 'open door directly')
                self.assertEqual(record['weights'], 'direct-model')
                self.assertEqual(record['stop_receipt']['activation_id'], sid + '/direct')
                self.assertTrue(record['stop_receipt']['grants'])

                # Device grants are per request; one resident model serves both.
                model_log = root / 'service.jsonl'
                plan = {'steps': [{'step_id': 'model', 'action': names[1], 'params': {'report': str(model_log)}},
                    {'step_id': 'first', 'service': 'model', 'devices': ['robot.arm'],
                     'request': {'prompt': 'open door', 'confirm_stop': True}},
                    {'step_id': 'second', 'service': 'model', 'devices': ['robot.arm'], 'depends_on': 'first',
                     'request': {'prompt': 'serve drink', 'confirm_stop': True}}]}
                sid = launch(plan)
                report = terminal(sid)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                records = [json.loads(line) for line in model_log.read_text().splitlines()]
                self.assertEqual(len(records), 2)
                self.assertEqual(records[0]['load_id'], records[1]['load_id'])
                self.assertNotEqual(records[0]['stop_receipt']['grants'], records[1]['stop_receipt']['grants'])
                self.assertEqual(held(), [])

                # The same device contract participates in a phase interruption.
                plan = {'steps': [{'step_id':'phase', 'interrupt':{'when':'source.__success__','timeout_ms':2000},
                    'steps': [
                        {'step_id':'source','action':names[0], 'stop_confirmation':'return',
                         'params':{'duration_ms':600}},
                        {'step_id':'move','action':names[0], 'devices':['robot.arm'],
                         'params':{'duration_ms':5000, 'report':str(root/'phase.jsonl')}}]}]}
                sid = launch(plan)
                report = terminal(sid)
                self.assertEqual(report['summary']['status'], 'COMPLETED', report)
                self.assertEqual(held(), [])
                self.assertTrue(any(event['status']=='DEVICE_RELEASED' for event in report['events']))
                self.assertTrue(any(event['step_id']=='phase' and event['status']=='COMPLETED'
                                    and event['result']['outcome']=='INTERRUPTED' for event in report['events']))

                # A late, correlated service terminal releases ownership after the
                # phase and Session failed, without resuming the original plan.
                late_log = root / 'late-service.jsonl'
                plan = {'steps': [
                    {'step_id': 'model', 'action': names[1], 'params': {'report': str(late_log)}},
                    {'step_id': 'phase', 'interrupt': {'when': 'source.__success__', 'timeout_ms': 20},
                     'steps': [
                        {'step_id': 'source', 'action': names[0], 'stop_confirmation': 'return',
                         'params': {'duration_ms': 350}},
                        {'step_id': 'move', 'service': 'model', 'devices': ['robot.arm'],
                         'request': {'delay_ms': 5000, 'confirm_stop': True, 'stop_delay_ms': 1200}}]},
                    {'step_id': 'after', 'action': names[0], 'depends_on': 'phase',
                     'params': {'duration_ms': 10, 'report': str(root / 'must-not-resume.jsonl')}}]}
                sid = launch(plan)
                report = terminal(sid)
                self.assertEqual(report['summary']['status'], 'FAILED', report)
                pending = next(item for item in held() if item['session_id'] == sid)
                self.assertEqual(pending['state'], 'UNKNOWN')
                self.assertTrue(pending['in_flight'])
                # Query only reads the original service history. A still-running
                # handler has no terminal to return yet and remains occupied.
                cli = subprocess.run([str(BUILD / 'bin/r2r_cli'), '--socket', str(root / 'daemon.sock'), '--json',
                                      'device', 'query', pending['activation_id']],
                                     env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(cli.returncode, 0, cli.stdout + cli.stderr)
                self.assertTrue(json.loads(cli.stdout)['data']['query_sent'])
                call('reconcile_task_device', {'activation_id': pending['activation_id'],
                                              'receipt': receipt(pending)}, success=False)
                wait(lambda: not held())
                report = call('session_report', {'session_id': sid})
                self.assertEqual(report['summary']['status'], 'FAILED', report)
                late = [event for event in report['events'] if event['status'] == 'DEVICE_RELEASED'
                        and event.get('result', {}).get('late_terminal')]
                self.assertEqual(len(late), 1, report)
                records = [json.loads(line) for line in late_log.read_text().splitlines()]
                self.assertEqual(len(records), 1)
                self.assertFalse((root / 'must-not-resume.jsonl').exists())
                queried = call('query_task_device', {'activation_id': pending['activation_id']})
                self.assertFalse(queried['query_sent'])
                self.assertEqual(queried['action']['state'], 'RELEASED')
                sid = launch(action_plan('after-late-receipt.jsonl'))
                self.assertEqual(terminal(sid)['summary']['status'], 'COMPLETED')

                # An abrupt daemon/worker crash preserves ownership, too.
                sid = launch(action_plan('crash.jsonl', duration=5000))
                wait(lambda: (root / 'crash.jsonl').exists())
                before_crash = held()[0]
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait(timeout=10)
                start()
                after_crash = held()[0]
                self.assertEqual(after_crash['activation_id'], before_crash['activation_id'])
                self.assertEqual(after_crash['state'], 'UNKNOWN')
                self.assertEqual(after_crash['grants'], before_crash['grants'])
                time.sleep(.1)
                self.assertEqual(len((root / 'crash.jsonl').read_text().splitlines()), 1)
            except BaseException:
                log.flush()
                print((root / 'daemon.log').read_text()[-30000:])
                raise
            finally:
                if proc is not None and proc.poll() is None:
                    try:
                        call('shutdown')
                        proc.wait(timeout=15)
                    except Exception:
                        os.killpg(proc.pid, signal.SIGKILL)
                        proc.wait()
                log.close()


if __name__ == '__main__':
    unittest.main()
