"""SDK contracts: deterministic waiting, cursor observation and single-attempt errors."""
import json
import os
from pathlib import Path
import socket
import struct
import sys
import tempfile
import threading
import unittest
from unittest.mock import Mock

sys.path.insert(0, os.environ.get('R2R_TEST_PYTHON_PACKAGE', str(Path(__file__).resolve().parents[1] / 'python_runtime')))
from r2r import CapabilityClient, TaskClient, SessionClient, DaemonClient, DaemonError, StepManagementError


class DeveloperApiTests(unittest.TestCase):
    def websocket_exchange(self, handler, operation, *, timeout=2):
        try:
            from websockets.sync.server import serve
        except ImportError:
            self.skipTest("optional WebSocket extra is not installed")
        with serve(handler, '127.0.0.1', 0, subprotocols=['r2r-protocol']) as server:
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                client = TaskClient(url='ws://127.0.0.1:' + str(server.socket.getsockname()[1]), token='test', timeout=timeout)
                return operation(client)
            finally:
                server.shutdown()
                thread.join(3)

    def test_websocket_correlates_notifications_and_progress_without_replaying(self):
        captured = []
        def handler(peer):
            request = json.loads(peer.recv()); captured.append(request)
            peer.send(json.dumps(dict(type='task_update', data={})))
            peer.send(json.dumps(dict(request_id='unrelated', success=True, data={})))
            peer.send(json.dumps(dict(request_id=request['request_id'], success=True, data=dict(is_final=False))))
            peer.send(json.dumps(dict(request_id=request['request_id'], success=True, data=dict(session_id='one'))))
        value = self.websocket_exchange(handler, lambda c: c.run('demo', expected={'revision': 1}))
        self.assertEqual(value, dict(session_id='one'))
        self.assertEqual(len(captured), 1)
        self.assertEqual(captured[0]['params']['__token'], 'test')
        self.assertEqual(captured[0]['command'], 'task_run')

    def test_websocket_preserves_server_failure_and_does_not_retry(self):
        captured = []
        def handler(peer):
            request = json.loads(peer.recv()); captured.append(request)
            peer.send(json.dumps(dict(request_id=request['request_id'], success=False,
                error=dict(code='EVENT_BACKPRESSURE', message='full', details=dict(source='camera')))))
        with self.assertRaises(DaemonError) as caught:
            self.websocket_exchange(handler, lambda c: c.run('demo', expected={'revision': 1}))
        self.assertEqual(caught.exception.code, 'EVENT_BACKPRESSURE')
        self.assertEqual(caught.exception.details, dict(source='camera'))
        self.assertEqual(len(captured), 1)

    def test_websocket_rejected_business_response_is_preserved(self):
        def handler(peer):
            request = json.loads(peer.recv())
            peer.send(json.dumps(dict(request_id=request['request_id'], success=True,
                                     data=dict(accepted=False, code='CONFLICT'))))
        with self.assertRaises(DaemonError):
            self.websocket_exchange(handler, lambda c: c.run('demo', expected={'revision': 1}))

    def test_websocket_timeout_and_invalid_endpoint(self):
        for url in ('http://localhost', 'ws://', 'ws://name:secret@localhost', 'ws://localhost/#fragment'):
            with self.subTest(url=url), self.assertRaises(ValueError):
                DaemonClient(url=url)
        def handler(peer):
            peer.recv()
            try:
                peer.recv(timeout=1)
            except Exception:
                pass
        with self.assertRaises(TimeoutError):
            self.websocket_exchange(handler, lambda c: c.run('demo', expected={'revision': 1}), timeout=.15)

    def test_network_status_is_one_cached_query(self):
        client = DaemonClient(); client.call = Mock(return_value={'schema_version': 'r2r.network.v1'})
        self.assertEqual(client.network_status()['schema_version'], 'r2r.network.v1')
        client.call.assert_called_once_with('network_status')

    def test_debug_options_and_cursor_pinning_are_explicit(self):
        tasks=TaskClient();tasks.call=Mock(return_value={})
        tasks.run('task',debug={'start_paused':True},run_request_id='stable',expected={'revision':7})
        tasks.call.assert_called_once_with('task_run',dict(task_id='task',params={},expected_revision=7,debug={'start_paused':True},run_request_id='stable'))
        client=SessionClient();client.call=Mock(return_value={})
        client.step('session',step_id='ready',expected={'revision':8},request_id='one')
        client.call.assert_called_with('session_debug',dict(session_id='session',action='step',expected_revision=8,step_id='ready',request_id='one'))
        client.snapshot('session',offset=100,expected_cursor=20)
        client.call.assert_called_with('session_snapshot',dict(session_id='session',offset=100,limit=100,expected_cursor=20,include_runtime=False))
        client.payload('session',15,offset=10,limit=100)
        client.call.assert_called_with('session_payload',dict(session_id='session',cursor=15,offset=10,limit=100))

    def test_capture_calls_and_offline_alignment(self):
        from r2r.capture import align_records
        client = SessionClient(); client.call = Mock(return_value={})
        channels = [dict(step_id='camera', port='frames')]
        client.capture_start('s', channels, duration_ms=500, capture_blobs=False)
        args = client.call.call_args
        self.assertEqual(args.args[0], 'channel_capture')
        self.assertEqual(args.args[1]['channels'], channels)
        self.assertFalse(args.args[1]['capture_blobs'])
        client.capture_stop('a'*32)
        client.call.assert_called_with('channel_capture', dict(action='stop', capture_id='a'*32))
        groups = align_records([dict(cursor=1, channel=0, received_offset_ns=10),
                               dict(cursor=2, channel=1, received_offset_ns=12),
                               dict(cursor=3, channel=0, received_offset_ns=13)], tolerance_ns=3, channel_ids=[0,1,2])
        self.assertIsNone(groups[0]["frames"][2])
        self.assertEqual(groups[0]['delta_ns'][1], 2)
        self.assertIsNone(groups[1]['frames'][1])

    def test_capture_download_checksums_and_preserves_existing_files(self):
        import hashlib
        from r2r.capture import download_capture
        content = b'capture archive'
        metadata = dict(size_bytes=len(content), sha256=hashlib.sha256(content).hexdigest())
        def call(command, params):
            offset=params['offset']; data=content[offset:offset+4]
            return dict(data=data.hex(), offset=offset, next_offset=offset+len(data),
                        total_bytes=len(content), has_more=offset+len(data)<len(content))
        with tempfile.TemporaryDirectory() as root:
            path=Path(root)/'capture.tar'
            download_capture(call,'a'*32,metadata,path)
            self.assertEqual(path.read_bytes(),content)
            with self.assertRaises(FileExistsError):download_capture(call,'a'*32,metadata,path)
            bad=Path(root)/'bad.tar'
            with self.assertRaises(ValueError):download_capture(call,'a'*32,dict(metadata,sha256='bad'),bad)
            self.assertFalse(bad.exists())
            self.assertFalse(list(Path(root).glob('.bad.tar.*')))

    def test_capture_download_handles_short_and_failed_writes(self):
        import hashlib
        from r2r.capture import download_capture
        content = b'capture archive'
        metadata = dict(size_bytes=len(content), sha256=hashlib.sha256(content).hexdigest())
        def call(command, params):
            return dict(data=content.hex(), offset=0, next_offset=len(content),
                        total_bytes=len(content), has_more=False)
        class ShortWriter:
            def __init__(self):
                self.content = bytearray()
            def write(self, data):
                count = min(3, len(data))
                self.content.extend(data[:count])
                return count
        output = ShortWriter()
        download_capture(call, 'a' * 32, metadata, output)
        self.assertEqual(output.content, content)
        for count in (0, None, -1, len(content) + 1):
            with self.subTest(count=count), self.assertRaises(OSError):
                download_capture(call, 'a' * 32, metadata, Mock(write=Mock(return_value=count)))

    def test_task_validation_preserves_invalid_business_result(self):
        tasks = TaskClient()
        tasks.call = Mock(return_value={'valid': False, 'issues': [{'code': 'BAD_PLAN'}]})
        plan = {'steps': []}
        self.assertFalse(tasks.validate(plan)['valid'])
        tasks.call.assert_called_once_with('validate_plan', {'plan': plan})

    def test_capabilities_do_not_eagerly_import_all_primitives(self):
        client = CapabilityClient()
        client.call = Mock(return_value={})
        client.primitives()
        client.call.assert_called_with('list_primitives', {'warm': False})
        client.describe('R2R.Mock.Model')
        client.call.assert_called_with('describe_primitive', {'primitive_id': 'R2R.Mock.Model'})

    def test_send_event_generates_identity_and_preserves_explicit_envelope(self):
        client = SessionClient()
        client.call = Mock(return_value={'accepted': True})
        data = {'text': '咖啡'}
        client.send_event('session', 'speech', data)
        event = client.call.call_args.args[1]['event']
        self.assertEqual(event['data'], data)
        self.assertTrue(event['event_id'])
        self.assertNotIn('event_id', data)
        client.send_event('session', 'speech', data, event_id='utterance_7', event_type='speech.final', timestamp_ms=100, correlation={'turn': 2})
        self.assertEqual(client.call.call_args.args[1]['event'], {
            'event_id': 'utterance_7', 'data': data, 'type': 'speech.final', 'timestamp_ms': 100, 'correlation': {'turn': 2}})

    def test_wait_returns_failure_and_timeout_does_not_cancel(self):
        client = SessionClient()
        client.get = Mock(return_value={'summary': {'status': 'FAILED'}})
        client.cancel = Mock()
        self.assertEqual(client.wait('session')['summary']['status'], 'FAILED')
        client.get.return_value = {'summary': {'status': 'RUNNING'}}
        with self.assertRaises(TimeoutError):
            client.wait('session', timeout=0)
        client.cancel.assert_not_called()
        with self.assertRaises(ValueError):
            client.wait('session', interval=0)

    def test_watch_retains_gaps_and_drains_terminal_tail(self):
        client = SessionClient()
        pages = [dict(events=[{'status': 'RUNNING'}], gap=True, next_cursor=20, has_more=False),
                 dict(events=[{'status': 'SESSION_COMPLETED'}], gap=False, next_cursor=21, has_more=False)]
        client.events = Mock(side_effect=pages)
        client.get = Mock(return_value={'summary': {'status': 'COMPLETED'}})
        self.assertEqual(list(client.watch('session')), pages)
        self.assertEqual(client.events.call_args.kwargs['after'], 20)

    def test_watch_paginates_without_skipping(self):
        client = SessionClient()
        pages = [dict(events=[{}], gap=False, next_cursor=1, has_more=True),
                 dict(events=[{}], gap=False, next_cursor=2, has_more=False),
                 dict(events=[], gap=False, next_cursor=2, has_more=False)]
        client.events = Mock(side_effect=pages)
        client.get = Mock(return_value={'summary': {'status': 'CANCELLED'}})
        self.assertEqual(len(list(client.watch('session'))), 2)
        self.assertEqual([c.kwargs['after'] for c in client.events.call_args_list], [0, 1, 2])

    def test_error_alias_retains_old_exception_handlers(self):
        self.assertIs(DaemonError, StepManagementError)
        error = DaemonError({'success': False, 'message': 'bad event', 'error': {
            'code': 'EVENT_BACKPRESSURE', 'message': 'queue full', 'retryable': False, 'details': {'source': 'speech'}}})
        self.assertEqual(error.code, 'EVENT_BACKPRESSURE')
        self.assertEqual(error.details, {'source': 'speech'})
        self.assertEqual(str(error), 'queue full')

    def test_real_unix_transport_correlates_success_and_errors_without_retry(self):
        with tempfile.TemporaryDirectory() as root:
            path = str(Path(root) / 'daemon.sock')
            with socket.socket(socket.AF_UNIX) as server:
                server.bind(path)
                server.listen()
                captured = []
                def read(sock, size):
                    result = b''
                    while len(result) < size:
                        chunk = sock.recv(size-len(result))
                        if not chunk: raise EOFError()
                        result += chunk
                    return result
                def respond():
                    with server.accept()[0] as peer:
                        size = struct.unpack('!I', read(peer, 4))[0]
                        req = json.loads(read(peer, size))
                        captured.append(req)
                        body = json.dumps(dict(request_id=req['request_id'], success=False, message='conflict',
                            data={}, error=dict(code='REVISION_CONFLICT', details={}, retryable=False))).encode()
                        # Deliberately fragment frame header and body.
                        frame = struct.pack('!I', len(body)) + body
                        for start in range(0, len(frame), 3): peer.sendall(frame[start:start+3])
                worker = threading.Thread(target=respond)
                worker.start()
                with self.assertRaises(DaemonError) as caught:
                    DaemonClient(socket_path=path, token='test-token').call('task_run', {'task_id': 'once'})
                worker.join(3)
                self.assertFalse(worker.is_alive())
                self.assertEqual(caught.exception.code, 'REVISION_CONFLICT')
                self.assertEqual(len(captured), 1)
                self.assertEqual(captured[0]['params']['__token'], 'test-token')

    def test_progress_frames_do_not_finish_or_retry_a_mutating_call(self):
        for fail in (False, True):
            with self.subTest(fail=fail), tempfile.TemporaryDirectory() as root:
                path = str(Path(root) / 'daemon.sock')
                with socket.socket(socket.AF_UNIX) as server:
                    server.bind(path)
                    server.listen()
                    def read(peer, count):
                        result = b''
                        while len(result) < count:
                            result += peer.recv(count - len(result))
                        return result
                    def respond():
                        with server.accept()[0] as peer:
                            size = struct.unpack('!I', read(peer, 4))[0]
                            request = json.loads(read(peer, size))
                            for data, success in (({'is_final': False, 'done': 1}, True),
                                                  ({'is_final': True, 'done': 2}, not fail)):
                                body = json.dumps(dict(request_id=request['request_id'], success=success,
                                                       message='transfer', data=data)).encode()
                                peer.sendall(struct.pack('!I', len(body)) + body)
                    worker = threading.Thread(target=respond)
                    worker.start()
                    client = DaemonClient(socket_path=path)
                    if fail:
                        with self.assertRaises(DaemonError):
                            client.call('transfer_file')
                    else:
                        self.assertEqual(client.call('transfer_file')['done'], 2)
                    worker.join(3)
                    self.assertFalse(worker.is_alive())


if __name__ == '__main__': unittest.main()
