"""Contracts for Python's optional native codecs and local RPC bindings."""
import hashlib
import importlib
import json
import math
from pathlib import Path
import random
import socket
import threading
import unittest
import uuid

try:
    native = importlib.import_module('r2r_worker_zenoh')
except ImportError:
    native = None


@unittest.skipUnless(native is not None and hasattr(native, 'query_rpc_value'), 'build the Python bridge extension')
class PythonNativeContracts(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        native.open(json.dumps(dict(mode='peer', listen=dict(endpoints=['tcp/127.0.0.1:0']),
            scouting=dict(multicast=dict(enabled=False), gossip=dict(enabled=False), delay=0))))

    @classmethod
    def tearDownClass(cls):
        native.close()

    def test_exact_json_sizes_and_persisted_fingerprints(self):
        rng = random.Random(20261130)
        values = [None, True, False, -2**63, 2**64-1, -0.0, 1.0, 1e-7, 1e20, 1e21,
                  '\\"\b\f\n\r\t\x00中文🙂\u2028', 'x'*1048576, {}, [], [1, 'a', False]]
        for _ in range(100):
            values.append({'z': ''.join(chr(rng.randrange(128)) for _ in range(rng.randrange(100))),
                           'a': [rng.uniform(-1e20, 1e20), rng.randrange(-2**63, 2**64)]})
        for value in values:
            with self.subTest(value_type=type(value).__name__):
                encoded = json.dumps(value, ensure_ascii=False, separators=(',', ':'), allow_nan=False).encode()
                self.assertEqual(native.json_size(value), len(encoded))
                self.assertEqual(native.json_fingerprint(value), hashlib.sha256(encoded).hexdigest())

    def test_large_container_is_limited_by_wire_size_not_four_mib_descriptors(self):
        value = [0]*100000
        self.assertEqual(native.json_size(value), 200001)

    def test_input_limits_and_invalid_values(self):
        cycle = []; cycle.append(cycle)
        for value in (float('nan'), float('inf'), cycle, {object(): 1}, 'x'*(4*1024*1024)):
            with self.subTest(value_type=type(value).__name__), self.assertRaises((RuntimeError, TypeError, ValueError)):
                native.json_size(value)

    def exchange(self, value, encoding):
        key = 'r2r/ros2/test_' + uuid.uuid4().hex + '/rpc'
        native.declare_rpc_local(key)
        endpoint = native.local_rpc_endpoint(key)
        errors, received = [], []
        def responder():
            try:
                ident, request, used = native.receive_rpc_value(key, 3000)
                received.append(request)
                self.assertEqual(used, encoding)
                self.assertTrue(native.reply_rpc_value(key, ident, request, used))
            except BaseException as error:
                errors.append(error)
        thread = threading.Thread(target=responder)
        thread.start()
        try:
            result = native.query_rpc_value(key, value, 3000, '', encoding, endpoint)
            thread.join(timeout=4)
            self.assertFalse(thread.is_alive())
            if errors:
                raise errors[0]
            self.assertEqual(received, [value])
            self.assertEqual(result, value)
            if isinstance(value, dict) and 'zero' in value:
                self.assertEqual(math.copysign(1, result['zero']), -1)
        finally:
            thread.join(timeout=4)
            native.undeclare_rpc(key)

    def test_packed_and_legacy_json_local_exchange(self):
        for encoding in ('json', 'msgpack'):
            self.exchange(dict(unicode='水🙂', data='x'*1048576, numbers=[-2**63, 2**64-1], zero=-0.0), encoding)
        self.assertGreater(native.rpc_transport_stats()['local_calls'], 0)

    def test_malformed_packed_request_does_not_stop_provider_receiver(self):
        from r2r.ros import RosBridgeClient, RosProvider
        endpoint = 'test_' + uuid.uuid4().hex
        provider = RosProvider(endpoint=endpoint, transport=native)
        provider.service('add', 'example_interfaces/srv/AddTwoInts',
                         lambda request, ctx: ctx.result(dict(sum=request['a']+request['b'])))
        provider.start()
        stopped = threading.Event()
        def work():
            while not stopped.is_set():
                provider.process_one(.01)
        worker = threading.Thread(target=work)
        worker.start()
        try:
            raw = native.query_rpc(provider.rpc_key, b'R2RP\x01\xc1', 3000)
            self.assertTrue(raw.startswith(b'R2RP'))
            client = RosBridgeClient(endpoint, transport=native)
            self.assertEqual(client.call_service('add', dict(a=19, b=23)).result(3), dict(sum=42))
            request_id = uuid.uuid4().hex
            self.assertEqual(client.call_service('add', dict(a=1, b=2), request_id=request_id).result(3), dict(sum=3))
            self.assertEqual(client.call_service('add', dict(a=1, b=2), request_id=request_id).result(3), dict(sum=3))
            from r2r.ros import RosError
            with self.assertRaises(RosError) as conflict:
                client.call_service('add', dict(a=1, b=3), request_id=request_id)
            self.assertEqual(conflict.exception.code, 'REQUEST_CONFLICT')
        finally:
            stopped.set()
            worker.join(timeout=3)
            provider.close()

    def test_legacy_json_decode_and_fingerprint_keep_large_integers_and_numeric_keys(self):
        from r2r.ros_protocol import serialized_size, fingerprint
        value = {'number': 2**100, 7: 'seven'}
        encoded = json.dumps(value, ensure_ascii=False, separators=(',', ':')).encode()
        self.assertEqual(serialized_size(value), len(encoded))
        self.assertEqual(fingerprint(value), hashlib.sha256(encoded).hexdigest())
        key = 'r2r/ros2/test_' + uuid.uuid4().hex + '/rpc'
        native.declare_rpc_local(key)
        replies, errors = [], []
        def send():
            try:
                replies.append(json.loads(native.query_rpc(key, encoded, 3000)))
            except BaseException as error:
                errors.append(error)
        sender = threading.Thread(target=send)
        sender.start()
        try:
            ident, request, encoding = native.receive_rpc_value(key, 3000)
            self.assertEqual(request, {'number': 2**100, '7': 'seven'})
            self.assertEqual(encoding, 'json')
            native.reply_rpc(key, ident, encoded)
            sender.join(timeout=4)
            if errors:
                raise errors[0]
            self.assertEqual(replies, [request])
        finally:
            sender.join(timeout=4)
            native.undeclare_rpc(key)

    def test_readonly_frame_keeps_payload_alive_after_undeclare(self):
        key = 'r2r/ros2/test_' + uuid.uuid4().hex + '/rpc'
        native.declare_subscriber('buffer_receiver', key)
        native.declare_publisher('buffer_sender', key)
        value = b'R2RM' + b'x'*1048576
        native.publish('buffer_sender', value)
        frame = native.read_view('buffer_receiver', 3000)
        self.assertIsNotNone(frame)
        view = memoryview(frame)
        self.assertTrue(view.readonly)
        native.undeclare('buffer_receiver')
        native.undeclare('buffer_sender')
        self.assertEqual(bytes(view), value)
        with self.assertRaises(TypeError):
            view[0] = 1


if __name__ == '__main__':
    unittest.main()
