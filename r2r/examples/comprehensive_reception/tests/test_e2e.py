"""Exercise the complete YAML with real Daemon/Workers and an HTTP model mock."""
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
import yaml
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from mock_model import decide

HERE = Path(__file__).resolve().parents[1]
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / 'r2r_core/tests'))
import test_arbitration_e2e as fixture
from client import reply_data
from r2r import InteractionClient, TaskClient
from r2r.interaction_gateway import Gateway, HTTPServer
RESULTS = Path(os.environ.get('R2R_TEST_OUTPUT', str(REPO / 'build/test-results/comprehensive-reception')))
RESULTS.mkdir(parents=True, exist_ok=True)


class ReceptionE2E(fixture.ArbitrationE2E):
    worker_count = 12

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='r2r-comprehensive-example-')
        self.addCleanup(temporary.cleanup)
        original = fixture.EXAMPLE
        example_root = Path(temporary.name)
        example = example_root / 'examples/reception_arbitration'
        shutil.copytree(original, example)
        (example_root / 'primitives').symlink_to(REPO / 'primitives', target_is_directory=True)
        for primitive in (HERE / 'primitives').glob('*.py'):
            shutil.copy2(primitive, example / 'primitives' / primitive.name)
        fixture.EXAMPLE = example
        try:
            with patch.dict(os.environ, {'R2R_ZENOH_ISOLATED': '1'}):
                super().setUp()
        finally:
            fixture.EXAMPLE = original

    def test_full_reception(self):
        calls, _, release = self.model_server(responder=decide, stream=True)
        release.set()
        plan = yaml.safe_load((HERE / 'tasks.yaml').read_text())['tasks'][0]
        plan['input']['image_root'] = str(self.root / 'frames')
        plan['arbitrators']['reception']['params']['model'] = dict(
            json.loads((self.root / 'profiles.json').read_text())['profiles']['test'],
            image_root=str(self.root / 'frames'))
        validated = self.call('validate_plan', {'plan': plan})
        self.assertTrue(validated['valid'], validated)
        TaskClient(socket_path=str(self.root / 'daemon.sock')).register(plan)
        config = json.loads((HERE / 'interaction.json').read_text())
        gateway = Gateway(config['agents'], {'reception_app': 'a' * 32},
                          permissions=config['permissions'], socket_path=str(self.root / 'daemon.sock'),
                          state_path=str(self.root / 'gateway.db'))
        server = HTTPServer(('127.0.0.1', 0), gateway)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(lambda: (server.shutdown(), server.server_close(), gateway.close(), thread.join(3)))
        client = InteractionClient(f'http://127.0.0.1:{server.server_port}/v1/agents/frontdesk', token='a' * 32)
        sid = fixture.wait(lambda: next((v.get('session_id') for v in gateway.threads.values() if v.get('session_id')), None))
        try:
            fixture.wait(lambda: client.read('camera_frames')['messages'])
            self.assertIn('camera_frames', client.ports()['outputs'])
            # The same frames feed the ordinary startup action and external IO.
            fixture.wait(lambda: 'png' in json.dumps(self.report(sid)))
            self.assertEqual(len(calls), 0, 'empty scene must not wake the model')
            client.write('camera_control', {'data': True}, type='std_msgs/msg/Bool', message_id='visitor-arrives')
            self.expect(sid, 'ACTIVITY_COMPLETED', 'welcome')
            self.assertTrue(any(c['event'].get('type') == 'arbitration.monitor' for c in calls))
            time.sleep(1)
            self.assertEqual(len([c for c in calls if c['event'].get('type') == 'arbitration.monitor']), 1)
            fixture.wait(lambda: client.status()['state'] in ('IDLE', 'LISTENING', 'WAITING_INPUT'))
            fixture.wait(lambda: client.read('spoken_text')['messages'])
            before = len(calls)
            client.write('drink_orders', {'data': 'water'}, type='std_msgs/msg/String', message_id='button-order-1')
            first = fixture.wait(lambda: client.read('order_receipts')['messages'])[-1]['data']
            self.assertEqual(first['receipt']['quantity'], 1)
            self.assertEqual(first['receipt']['beverage'], 'water')
            duplicate = client.write('drink_orders', {'data': 'water'}, type='std_msgs/msg/String', message_id='button-order-1')
            self.assertTrue(duplicate['duplicate'])
            self.assertEqual(len(calls), before)
            client.write('dialogue', {'text': '我要两杯咖啡'}, type='r2r_msgs/msg/Prompt', message_id='dialogue-order-1')
            self.expect(sid, 'ACTIVITY_COMPLETED', 'order_drink')
            ordered = self.seen(sid, 'ACTIVITY_COMPLETED', 'order_drink')['result']['result']['run']['receipt']
            self.assertEqual(ordered['beverage'], 'coffee')
            self.assertEqual(ordered['quantity'], 2)
            self.assertEqual(ordered['load_id'], first['receipt']['load_id'])
            fixture.wait(lambda: any(reply_data(m).get('order_id') == ordered['order_id'] for m in client.read('order_updates')['messages']))
            client.write('guide_requests', {'data': 'reception'}, type='std_msgs/msg/String', message_id='button-guide-1')
            guide = fixture.wait(lambda: client.read('guide_receipts')['messages'])[-1]['data']
            self.assertEqual(guide['destination'], 'reception')
            self.assertEqual(guide['state'], 'MOCK_ARRIVED')
            client.write('dialogue', {'text': '请带我去会议室'}, type='r2r_msgs/msg/Prompt', message_id='dialogue-guide-1')
            self.expect(sid, 'ACTIVITY_COMPLETED', 'guide_visitor')
            client.write('dialogue', {'text': '看看画面'}, type='r2r_msgs/msg/Prompt', message_id='dialogue-image-1')
            fixture.wait(lambda: any(e['status'] == 'ARBITRATION_EVIDENCE' for e in self.events(sid)))
            fixture.wait(lambda: any(isinstance(r['messages'][1]['content'], list) for r in self.model_requests))
            fixture.wait(lambda: any(reply_data(m).get('kind') == 'text.commit' for m in client.read('reply')['messages']))
            reply_kinds = {reply_data(m).get('kind') for m in client.read('reply')['messages']}
            self.assertIn('text.delta', reply_kinds)
            self.assertTrue(list((self.root / 'frames').rglob('*.png')))
            client.write('dialogue', {'text': '我想喝点东西'}, type='r2r_msgs/msg/Prompt', message_id='clarify-drink')
            fixture.wait(lambda: client.status()['state'] == 'WAITING_INPUT')
            fixture.wait(lambda: any(reply_data(m).get('output', {}).get('kind') == 'question' for m in client.read('reply')['messages']))
            completed_before = len([e for e in self.events(sid) if e['status'] == 'ACTIVITY_COMPLETED' and e.get('result', {}).get('activity', {}).get('intent') == 'order_drink'])
            client.write('dialogue', {'text': '水'}, type='r2r_msgs/msg/Prompt', message_id='clarify-answer')
            fixture.wait(lambda: len([e for e in self.events(sid) if e['status'] == 'ACTIVITY_COMPLETED' and e.get('result', {}).get('activity', {}).get('intent') == 'order_drink']) > completed_before)
            self.assertTrue(any(c['context'].get('conversation', {}).get('pending') for c in calls))
            cursor = client.read('order_receipts')['next_cursor']
            client.write('drink_orders', {'data': 'tea'}, type='std_msgs/msg/String', message_id='invalid-order-1')
            self.expect(sid, 'COMPOSITION_EVENT_FAILED')
            self.assertEqual(self.report(sid)['summary']['status'], 'RUNNING')
            client.write('drink_orders', {'data': 'coffee'}, type='std_msgs/msg/String', message_id='recovered-order-1')
            recovery = fixture.wait(lambda: client.read('order_receipts', after=cursor)['messages'])[-1]['data']
            self.assertEqual(recovery['receipt']['load_id'], first['receipt']['load_id'])
            self.assertEqual(recovery['receipt']['quantity'], 1)
            contract = next(c['context']['contract'] for c in calls if 'order_drink' in c['context']['contract']['intents'])
            self.assertEqual(contract['intents']['order_drink']['slots_schema']['properties']['quantity']['default'], 1)
            self.assertNotIn('session_id', client.status())
            monitor_before = len([c for c in calls if c['event'].get('type') == 'arbitration.monitor'])
            client.write('camera_control', {'data': False}, type='std_msgs/msg/Bool', message_id='visitor-leaves')
            time.sleep(2.5)
            client.write('camera_control', {'data': True}, type='std_msgs/msg/Bool', message_id='visitor-returns')
            fixture.wait(lambda: len([c for c in calls if c['event'].get('type') == 'arbitration.monitor']) == monitor_before + 1)
            self.assertEqual(self.report(sid)['summary']['failed_steps'], 0)
            errors = [e for e in self.events(sid) if e['status'] in ('ARBITRATION_ERROR', 'ARBITRATION_FAILED', 'ACTIVITY_FAILED')]
            self.assertEqual(errors, [])
            client.cancel()
            fixture.wait(lambda: client.status()['state'] == 'CANCELLED')
            self.terminal(sid)
            (RESULTS / 'evidence.json').write_text(json.dumps({
                'button_receipt': first, 'guide_receipt': guide, 'recovery_receipt': recovery,
                'model_calls': len(calls), 'monitor_calls': len([c for c in calls if c['event'].get('type') == 'arbitration.monitor']),
                'input_deduplicated': duplicate['duplicate'], 'final_state': client.status(),
                'dialogue_receipt': ordered, 'streamed_reply_kinds': sorted(k for k in reply_kinds if k),
                'clarification_follow_up': True, 'camera_evidence': True, 'monitor_rearmed': True,
                'unified_order_output': True, 'business_tts_output': True,
                'contract': contract}, ensure_ascii=False, indent=2) + '\n')
        finally:
            (RESULTS / 'session-report.json').write_text(json.dumps(self.report(sid), ensure_ascii=False, indent=2) + '\n')
            shutil.copy2(self.root / 'daemon.log', RESULTS / 'daemon.log')
            if (self.root / 'model-contexts.jsonl').exists():
                shutil.copy2(self.root / 'model-contexts.jsonl', RESULTS / 'model-contexts.jsonl')


def load_tests(loader, standard_tests, pattern):
    return unittest.TestSuite([ReceptionE2E('test_full_reception')])


if __name__ == '__main__':
    raise SystemExit(not unittest.TextTestRunner(verbosity=2).run(load_tests(None, None, None)).wasSuccessful())
