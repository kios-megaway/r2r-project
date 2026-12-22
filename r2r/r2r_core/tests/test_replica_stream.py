"""Focused regression coverage for continuous replica Stream routing."""
import itertools
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, os.environ.get('R2R_TEST_PYTHON_PACKAGE', str(ROOT / 'python_runtime')))
from r2r.replica_stream import CycleWindow, ReplicaStream, field_value, pack, unpack


class ProtocolBackpressureTests(unittest.TestCase):
    def test_internal_protocol_publishers_preserve_bursts_and_are_reused(self):
        from unittest.mock import Mock
        from r2r.replica_stream import WorkerStreamTransport
        transport = WorkerStreamTransport.__new__(WorkerStreamTransport)
        transport.bridge = Mock()
        transport.publishers = {}
        transport.publisher_serial = 0
        transport.stage_protocol = False
        for index in range(32):
            transport.send('pool/worker/b/inc-b', bytes([index]))
        transport.bridge.advertise_topic.assert_called_once_with(
            '__replica_stream_pub__:0', 'pool/worker/b/inc-b', 'block')
        transport.bridge.declare_publisher.assert_not_called()
        assert transport.bridge.publish.call_count == 32

    def test_business_readiness_handshake_is_preserved(self):
        from unittest.mock import Mock
        from r2r.replica_stream import WorkerStreamTransport
        transport = WorkerStreamTransport.__new__(WorkerStreamTransport)
        transport.bridge = Mock()
        transport.publishers = {}
        transport.publisher_serial = 0
        transport.send('business/output', b'data', ready_ids=('sink',))
        transport.bridge.declare_publisher.assert_called_once_with(
            '__replica_stream_pub__:0', 'business/output', 'zenoh', ['sink'])


class FakePrimitive:
    params = {'__replica_stream_tunnels': {
        'in:frames': {'direction': 'input', 'primitive_port': 'frames', 'topic': 'frame_bus', '__stream_source': ['camera', 'frame']},
        'out:actions': {'direction': 'output', 'primitive_port': 'actions', 'topic': 'action_bus'}
    }}

    def serve(self, request, context):
        assert request['port'] == 'frames'
        return {'actions': {'sample_id': request['message']['sample_id'], 'replica': context.replica_id}}

    def import_state(self, state, context):
        self.state = state

    def export_state(self, context):
        return getattr(self, 'state', {})


class FakeEndpoint:
    session_id = 'session'
    epoch = 'inc-b'
    service_id = 'b'
    service_cancelled = staticmethod(lambda: False)

    def __init__(self, service_id='b', epoch='inc-b', tunnels=None):
        self.service_id = service_id
        self.epoch = epoch
        self.primitive = FakePrimitive()
        self._state_policy = {
            'token': 'token',
            'scheduling': {'max_replicas': 2, 'stream': {
                'input_mode': 'partitioned', 'output_mode': 'latest',
                'partition_key': 'json.sample_id', 'queue_capacity': 4,
                'frame_timeout_ms': 1000}},
        }


class FakeTransport:
    def __init__(self):
        self.subscriptions = {}
        self.inboxes = {}
        self.sent = []

    def subscribe(self, name, topic, capacity=64, ready_id=''):
        self.subscriptions[name] = topic
        self.inboxes.setdefault(name, [])

    def unsubscribe(self, name):
        self.subscriptions.pop(name, None)
        self.inboxes.pop(name, None)

    def send(self, topic, raw, ready_ids=()):
        self.sent.append((topic, raw, ready_ids))

    def unpublish(self, topic):
        pass

    def read(self, name):
        inbox = self.inboxes.get(name, [])
        return inbox.pop(0) if inbox else None

    def decode(self, port, raw, **kwargs):
        return json.loads(raw)

    def decode_mode(self, port, raw, mode):
        return json.loads(raw) if mode == 'read' else raw

    def encode(self, port, value, sequence, **kwargs):
        return json.dumps(value).encode()

    def close(self):
        pass


class ReplicaStreamTests(unittest.TestCase):
    def setUp(self):
        self.transport = FakeTransport()
        self.clock_value = 1.0
        self.stream = ReplicaStream(FakeEndpoint(), self.transport, lambda: self.clock_value)

    def ports(self, model='one_to_one', capacity=4):
        endpoint = FakeEndpoint()
        endpoint._state_policy['scheduling']['stream'].update(processing=model, queue_capacity=capacity)
        self.stream = ReplicaStream(endpoint, self.transport, lambda: self.clock_value)
        return self.stream.processing

    def topology(self):
        self.stream.topology({
            'token': 'token', 'instance_id': 'inc-b', 'generation': 1,
            'aggregator': 'a', 'members': {'a': 'inc-a', 'b': 'inc-b'},
            'committed': True,
        })

    def test_durable_replication_and_aggregator_takeover(self):
        with tempfile.TemporaryDirectory() as directory:
            endpoints = [FakeEndpoint('a', 'inc-a'), FakeEndpoint('b', 'inc-b')]
            for endpoint in endpoints:
                endpoint._state_policy['scheduling']['stream'].update(
                    processing='one_to_one', retry_safe=True, output_mode='ordered', partition_key='sample_id')
            a, b = [ReplicaStream(endpoint, FakeTransport(), lambda: self.clock_value, directory)
                    for endpoint in endpoints]
            for stream in (a, b):
                stream.topology(dict(token='token', instance_id=stream.incarnation, generation=1,
                    aggregator='a', recovery_peer='b', members={'a':'inc-a', 'b':'inc-b'}, committed=True))
            def deliver(source, target):
                for topic, raw, _ in source.transport.sent:
                    for name, subscription in target.transport.subscriptions.items():
                        if subscription == topic:
                            target.transport.inboxes[name].append(raw)
                source.transport.sent.clear()
            a._sync_journal(); deliver(a, b); b._sync_journal(); deliver(b, a); a._sync_journal()
            self.assertTrue(a.peer_seeded)
            a._accept('frames', b'{"sample_id":"one"}')
            self.assertFalse(a._journal_ready(a.journal.revision))
            self.clock_value += .02
            a._sync_journal(); deliver(a, b); b._sync_journal(); deliver(b, a); a._sync_journal()
            self.assertTrue(a._journal_ready(a.journal.revision))
            self.assertEqual(b.journal.changes(0), [])
            identity = a.queue[0]['source_epoch']
            a.close()
            b.topology(dict(token='token', instance_id='inc-b', generation=2,
                aggregator='b', members={'b':'inc-b'}, committed=True))
            self.assertEqual(len(b.queue), 1)
            self.assertEqual(b.queue[0]['source_epoch'], identity)
            self.assertEqual(b.queue[0]['attempt'], 1)
            self.assertEqual(b.stats['retried'], 1)
            b.close()

    def test_checkpoint_chunks_install_atomically_over_frame_budget(self):
        from r2r.stream_journal import StreamJournal
        with tempfile.TemporaryDirectory() as directory:
            source, target = StreamJournal(directory, 'source'), StreamJournal(directory, 'target')
            def accept(journal, sequence, size):
                journal.append(pack(dict(kind='accept', item=dict(sequence=sequence), meta={}),
                                    [b'x' * size]), keep_change=False)
            # A queue can exceed the per-message budget while every input remains valid.
            for seq in range(1, 10):
                accept(source, seq, 8 * 1024**2)
            accept(target, 99, 3)
            seed = source.checkpoint()
            try:
                self.assertGreater(seed.size, 64 * 1024**2)
                first = None
                for index in range(seed.count):
                    seed.index = index
                    header = dict(seed=seed.id, chunk=index, bytes=seed.size, revision=seed.revision)
                    raw = seed.chunk()
                    if index == 0:
                        first = (header, raw)
                    if index == 1:
                        # Retransmitting the previous block cannot append it twice.
                        self.assertEqual(target.receive_checkpoint(*first), (1, False))
                    next_chunk, installed = target.receive_checkpoint(header, raw)
                    self.assertEqual(next_chunk, index + 1)
                    self.assertEqual(installed, index == seed.count - 1)
                    if index == 0:
                        self.assertEqual(target.db.execute('SELECT seq FROM frames').fetchall(), [(99,)])
                self.assertEqual(target.revision, source.revision)
                self.assertEqual(target.db.execute('SELECT count(*),sum(length(input)) FROM frames').fetchone(),
                                 (9, 72 * 1024**2))
                self.assertEqual(target.receive_checkpoint(header, raw), (seed.count, True))
            finally:
                seed.close()
                source.close()
                target.close()

    def test_routing_generation_preserves_journal_transfer_and_acknowledgement(self):
        with tempfile.TemporaryDirectory() as directory:
            a, b = [ReplicaStream(FakeEndpoint(member, 'inc-' + member), FakeTransport(),
                                  lambda: self.clock_value, directory) for member in ('a', 'b')]
            def topology(generation, **updates):
                message = dict(token='token', generation=generation, aggregator='a',
                               recovery_peer='b', members={'a': 'inc-a', 'b': 'inc-b'}, committed=True)
                message.update(updates)
                for stream in (a, b):
                    stream.topology(dict(message, instance_id=stream.incarnation))
            def transfer(source, target):
                for topic, raw, _ in source.transport.sent:
                    for name, subscription in target.transport.subscriptions.items():
                        if subscription == topic:
                            target.transport.inboxes[name].append(raw)
                source.transport.sent.clear()
            topology(1)
            a._sync_journal()
            seed = a.journal_seed
            transfer(a, b)
            b._sync_journal()
            installed = b.journal.installed_seed
            # The old-generation ACK is lost. The same snapshot must resume in generation 2.
            b.transport.sent.clear()
            topology(2, compute_target='b')
            self.assertIs(a.journal_seed, seed)
            self.assertEqual(b.journal.installed_seed, installed)
            a._sync_journal(); transfer(a, b); b._sync_journal(); transfer(b, a); a._sync_journal()
            self.assertTrue(a.peer_seeded)
            a._accept('frames', b'{"sample_id": "queued"}')
            self.clock_value += .02
            a._sync_journal(); transfer(a, b); b._sync_journal(); transfer(b, a); a._sync_journal()
            revision = a.peer_revision
            self.assertTrue(a._journal_ready(a.journal.revision))
            topology(3, compute_target='a')
            self.assertTrue(a.peer_seeded)
            self.assertEqual(a.peer_revision, revision)
            self.assertTrue(a._journal_ready(a.journal.revision))
            a._sync_journal()
            self.assertIsNone(a.journal_seed)
            # Reusing a member name with a new process requires a new snapshot.
            a.topology(dict(token='token', generation=4, aggregator='a', recovery_peer='b',
                members={'a': 'inc-a', 'b': 'replacement'}, committed=True, instance_id='inc-a'))
            self.assertFalse(a.peer_seeded)
            self.assertEqual(a.peer_revision, 0)
            a.close(); b.close()

    def test_journal_window_bounds_slow_peer_and_retries_lost_ack(self):
        with tempfile.TemporaryDirectory() as directory:
            a, b = [ReplicaStream(FakeEndpoint(member, 'inc-' + member), FakeTransport(),
                                  lambda: self.clock_value, directory) for member in ('a', 'b')]
            for stream in (a, b):
                stream.topology(dict(token='token', instance_id=stream.incarnation, generation=1,
                    aggregator='a', recovery_peer='b', members={'a': 'inc-a', 'b': 'inc-b'}, committed=True))
            def transfer(source, target):
                for topic, raw, _ in source.transport.sent:
                    for name, subscription in target.transport.subscriptions.items():
                        if subscription == topic:
                            target.transport.inboxes[name].append(raw)
                source.transport.sent.clear()
            a._sync_journal(); transfer(a, b); b._sync_journal(); transfer(b, a); a._sync_journal()
            self.assertTrue(a.peer_seeded)
            for _ in range(12):
                a._journal('meta')
            a._sync_journal()
            self.assertEqual(len(a.transport.sent), a.capacity)
            first_window = a.journal_batch_until
            for _ in range(20):
                self.clock_value += .01
                # Routine topology heartbeats must not reset the retransmission deadline.
                a.topology(dict(token='token', instance_id='inc-a', generation=1,
                    aggregator='a', recovery_peer='b', members={'a': 'inc-a', 'b': 'inc-b'}, committed=True))
                a._sync_journal()
            self.assertEqual(len(a.transport.sent), a.capacity)
            transfer(a, b); b._sync_journal()
            self.assertEqual(b.journal.revision, first_window)
            # Drop the ACK, add new records, then retransmit only the outstanding window.
            b.transport.sent.clear()
            a._journal('meta')
            self.clock_value += .1
            a._sync_journal()
            self.assertEqual([unpack(raw)[0]['revision'] for _, raw, _ in a.transport.sent],
                             list(range(1, first_window + 1)))
            self.assertEqual(a.journal_batch_until, first_window)
            transfer(a, b); b._sync_journal(); transfer(b, a); a._sync_journal()
            self.assertEqual(a.peer_revision, first_window)
            self.assertLessEqual(len(a.transport.sent), a.capacity)
            for _ in range(4):
                transfer(a, b); b._sync_journal(); transfer(b, a); a._sync_journal()
            self.assertTrue(a._journal_ready(a.journal.revision))
            self.assertEqual(a.journal.changes(0), [])
            a.close(); b.close()

    def test_journal_revisions_survive_signed_32_bit_boundary(self):
        from r2r.stream_journal import StreamJournal
        with tempfile.TemporaryDirectory() as directory:
            journal = StreamJournal(directory, 'long-lived')
            with journal.db:
                journal.db.execute('UPDATE progress SET revision=?', (2**31-1,))
            journal.revision = 2**31-1
            journal.append(pack(dict(kind='meta', meta={})), keep_change=False)
            journal.close()
            restored = StreamJournal(directory, 'long-lived')
            self.assertEqual(restored.revision, 2**31)
            restored.close()

    def test_partial_checkpoint_and_old_ack_cannot_release_capacity(self):
        with tempfile.TemporaryDirectory() as directory:
            stream = ReplicaStream(FakeEndpoint('a', 'inc-a'), FakeTransport(), lambda: self.clock_value, directory)
            stream.topology(dict(token='token', instance_id='inc-a', generation=1,
                aggregator='a', recovery_peer='b', members={'a':'inc-a','b':'inc-b'}, committed=True))
            stream._sync_journal()
            seed = stream.journal_seed
            stream.transport.inboxes['replica:journal'].append(pack(dict(kind='journal_ack', token='token',
                generation=1, sender='b', instance_id='inc-b', revision=seed.revision,
                seed='old-seed', next_chunk=seed.count, installed=True)))
            stream._sync_journal()
            self.assertFalse(stream.peer_seeded)
            self.assertFalse(stream._journal_ready(0))
            stream.close()

    def test_cycle_counters_remain_monotonic_after_window_rolls(self):
        window = CycleWindow(dict(id='latency', period_ms=10))
        for _ in range(140):
            window.record_latency(20)
        for _ in range(140):
            window.record_latency(1)
        status = window.status()
        self.assertEqual(status['miss_rate'], 0)
        self.assertEqual(status['samples'], 128)
        self.assertEqual(status['total_samples'], 280)
        self.assertEqual(status['total_misses'], 140)

    def test_recovery_without_retry_contract_fences_uncertain_frame(self):
        with tempfile.TemporaryDirectory() as directory:
            first = ReplicaStream(FakeEndpoint('a', 'inc-a'), FakeTransport(), lambda: self.clock_value, directory)
            first.config['partition_key'] = 'sample_id'
            first.topology(dict(token='token', instance_id='inc-a', generation=1,
                aggregator='a', members={'a':'inc-a'}, committed=True))
            first._accept('frames', b'{"sample_id":"one"}')
            first.close()
            restarted = ReplicaStream(FakeEndpoint('a', 'inc-a'), FakeTransport(), lambda: self.clock_value, directory)
            restarted.config['partition_key'] = 'sample_id'
            restarted.topology(dict(token='token', instance_id='inc-a', generation=1,
                aggregator='a', members={'a':'inc-a'}, committed=True))
            self.assertFalse(restarted.queue)
            self.assertEqual(len(restarted.faulted_keys), 1)
            self.assertEqual(len(restarted.results), 1)
            restarted.close()

    def test_single_member_journal_prunes_changes_without_losing_checkpoint(self):
        with tempfile.TemporaryDirectory() as directory:
            stream = ReplicaStream(FakeEndpoint('a', 'inc-a'), FakeTransport(), lambda: self.clock_value, directory)
            stream.config['partition_key'] = 'sample_id'
            stream.topology(dict(token='token', instance_id='inc-a', generation=1,
                aggregator='a', members={'a': 'inc-a'}, committed=True))
            stream._accept('frames', b'{"sample_id":"one"}')
            self.assertEqual(stream.journal.changes(0), [])
            _, frames = stream.journal.read()
            self.assertEqual(len(frames), 1)
            stream.close()

    def test_journal_metadata_can_exceed_transport_header_limit(self):
        with tempfile.TemporaryDirectory() as directory:
            stream = ReplicaStream(FakeEndpoint('a', 'inc-a'), FakeTransport(), lambda: self.clock_value, directory)
            stream.config['partition_key'] = 'sample_id'
            stream.topology(dict(token='token', instance_id='inc-a', generation=1,
                aggregator='a', members={'a': 'inc-a'}, committed=True))
            stream.snapshots['large'] = {'value': 'x' * 70000}
            stream._accept('frames', b'{"sample_id":"one"}')
            meta, frames = stream.journal.read()
            self.assertEqual(meta['snapshots']['large']['value'], 'x' * 70000)
            self.assertEqual(len(frames), 1)
            stream.close()

    def test_recovery_rejects_retry_for_broadcast(self):
        with tempfile.TemporaryDirectory() as directory:
            def endpoint():
                result = FakeEndpoint('a', 'inc-a')
                result._state_policy['scheduling']['stream'].update(
                    processing='one_to_one', retry_safe=True, input_mode='broadcast', partition_key='sample_id')
                return result
            first = ReplicaStream(endpoint(), FakeTransport(), lambda: self.clock_value, directory)
            message = dict(token='token', instance_id='inc-a', generation=1,
                           aggregator='a', members={'a': 'inc-a'}, committed=True)
            first.topology(message)
            first._accept('frames', b'{"sample_id":"one"}')
            first.close()
            restarted = ReplicaStream(endpoint(), FakeTransport(), lambda: self.clock_value, directory)
            restarted.topology(message)
            self.assertFalse(restarted.queue)
            self.assertEqual(len(restarted.faulted_keys), 1)
            restarted.close()

    def test_draining_keeps_results_but_stops_new_dispatch(self):
        stream = self.stream
        stream.config['partition_key'] = 'sample_id'
        stream.topology(dict(token='token', instance_id='inc-b', generation=1,
            aggregator='b', members={'a':'inc-a', 'b':'inc-b'}, committed=True))
        stream._accept('frames', b'{"sample_id":"one"}')
        stream.topology(dict(token='token', instance_id='inc-b', generation=2,
            aggregator='b', members={'a':'inc-a', 'b':'inc-b'}, draining=['a'], committed=True))
        self.assertIn('result:a', stream.transport.subscriptions)
        stream._dispatch()
        self.assertEqual(next(iter(stream.inflight.values()))['targets'], {'b':'inc-b'})

    def test_retry_attempt_rejects_late_old_result(self):
        stream = self.stream
        stream.config.update(processing='one_to_one', retry_safe=True, partition_key='sample_id')
        stream.processing = object()
        stream.topology(dict(token='token', instance_id='inc-b', generation=1,
            aggregator='b', members={'b':'inc-b'}, committed=True))
        stream.processing = None
        stream._accept('frames', b'{"sample_id":"one"}')
        stream._dispatch()
        ident = next(iter(stream.inflight))
        # The retry contract is meaningful only on the port processing path.
        stream.processing = object()
        stream._retry(ident)
        stream.processing = None
        stream._dispatch()
        item = stream.inflight[ident]
        self.assertEqual(item['attempt'], 1)
        stream._result(dict(kind='result', token='token', input_id=ident, member='b', instance_id='inc-b',
            generation=1, sequence=item['sequence'], attempt=0, success=True, ports=['actions']), [b'{}'])
        self.assertIn(ident, stream.inflight)
        self.assertEqual(stream.stats['duplicates'], 1)

    def test_json_message_path_resolves_partition_key(self):
        class JsonMessage:
            json = '{"sample_id":"camera/left"}'
        self.assertEqual(self.stream._key(JsonMessage(), 'frames'), 'camera/left')
        self.ports()
        self.assertTrue(self.stream._key(JsonMessage(), 'frames').endswith('s:camera/left'))

    def test_proxy_processes_stream_without_calling_serve(self):
        processor = self.ports('zero_or_one', capacity=2)
        self.stream.primitive.serve = lambda *args: self.fail('stream must not call serve')
        self.topology()
        header = {'kind': 'work', 'token': 'token', 'aggregator': 'a',
                  'aggregator_instance': 'inc-a', 'generation': 1,
                  'input_id': 'inc-a:1', 'sequence': 1, 'key': 'camera', 'port': 'frames'}
        self.stream._work(header, [b'{"sample_id":"frame-1"}'])
        self.assertEqual(self.transport.sent, [])
        self.assertEqual(processor.read('frames', 0), {'sample_id': 'frame-1'})
        self.assertTrue(processor.write('actions', {'action': 7}))
        self.assertTrue(self.stream._processing_results())
        result, payloads = unpack(self.transport.sent[0][1])
        self.assertTrue(result['success'])
        self.assertFalse(result['skipped'])
        self.assertEqual(result['input_id'], 'inc-a:1')
        self.assertEqual(json.loads(payloads[0]), {'action': 7})
        header = dict(header, input_id='inc-a:2', sequence=2)
        self.stream._work(header, [b'{"sample_id":"frame-2"}'])
        processor.read('frames', 0)
        self.assertTrue(processor.skip('filtered'))
        self.stream._processing_results()
        result, payloads = unpack(self.transport.sent[-1][1])
        self.assertTrue(result['success'])
        self.assertTrue(result['skipped'])
        self.assertEqual(payloads, [])

    def test_proxy_rejects_full_queue_and_supports_stateful_handoff(self):
        self.ports(capacity=1)
        self.topology()
        header = {'kind': 'work', 'token': 'token', 'aggregator': 'a',
                  'aggregator_instance': 'inc-a', 'generation': 1,
                  'input_id': 'inc-a:1', 'sequence': 1, 'key': 'camera', 'port': 'frames'}
        self.stream._work(header, [b'{"sample_id":"one"}'])
        self.stream._work(header, [b'{"sample_id":"one"}'])
        self.assertEqual(len(self.stream.processing_pending), 1)
        self.stream._work(dict(header, input_id='inc-a:2', sequence=2), [b'{"sample_id":"two"}'])
        result, _ = unpack(self.transport.sent[-1][1])
        self.assertFalse(result['success'])
        self.assertIn('full', result['error'])
        self.assertEqual(self.stream.processing.read('frames', 0)['sample_id'], 'one')
        self.assertTrue(self.stream.processing.write('actions', {'action': 1}))
        self.stream._processing_results()
        self.stream.scheduling['stateful_handoff'] = True
        self.stream.processing.begin = self.stream._processing_begin
        self.stream.processing.finish = self.stream._processing_finish
        self.stream._work(dict(header, input_id='inc-a:3', sequence=3, state={'n': 2}),
                          [b'{"sample_id":"three"}'])
        self.assertEqual(self.stream.processing.read('frames', 0)['sample_id'], 'three')
        self.assertTrue(self.stream.processing.write('actions', {'action': 3}))
        self.stream._processing_results()
        result, _ = unpack(self.transport.sent[-1][1])
        self.assertTrue(result['success'])
        self.assertEqual(result['state'], {'n': 2})

    def test_worker_publishes_result_to_its_member_topic(self):
        self.ports()
        self.topology()
        self.stream._work({
            'kind': 'work', 'token': 'token', 'aggregator': 'a',
            'aggregator_instance': 'inc-a', 'generation': 1,
            'input_id': 'inc-a:1', 'sequence': 1, 'key': 'camera/left',
            'port': 'frames',
        }, [b'{"sample_id":"frame-1"}'])
        self.assertEqual(self.stream.processing.read('frames', 0)['sample_id'], 'frame-1')
        self.assertTrue(self.stream.processing.write('actions', {'sample_id': 'frame-1', 'replica': 'b'}))
        self.stream._processing_results()
        self.assertEqual(len(self.transport.sent), 1)
        topic, raw, _ = self.transport.sent[0]
        self.assertEqual(topic, self.stream.result_topic('b', 'inc-b'))
        header, payloads = unpack(raw)
        self.assertEqual(header['kind'], 'result')
        self.assertEqual(header['member'], 'b')
        self.assertEqual(json.loads(payloads[0]), {'sample_id': 'frame-1', 'replica': 'b'})
        self.assertNotIn('result:a', self.transport.subscriptions)

    def test_stream_frame_never_becomes_a_serve_request(self):
        self.topology()
        self.stream.primitive.serve = lambda *args: self.fail('Stream frame was passed to serve()')
        self.stream._work({'kind': 'work', 'token': 'token', 'aggregator': 'a',
            'aggregator_instance': 'inc-a', 'generation': 1, 'input_id': 'inc-a:1',
            'sequence': 1, 'key': 'key', 'port': 'frames'}, [b'{"sample_id":"one"}'])
        header, payloads = unpack(self.transport.sent[0][1])
        self.assertFalse(header['success'])
        self.assertEqual(payloads, [])

    def test_stream_without_processing_contract_is_rejected(self):
        self.topology()
        self.stream.primitive.__class__.__r2r_spec__ = {
            'request_schema': {'type': 'object', 'additionalProperties': False, 'properties': {}}}
        try:
            self.stream._work({'kind': 'work', 'token': 'token', 'aggregator': 'a',
                'aggregator_instance': 'inc-a', 'generation': 1, 'input_id': 'inc-a:1',
                'sequence': 1, 'key': 'key', 'port': 'frames'}, [b'{"sample_id":"one"}'])
            header, payloads = unpack(self.transport.sent[0][1])
            self.assertFalse(header['success'])
            self.assertEqual(payloads, [])
        finally:
            del self.stream.primitive.__class__.__r2r_spec__

    def test_failed_service_result_is_not_published_as_output(self):
        self.topology()
        self.stream.primitive.serve = lambda request, context: context.result(success=False, message='bad frame')
        self.stream._work({'kind': 'work', 'token': 'token', 'aggregator': 'a',
            'aggregator_instance': 'inc-a', 'generation': 1, 'input_id': 'inc-a:1',
            'sequence': 1, 'key': 'key', 'port': 'frames'}, [b'{}'])
        header, payloads = unpack(self.transport.sent[0][1])
        self.assertFalse(header['success'])
        self.assertEqual(payloads, [])

    def test_legacy_process_stream_remains_supported(self):
        self.topology()
        self.stream.primitive.process_stream = lambda port, message, context: {'actions': {'legacy': True}}
        self.stream._work({'kind': 'work', 'token': 'token', 'aggregator': 'a',
            'aggregator_instance': 'inc-a', 'generation': 1, 'input_id': 'inc-a:1',
            'sequence': 1, 'key': 'key', 'port': 'frames'}, [b'{}'])
        header, payloads = unpack(self.transport.sent[0][1])
        self.assertTrue(header['success'])
        self.assertEqual(json.loads(payloads[0]), {'legacy': True})

    def test_serve_only_stream_declaration(self):
        from r2r import R2RPrimitiveBase
        from r2r.invocation import declare_service
        class Service(R2RPrimitiveBase):
            def serve(self, request, context):
                return {}
        spec = {'execution': {'side_effects': []}, 'scheduling': {
            'replica_safe': True, 'stream': {'input_mode': 'partitioned',
            'partition_key': 'json.id', 'processing': 'one_to_one'}},
            'inputs': [{'name': 'in', 'type': 'r2r_msgs/msg/Json'}],
            'outputs': [{'name': 'out', 'type': 'r2r_msgs/msg/Json'}]}
        declare_service(spec, Service)
        class AsyncService(Service):
            async def serve(self, request, context):
                return {}
        with self.assertRaisesRegex(ValueError, 'synchronous'):
            declare_service(spec.copy(), AsyncService)

    def test_previous_generation_inflight_work_finishes_once(self):
        self.topology()
        self.stream.topology({
            'token': 'token', 'instance_id': 'inc-b', 'generation': 2,
            'aggregator': 'a', 'members': {'a': 'inc-a', 'b': 'inc-b'},
            'committed': True,
        })
        header = {
            'kind': 'work', 'token': 'token', 'aggregator': 'a',
            'aggregator_instance': 'inc-a', 'generation': 1,
            'input_id': 'inc-a:old', 'sequence': 4, 'key': 'camera/left',
            'port': 'frames',
        }
        self.stream._work(header, [b'{"sample_id":"old-frame"}'])
        self.stream._work(header, [b'{"sample_id":"old-frame"}'])
        self.assertEqual(len(self.transport.sent), 2)
        self.assertEqual(self.transport.sent[0][1], self.transport.sent[1][1])
        self.assertEqual(len(self.stream.handled), 1)

    def test_stateless_pool_uses_idle_replica_when_preferred_member_is_busy(self):
        from r2r.replica_stream import select_instances
        self.stream.members = {'a': 'inc-a', 'b': 'inc-b'}
        self.stream.inflight['previous'] = dict(key='previous', targets={'a': 'inc-a'}, sent=1.0, replies=set())
        key = next(str(i) for i in range(100) if select_instances(str(i), self.stream.members) == ['a'])
        self.stream.queue.append(dict(sequence=1, key=key, port='frames', raw=b'{}', accepted=1.0))
        self.stream._dispatch()
        self.assertEqual(len(self.transport.sent), 1)
        self.assertEqual(self.transport.sent[0][0], self.stream.work_topic('b', 'inc-b'))

    def test_stateless_pool_prefetch_is_balanced_and_bounded(self):
        from collections import Counter
        self.stream.members = {'a': 'inc-a', 'b': 'inc-b'}
        for sequence in range(1, 9):
            self.stream.queue.append(dict(sequence=sequence, key=str(sequence),
                                          port='frames', raw=b'{}', accepted=1.0))
        self.stream._dispatch()
        counts = Counter(target for item in self.stream.inflight.values() for target in item['targets'])
        self.assertEqual(counts, {'a': 2, 'b': 2})
        self.assertEqual(len(self.stream.queue), 4)
        self.stream._dispatch()
        self.assertEqual(len(self.transport.sent), 4)

    def test_prefetch_does_not_overlap_the_same_partition_key(self):
        self.stream.members = {'a': 'inc-a', 'b': 'inc-b'}
        for sequence in (1, 2):
            self.stream.queue.append(dict(sequence=sequence, key='camera',
                                          port='frames', raw=b'{}', accepted=1.0))
        self.stream._dispatch()
        self.assertEqual(len(self.stream.inflight), 1)
        self.assertEqual(len(self.stream.queue), 1)

    def test_stateful_and_affinity_members_keep_one_outstanding_frame(self):
        for stateful, routing in ((True, 'pool'), (False, 'affinity')):
            with self.subTest(stateful=stateful, routing=routing):
                stream = ReplicaStream(FakeEndpoint(), FakeTransport(), lambda: 1.0)
                stream.scheduling.update(stateful_handoff=stateful, routing_mode=routing)
                stream.members = {'a': 'inc-a'}
                for sequence in (1, 2):
                    stream.queue.append(dict(sequence=sequence, key=str(sequence),
                                             port='frames', raw=b'{}', accepted=1.0))
                stream._dispatch()
                self.assertEqual(len(stream.inflight), 1)
                self.assertEqual(len(stream.queue), 1)

    def test_affinity_does_not_move_a_key_to_an_idle_member(self):
        from r2r.replica_stream import select_instances
        self.stream.scheduling['routing_mode'] = 'affinity'
        self.stream.members = {'a': 'inc-a', 'b': 'inc-b'}
        self.stream.inflight['previous'] = dict(key='previous', targets={'a': 'inc-a'}, sent=1.0, replies=set())
        key = next(str(i) for i in range(100) if select_instances(str(i), self.stream.members) == ['a'])
        self.stream.queue.append(dict(sequence=1, key=key, port='frames', raw=b'{}', accepted=1.0))
        self.stream._dispatch()
        self.assertEqual(self.transport.sent, [])
        self.assertEqual(len(self.stream.queue), 1)

    def test_prefetched_work_still_executes_one_frame_per_poll(self):
        self.topology()
        for sequence in (1, 2):
            self.transport.inboxes['replica:work'].append(pack({
                'kind': 'work', 'token': 'token', 'aggregator': 'a',
                'aggregator_instance': 'inc-a', 'generation': 1,
                'input_id': 'inc-a:' + str(sequence), 'sequence': sequence,
                'key': str(sequence), 'port': 'frames',
            }, [json.dumps({'sample_id': str(sequence)}).encode()]))
        self.stream.poll()
        self.assertEqual(len(self.transport.sent), 1)
        self.assertEqual(len(self.transport.inboxes['replica:work']), 1)
        self.stream.poll()
        self.assertEqual(len(self.transport.sent), 2)
        self.assertEqual(self.transport.inboxes['replica:work'], [])

    def test_worker_poll_does_not_consume_aggregator_result_subscription(self):
        self.topology()
        self.transport.inboxes['replica:work'].append(pack({
            'kind': 'work', 'token': 'token', 'aggregator': 'a',
            'aggregator_instance': 'inc-a', 'generation': 1,
            'input_id': 'inc-a:1', 'sequence': 1, 'key': 'camera/left',
            'port': 'frames',
        }, [b'{"sample_id":"frame-1"}']))
        self.stream.poll()
        self.assertEqual(len(self.transport.sent), 1)
        self.assertEqual(self.transport.sent[0][0], self.stream.result_topic('b', 'inc-b'))


class OrderedStreamTests(unittest.TestCase):
    def make_stream(self, pacing=False):
        self.now = 1.0
        transport = FakeTransport()
        endpoint = FakeEndpoint('a', 'inc-a')
        config = endpoint._state_policy['scheduling']['stream']
        config.update(output_mode='ordered', partition_key='sample_id')
        if pacing:
            config['output_pacing'] = 'adaptive'
        stream = ReplicaStream(endpoint, transport, lambda: self.now)
        stream.topology(dict(token='token', instance_id='inc-a', generation=1,
                             aggregator='a', members={'a': 'inc-a', 'b': 'inc-b'}, committed=True))
        for sequence in range(1, 5):
            stream._accept('frames', json.dumps({'sample_id': sequence}).encode())
        stream._dispatch()
        transport.sent.clear()
        return stream, transport

    def complete(self, stream, sequence):
        item = next(item for item in stream.inflight.values() if item['sequence'] == sequence)
        member, incarnation = next(iter(item['targets'].items()))
        header = dict(kind='result', token='token', input_id=item['input_id'],
                      member=member, instance_id=incarnation, generation=item['generation'], sequence=sequence,
                      success=True, ports=['actions'])
        payloads = [json.dumps({'sample_id': sequence}).encode()]
        stream._result(header, payloads)
        return header, payloads

    def published(self, transport):
        return [json.loads(raw)['sample_id'] for topic, raw, _ in transport.sent if topic == 'action_bus']

    def test_live_stage_window_tracks_capacity_without_filling_the_entire_queue(self):
        stream, _ = self.make_stream(pacing=True)
        self.assertEqual(stream.live_stage_window(24), 2)
        stream._timing('a').observe(self.now, 1000, 1000, 1000, 0)
        stream._timing('b').observe(self.now, 500, 500, 500, 0)
        self.assertEqual(stream.live_stage_window(24), 4)
        stream.members['c'] = 'inc-c'
        stream._timing('c').observe(self.now, 125, 125, 125, 0)
        self.assertEqual(stream.live_stage_window(24), 12)
        self.assertEqual(stream.live_stage_window(8), 8)
        stream._timing('c').suspect = True
        self.assertEqual(stream.live_stage_window(24), 4)
        stream.draining.update(['b', 'c'])
        self.assertEqual(stream.live_stage_window(24), 1)

    def test_live_stage_uses_fast_cohort_only_after_measurement(self):
        stream, _ = self.make_stream(pacing=True)
        stream.members['c'] = 'inc-c'
        for _ in range(2):
            for name, duration in [('a', 1000), ('b', 460), ('c', 125)]:
                stream._timing(name).observe(self.now, duration, duration, duration, 0)
        self.assertEqual(stream.live_stage_window(24), 12)
        self.assertFalse(stream.freshness_standby)
        for name, duration in [('a', 1000), ('b', 460), ('c', 125)]:
            stream._timing(name).observe(self.now, duration, duration, duration, 0)
        self.assertEqual(stream.live_stage_window(24), 5)
        self.assertEqual(stream.freshness_standby, {'a'})
        self.assertAlmostEqual(stream._ordered_output_interval(), 1 / (1/460 + 1/125))
        rows = stream.status()['routing_members']
        self.assertEqual([row['member'] for row in rows if row['freshness_standby']], ['a'])
        self.assertFalse(stream._timing('a').suspect)
        # A modest dip stays in the hysteresis band. A sustained loss of
        # throughput, a failure or a draining peer must readmit the owner.
        stream._timing('c').processing_ms = 165
        self.assertEqual(stream.live_stage_window(24), 5)
        self.assertEqual(stream.freshness_standby, {'a'})
        stream._timing('c').processing_ms = 220
        stream.live_stage_window(24)
        self.assertFalse(stream.freshness_standby)
        stream._timing('c').processing_ms = 125
        stream.live_stage_window(24)
        stream._timing('c').suspect = True
        self.assertEqual(stream.live_stage_window(24), 4)
        self.assertFalse(stream.freshness_standby)
        stream._timing('c').suspect = False
        stream.live_stage_window(24)
        stream.draining.add('c')
        self.assertEqual(stream.live_stage_window(24), 4)
        self.assertFalse(stream.freshness_standby)

    def test_live_stage_window_accounts_for_transfer_time_and_fixed_target(self):
        stream, _ = self.make_stream(pacing=True)
        for _ in range(3):
            stream._timing('a').observe(self.now, 1000, 1000, 1000, 0)
            stream._timing('b').observe(self.now, 900, 100, 100, 0)
        # Fast computation alone does not justify switching the owner to standby.
        self.assertEqual(stream.live_stage_window(24), 12)
        self.assertFalse(stream.freshness_standby)
        stream._timing('b').overhead_ms = 20
        stream.compute_target = 'a'
        stream.live_stage_window(24)
        self.assertFalse(stream.freshness_standby)
        stream.compute_target = ''
        self.assertEqual(stream.live_stage_window(24), 2)
        self.assertEqual(stream.freshness_standby, {'a'})
        self.assertEqual(stream._ordered_output_interval(), 0)

    def test_live_router_bounds_cold_probe_deferral_even_without_owner_backlog(self):
        from unittest.mock import Mock
        from r2r.replica_stage_runtime import ReplicaStageRouter

        stream, _ = self.make_stream(pacing=True)
        stream.inflight.clear()
        stream.live_stage = True
        class Primitive(FakePrimitive):
            params = dict(FakePrimitive.params, __replica_stage='infer')
            __r2r_replica_stages__ = {'infer': {
                'inputs': ['image'], 'outputs': ['mask'], 'correlation_key': 'id',
                'input_policy': 'latest', 'cardinality': 'one_to_one',
            }}

            def infer(self, image):
                return {'mask': 1}

        primitive = Primitive()
        stream._route_candidates = Mock(return_value=(['b'], True))
        stream.submit_stage = Mock()
        mapped = ReplicaStageRouter(primitive, stream).map('infer', {'image': Mock()})
        mapped.cold_probe_lead = 2
        try:
            for frame in ('local-1', 'local-2'):
                source = {'image': {'id': frame}}
                assert mapped.submit(frame, source) is None
                mapped.method(**source)  # next input arrives after the local call
            source = {'image': {'id': 'remote'}}
            assert mapped.submit('remote', source) is stream.submit_stage.return_value
            stream.submit_stage.assert_called_once_with('infer', 'remote', source, target='b')
            stream.members['b'] = 'new-incarnation'
            assert mapped.submit('local-3', {'image': {'id': 'local-3'}}) is None
        finally:
            mapped.close()
            stream.close()

    def test_live_probe_does_not_queue_a_second_unmeasured_job(self):
        stream, _ = self.make_stream(pacing=True)
        self.addCleanup(stream.close)
        stream.live_stage = True
        stream._timing('a').observe(self.now, 120, 120, 120, 0)
        stream._timing('b').last_sent = self.now
        self.now += .150  # Old window has reopened; first probe still pending.
        outstanding = {'a': [self.now], 'b': [self.now - .150]}
        self.assertGreater(stream.live_stage_window(3), 0)
        self.assertEqual(stream._route_candidates({'a', 'b'}, 'x', outstanding), (['a'], False))
        # A single eligible worker must still make progress.
        self.assertEqual(stream._route_candidates({'b'}, 'x', outstanding), (['b'], False))
        stream.live_stage = False
        self.assertEqual(stream._route_candidates({'a', 'b'}, 'x', outstanding), (['b'], False))

    def test_live_idle_worker_slack_requires_a_deep_queue_and_similar_finish(self):
        stream, _ = self.make_stream(pacing=True)
        self.addCleanup(stream.close)
        stream.live_stage = True
        for member, cost in [('a', 120), ('b', 390)]:
            timing = stream._timing(member)
            timing.observe(self.now, cost, cost, cost, 0)
            timing.last_sent = self.now

        def target(n):
            return stream._route_candidates({'a', 'b'}, 'x', {'a': [self.now] * n})

        self.assertEqual(target(2), (['b'], False))
        self.assertEqual(target(1), (['a'], False))
        stream.live_stage = False
        self.assertEqual(target(2), (['a'], False))
        stream.live_stage = True
        stream._timing('b').processing_ms = 425
        self.assertEqual(target(2), (['a'], False))
        stream._timing('b').processing_ms = 390
        stream._timing('b').suspect = True
        self.assertEqual(target(2), (['a'], False))

    def test_live_handover_bounds_probe_wait_and_releases_transient_buffer(self):
        stream, _ = self.make_stream(pacing=True)
        stream.live_stage = True
        for member, cost in [('a', 1000), ('b', 460)]:
            for _ in range(3):
                stream._timing(member).observe(self.now, cost, cost, cost, 0)
        stream.members['c'] = 'inc-c'
        self.assertEqual(stream.live_stage_window(24), 4)
        stream._timing('c').last_sent = self.now
        self.assertEqual(stream.live_stage_window(24), 0)
        self.now += .32
        self.assertEqual(stream.live_stage_window(24), 4)
        for _ in range(3):
            stream._timing('c').observe(self.now, 125, 125, 125, 0)
        self.assertEqual(stream.live_stage_window(24), 8)
        self.assertEqual(stream.freshness_standby, {'a'})
        self.now += 2
        self.assertEqual(stream.live_stage_window(24), 6)
        self.now += 2
        self.assertEqual(stream.live_stage_window(24), 5)
        self.assertLess(stream.live_settle_until, self.now)
        stream.topology(dict(token='token', instance_id='inc-a', generation=2, aggregator='a',
                             members={'a': 'inc-a', 'b': 'inc-b'}, committed=True))
        self.assertFalse(stream.freshness_standby)
        self.assertEqual(stream.live_settle_until, 0)

    def test_adaptive_ordered_pacing_spreads_completed_bursts(self):
        stream, transport = self.make_stream(pacing=True)
        for member in stream.members:
            stream._timing(member).observe(self.now, 200, 200, 200, 0)
        for sequence in range(1, 5):
            self.complete(stream, sequence)
        stream.poll()
        self.assertEqual(self.published(transport), [1])
        self.now += .099
        stream.poll()
        self.assertEqual(self.published(transport), [1])
        self.now += .002
        stream.poll()
        self.assertEqual(self.published(transport), [1, 2])
        self.now += .108
        stream.poll()
        self.assertEqual(self.published(transport), [1, 2, 3])
        self.now += .108
        stream.poll()
        self.assertEqual(self.published(transport), [1, 2, 3, 4])
        self.assertAlmostEqual(stream._ordered_output_interval(), 100.0)

    def test_adaptive_pacing_releases_backlog_when_a_replica_is_suspect(self):
        stream, transport = self.make_stream(pacing=True)
        for member in stream.members:
            stream._timing(member).observe(self.now, 200, 200, 200, 0)
        for sequence in range(1, 5):
            self.complete(stream, sequence)
        transport.inboxes['business:frames'].append(b'{"sample_id":5}')
        stream.poll()
        self.assertEqual(stream.sequence, 4)
        self.assertEqual(self.published(transport), [1])
        stream._timing('b').suspect = True
        stream.poll()
        self.assertEqual(self.published(transport), [1, 2, 3, 4])
        self.assertEqual(stream.sequence, 5)
        stream._timing('b').suspect = False
        stream.draining.add('b')
        self.assertEqual(stream.delivery_delay(1), 0)

    def test_adaptive_prediction_limits_prefetched_serial_work_to_last_completion(self):
        stream, _ = self.make_stream(pacing=True)
        timing = stream._timing('a')
        timing.observe(self.now, 220, 200, 200, 0)
        # Two old sends are still queued behind the just-finished 200 ms job.
        self.assertAlmostEqual(stream._predict('a', self.now, [0, .1], 0), 600)
        self.assertAlmostEqual(stream._predict('a', self.now, [], 0), 220)
        self.assertAlmostEqual(stream._predict('a', self.now + .2, [0, .1], 0), 400)

    def test_route_drains_inflight_before_acknowledging_new_generation(self):
        stream, transport = self.make_stream()
        change = dict(token='token', instance_id='inc-a', generation=2, aggregator='a',
                      members=stream.members, compute_target='b', committed=True)
        stream.topology(change)
        stream.poll()
        self.assertLess(stream.drained_generation, 2)
        for sequence in range(1, 5):
            self.complete(stream, sequence)
        stream.poll()
        self.assertEqual(stream.drained_generation, 2)
        self.assertEqual(self.published(transport), [1, 2, 3, 4])
        stream._accept('frames', b'{"sample_id":5}')
        stream.poll()
        self.assertEqual(next(iter(stream.inflight.values()))['targets'], {'b': 'inc-b'})
        self.assertEqual(transport.subscriptions['business:frames'], 'frame_bus')
        stream.topology(dict(change, generation=3, compute_target=''))
        self.complete(stream, 5)
        stream.poll()
        self.assertEqual(stream.drained_generation, 3)

    def test_stale_read_or_result_cannot_complete_new_attempt(self):
        endpoint = FakeEndpoint('a', 'inc-a')
        endpoint._state_policy['scheduling']['stream'].update(processing='one_to_one', partition_key='sample_id')
        transport = FakeTransport()
        stream = ReplicaStream(endpoint, transport, lambda: 1.)
        stream.processing.on_demand = True
        topology = dict(token='token', instance_id='inc-a', generation=1, aggregator='a',
                        members={'a': 'inc-a', 'b': 'inc-b'}, committed=True)
        stream.topology(topology)
        credit = dict(token='token', instance_id='inc-b', generation=1, ticket=1)
        stream._credit('b', credit)
        stream._accept('frames', b'{"sample_id":1}')
        stream._dispatch()
        ident, item = next(iter(stream.inflight.items()))
        reply = dict(kind='unclaimed', member='b', token='token', instance_id='inc-b',
                     generation=1, input_id=ident, sequence=1, ticket=1)
        stream._result(reply, [])
        self.assertFalse(stream.inflight)
        stream.topology(dict(topology, generation=2))
        stream._credit('b', credit)
        stream._dispatch()
        self.assertFalse(stream.inflight)
        stream._credit('b', dict(credit, generation=2, ticket=2))
        stream._dispatch()
        stream._result(dict(reply, generation=2), [])
        stream._result(reply, [])
        self.assertIn(ident, stream.inflight)
        stream._result(dict(reply, generation=2, ticket=2, kind='result', success=True,
                            ports=['actions']), [b'{"sample_id":1}'])
        self.assertFalse(stream.inflight)
        self.assertEqual(self.published(transport), [1])

    def test_merge_runs_on_owner_before_publication(self):
        import threading
        for succeed in (False, True):
            endpoint = FakeEndpoint('a', 'inc-a')
            endpoint._state_policy['scheduling'].update(stateful_handoff=True, state_model='mergeable')
            endpoint._state_policy['scheduling']['stream'].update(processing='one_to_one', partition_key='sample_id')
            transport = FakeTransport()
            stream = ReplicaStream(endpoint, transport, lambda: 1.)
            callers = []
            def merge(delta, context):
                callers.append(threading.current_thread())
                if not succeed:
                    raise ValueError('merge failed')
            endpoint.primitive.merge_state = merge
            stream.topology(dict(token='token', instance_id='inc-a', generation=1, aggregator='a',
                                 members={'a':'inc-a'}, committed=True))
            stream._accept('frames', b'{"sample_id":1}')
            stream._dispatch()
            ident = next(iter(stream.inflight))
            stream._result(dict(kind='result', member='a', token='token', instance_id='inc-a',
                                input_id=ident, sequence=1, generation=1, success=True,
                                delta={'n':1}, ports=['actions']), [b'{"sample_id":1}'])
            self.assertFalse(callers)
            self.assertFalse(self.published(transport))
            owner = threading.Thread(target=stream.apply_merges)
            owner.start()
            owner.join()
            self.assertEqual(callers, [owner])
            stream.poll()
            self.assertEqual(self.published(transport), [1] if succeed else [])
            self.assertEqual(bool(stream.faulted_keys), not succeed)

    def test_all_completion_permutations_publish_only_contiguous_input_prefix(self):
        # Every possible completion order of four frames must yield the same output.
        for order in itertools.permutations(range(1, 5)):
            with self.subTest(order=order):
                stream, transport = self.make_stream()
                completed, prefix = set(), 0
                for sequence in order:
                    self.complete(stream, sequence)
                    completed.add(sequence)
                    while prefix + 1 in completed:
                        prefix += 1
                    stream.poll()
                    self.assertEqual(self.published(transport), list(range(1, prefix + 1)))
                self.assertEqual(stream.stats['completed'], 4)
                self.assertEqual(stream.stats['dropped'], 0)

    def test_waiting_for_head_does_not_stop_dispatch_to_available_members(self):
        stream, transport = self.make_stream()
        stream.config['queue_capacity'] = 8
        for sequence in range(5, 9):
            stream._accept('frames', json.dumps({'sample_id': sequence}).encode())
        self.complete(stream, 2)
        stream.poll()
        self.assertEqual(self.published(transport), [])
        self.assertEqual(len(stream.inflight), 4)
        self.assertEqual(len(stream.results), 1)
        self.assertTrue(any(item['sequence'] == 5 for item in stream.inflight.values()))

    def test_order_survives_committed_topology_change_and_duplicate_result(self):
        stream, transport = self.make_stream()
        stream.scheduling['max_replicas'] = 3
        stream.topology(dict(token='token', instance_id='inc-a', generation=2,
                             aggregator='a', members={'a': 'inc-a', 'b': 'inc-b', 'c': 'inc-c'},
                             committed=True))
        header, payloads = self.complete(stream, 4)
        stream._result(header, payloads)
        stream.poll()
        self.assertEqual(self.published(transport), [])
        for sequence in (2, 3, 1):
            self.complete(stream, sequence)
            stream.poll()
        self.assertEqual(self.published(transport), [1, 2, 3, 4])
        self.assertEqual(stream.stats['duplicates'], 1)

    def test_expired_head_is_skipped_and_late_result_is_not_published(self):
        stream, transport = self.make_stream()
        head = next(item for item in stream.inflight.values() if item['sequence'] == 1)
        member, incarnation = next(iter(head['targets'].items()))
        late_header = dict(kind='result', token='token', input_id=head['input_id'], member=member,
                           instance_id=incarnation, generation=1, sequence=head['sequence'], success=True, ports=['actions'])
        for sequence in (4, 2, 3):
            self.complete(stream, sequence)
        stream.poll()
        self.assertEqual(self.published(transport), [])
        self.now += 1.1
        stream.poll()
        self.assertEqual(self.published(transport), [2, 3, 4])
        stream._result(late_header, [b'{"sample_id":1}'])
        stream.poll()
        self.assertEqual(self.published(transport), [2, 3, 4])
        self.assertEqual(stream.stats['dropped'], 1)

    def test_order_buffer_shares_capacity_with_unfinished_work(self):
        stream, transport = self.make_stream()
        self.complete(stream, 4)
        stream.poll()
        stream._accept('frames', b'{"sample_id":5}')
        self.assertEqual(stream.stats['received'], 5)
        self.assertEqual(stream.stats['dropped'], 1)
        self.assertEqual(len(stream.inflight) + len(stream.results) + len(stream.queue), 4)
        for sequence in (3, 2, 1):
            self.complete(stream, sequence)
        stream.poll()
        self.assertEqual(self.published(transport), [1, 2, 3, 4])


class CycleWindowTests(unittest.TestCase):
    def setUp(self):
        self.now = 10.0
        self.window = CycleWindow(dict(id='loop', period_ms=100,
                                       correlation_key='json.sample_id'), capacity=2,
                                  clock=lambda: self.now)

    def message(self, key):
        return {'json': json.dumps({'sample_id': key})}

    def test_boundaries_measure_latency_and_ignore_duplicate_outputs(self):
        self.window.observe('input', self.message('a'), 10.0)
        self.window.observe('output', self.message('a'), 10.05)
        self.window.observe('output', self.message('a'), 10.06)
        self.window.observe('input', self.message('b'), 10.1)
        self.window.observe('output', self.message('b'), 10.25)
        status = self.window.status()
        self.assertEqual(status['samples'], 2)
        self.assertAlmostEqual(status['latency_ms'], 100)
        self.assertEqual(status['miss_rate'], .5)
        self.assertAlmostEqual(status['output_interval_ms'], 200)
        self.assertEqual(status['pending'], 0)

    def test_missing_output_expires_once_and_late_output_is_ignored(self):
        self.window.observe('input', self.message('a'))
        self.now += 1.1
        status = self.window.status()
        self.assertEqual(status['expired'], 1)
        self.assertEqual(status['miss_rate'], 1)
        self.window.observe('output', self.message('a'))
        self.assertEqual(self.window.status()['pending'], 0)
        self.assertEqual(self.window.status()['samples'], 1)

    def test_capacity_eviction_counts_unfinished_input_as_miss(self):
        for key in ('a', 'b', 'c'):
            self.window.observe('input', self.message(key))
        status = self.window.status()
        self.assertEqual(status['pending'], 2)
        self.assertEqual(status['evicted'], 1)
        self.assertEqual(status['miss_rate'], 1)
        self.window.observe('output', self.message('a'))
        self.assertEqual(self.window.status()['pending'], 2)

    def test_reversed_arrivals_and_invalid_keys_are_reported(self):
        self.window.observe('output', self.message('a'), 10.0)
        self.window.observe('input', self.message('a'), 10.01)
        for key in (True, '', 'x' * 257):
            self.window.observe('input', self.message(key))
        self.assertEqual(self.window.status()['invalid'], 4)
        self.assertEqual(self.window.status()['samples'], 0)

    def test_late_outputs_still_measure_cadence_without_fabricating_latency(self):
        self.window.observe('input', self.message('a'))
        self.window.observe('input', self.message('b'))
        self.now += 2
        self.window.observe('output', self.message('a'))
        self.now += .1
        self.window.observe('output', self.message('b'))
        status = self.window.status()
        self.assertAlmostEqual(status['output_interval_ms'], 100)
        self.assertIsNone(status['latency_ms'])
        self.assertEqual(status['expired'], 2)
        self.assertEqual(status['miss_rate'], 1)

    def test_local_stream_target_records_latency(self):
        self.window.record_latency(125)
        self.assertEqual(self.window.status()['samples'], 1)
        self.assertEqual(self.window.status()['latency_ms'], 125)
        self.assertEqual(self.window.status()['miss_rate'], 1)

    def test_key_parsing_accepts_zero_and_rejects_bool(self):
        self.assertEqual(field_value({'id': 0}, 'id'), '0')
        with self.assertRaises(ValueError):
            field_value({'id': False}, 'id')



class AdaptiveRoutingTests(unittest.TestCase):
    def setUp(self):
        self.now = 10.0
        endpoint = FakeEndpoint('a', 'inc-a')
        endpoint._state_policy['scheduling']['stream'].update(partition_key='sample_id', queue_capacity=1024)
        self.transport = FakeTransport()
        self.stream = ReplicaStream(endpoint, self.transport, lambda: self.now)
        self.topology = dict(token='token', instance_id='inc-a', generation=1, aggregator='a',
                             members={'a': 'inc-a', 'b': 'inc-b'}, committed=True)
        self.stream.topology(self.topology)

    def train(self, member, processing_ms, overhead_ms=0):
        timing = self.stream._timing(member)
        timing.observe(self.now, processing_ms + overhead_ms, processing_ms, processing_ms, 0)
        timing.last_sent = self.now
        return timing

    def enqueue(self, number):
        self.stream._accept('frames', json.dumps(dict(sample_id=number)).encode())
        self.stream._dispatch()
        return next(item for item in self.stream.inflight.values() if item['sequence'] == number)

    def reply(self, item, member, **changes):
        header = dict(kind='result', token='token', input_id=item['input_id'], member=member,
            instance_id=item['targets'][member], sequence=item['sequence'], generation=item['generation'],
            attempt=item.get('attempt', 0), success=True, ports=['actions'], execution_ms=20, processing_ms=20)
        header.update(changes)
        self.stream._result(header, [json.dumps(dict(sample_id=item['sequence'])).encode()]
                            if header.get('ports') else [])

    def test_idle_and_queued_fast_replica_beat_an_idle_slow_replica(self):
        from r2r.replica_stream import select_instances
        self.train('a', 20)
        self.train('b', 200)
        # Both keys would hash to the slow member in the previous implementation.
        keys = [i for i in range(100) if select_instances(str(i), self.stream.members) == ['b']]
        for i in keys[:2]:
            self.stream.queue.append(dict(sequence=i+1, key=str(i), port='frames', raw=b'{}', accepted=self.now))
        self.stream._dispatch()
        self.assertEqual([list(item['targets']) for item in self.stream.inflight.values()], [['a'], ['a']])
        self.assertTrue(all(len(item['targets']) == 1 for item in self.stream.inflight.values()))

    def test_network_round_trip_can_outweigh_faster_compute(self):
        self.train('a', 20, 200)
        self.train('b', 70)
        item = self.enqueue(1)
        self.assertEqual(list(item['targets']), ['b'])
        rows = {row['member']: row for row in self.stream.status()['routing_members']}
        self.assertEqual(rows['a']['e2e_ms'], 220)
        self.assertEqual(rows['a']['overhead_ms'], 200)
        self.assertEqual(rows['b']['processing_ms'], 70)

    def test_per_incarnation_timing_excludes_prefetch_residence(self):
        item = self.enqueue(1)
        member = next(iter(item['targets']))
        self.now += .12
        self.reply(item, member, execution_ms=100, processing_ms=40)
        timing = self.stream.timings[member]
        self.assertAlmostEqual(timing.e2e_ms, 120)
        self.assertAlmostEqual(timing.overhead_ms, 20)
        self.assertEqual(timing.processing_ms, 40)
        self.assertEqual(timing.samples, 1)
        # A duplicate, malformed frame or previous attempt cannot add a sample.
        self.reply(item, member)
        self.assertEqual(timing.samples, 1)

    def test_invalid_failed_and_retried_results_do_not_train(self):
        for change in (dict(instance_id='stale'), dict(generation=0), dict(attempt=2), dict(ports=['unknown'])):
            with self.subTest(change=change):
                item = self.enqueue(self.stream.sequence + 1)
                member = next(iter(item['targets']))
                self.now += .02
                before = self.stream._timing(member).samples
                self.reply(item, member, **change)
                self.assertEqual(self.stream._timing(member).samples, before)
                self.reply(item, member, success=False, ports=[])
                self.assertEqual(self.stream._timing(member).samples, before)
        item = self.enqueue(self.stream.sequence + 1)
        item['attempt'] = 1
        member = next(iter(item['targets']))
        before = self.stream._timing(member).samples
        self.now += .02
        self.reply(item, member)
        self.assertEqual(self.stream._timing(member).samples, before)
        self.assertGreater(sum(t.failures for t in self.stream.timings.values()), 0)

    def test_timeout_is_a_lower_bound_and_recovery_relearns(self):
        self.train('a', 20)
        self.train('b', 200)
        item = self.enqueue(1)
        self.now += 1
        self.stream._retry(item['input_id'])
        timing = self.stream.timings['a']
        self.assertEqual(timing.samples, 1)
        self.assertEqual(timing.timeouts, 1)
        self.assertGreaterEqual(timing.predict(self.now, [], 1), 1000)
        self.now += 5
        self.stream._timing('b').last_sent = self.now
        item = self.enqueue(2)
        member = next(iter(item['targets']))
        self.assertEqual(member, 'a')  # Idle recovery probe after the quiet interval.
        self.now += .03
        self.reply(item, member, execution_ms=30, processing_ms=30)
        self.assertEqual(timing.timeout_floor_ms, 0)
        self.assertEqual(timing.samples, 2)

    def test_idle_probe_discovers_speedup_without_synthetic_traffic(self):
        self.train('a', 40)
        slow = self.train('b', 200)
        item = self.enqueue(1)
        self.assertEqual(list(item['targets']), ['a'])
        self.now += .04
        self.reply(item, 'a', execution_ms=40, processing_ms=40)
        self.now += 5
        item = self.enqueue(2)
        self.assertEqual(list(item['targets']), ['b'])
        self.assertEqual(slow.probes, 1)
        self.assertTrue(all('/worker/' in topic or topic == 'action_bus' for topic, _, _ in self.transport.sent))

    def test_read_credits_and_draining_remain_hard_constraints(self):
        self.stream.config['processing'] = 'one_to_one'
        from r2r.stream_processing import StreamProcessing
        self.stream.processing = StreamProcessing('frames', 'actions')
        self.stream.processing.on_demand = True
        self.train('a', 20)
        self.train('b', 200)
        self.stream._credit('b', dict(token='token', instance_id='inc-b', generation=1, ticket=1))
        item = self.enqueue(1)
        self.assertEqual(list(item['targets']), ['b'])
        self.stream._credit('a', dict(token='token', instance_id='inc-a', generation=1, ticket=1))
        self.stream.draining.add('a')
        self.stream._accept('frames', b'{"sample_id":2}')
        self.stream._dispatch()
        self.assertEqual(len(self.stream.inflight), 1)
        self.stream.draining.clear()
        self.stream._dispatch()
        self.assertEqual(len(self.stream.inflight), 2)
        self.assertEqual(list(next(i for i in self.stream.inflight.values() if i['sequence']==2)['targets']), ['a'])
        self.stream._accept('frames', b'{"sample_id":3}')
        self.stream._dispatch()
        self.assertEqual(len(self.stream.inflight), 2)

    def test_manual_affinity_stateful_and_broadcast_routing_keep_their_contract(self):
        for policy in ('fixed', 'affinity', 'stateful', 'broadcast'):
            with self.subTest(policy=policy):
                self.setUp()
                self.train('a', 20)
                self.train('b', 200)
                if policy=='fixed': self.stream.compute_target='b'
                elif policy=='affinity': self.stream.scheduling['routing_mode']='affinity'
                elif policy=='stateful': self.stream.scheduling['stateful_handoff']=True
                else: self.stream.config['input_mode']='broadcast'
                item=self.enqueue(1)
                self.assertEqual(self.stream.status()['routing_policy'], policy)
                if policy=='fixed': self.assertEqual(list(item['targets']), ['b'])
                if policy=='broadcast': self.assertEqual(set(item['targets']), {'a','b'})
                if policy in ('affinity','stateful'):
                    from r2r.replica_stream import select_instances
                    self.assertEqual(list(item['targets']),select_instances(item['key'],self.stream.members))

    def test_membership_replacement_and_owner_change_discard_old_models(self):
        self.train('a', 20)
        self.train('b', 200)
        self.stream.topology(dict(self.topology, generation=2, members={'a':'inc-a','b':'replacement'}))
        rows={row['member']:row for row in self.stream.status()['routing_members']}
        self.assertEqual(rows['a']['samples'], 1)
        self.assertEqual(rows['b']['samples'], 0)
        self.stream.topology(dict(self.topology, generation=3, aggregator='b',members={'a':'inc-a','b':'replacement'}))
        self.assertEqual(self.stream.timings,{})
        self.assertEqual(self.stream.status()['routing_members'],[])

    def simulate(self, durations, network=None, count=240, interval=.2):
        import heapq
        from collections import Counter
        network = network or (dict(a=0,b=0),dict(a=0,b=0))
        events=[];serial=0;worker_free=dict(a=self.now,b=self.now);counts=[Counter(),Counter()];latencies=[[],[]]
        base=self.now
        for sample in range(count):
            serial+=1;heapq.heappush(events,(base+sample*interval,serial,'input',sample))
        done=0
        while events:
            now,_,kind,data=heapq.heappop(events);self.now=now
            if kind=='input':
                self.stream._accept('frames',json.dumps(dict(sample_id=data)).encode())
            else:
                item,member,phase,compute_ms,residence_ms=data
                self.reply(item,member,execution_ms=residence_ms,processing_ms=compute_ms)
                counts[phase][member]+=1
                latencies[phase].append((now-item['accepted'])*1000)
                done+=1
            self.stream._dispatch()
            for topic,raw,_ in self.transport.sent:
                if '/worker/' not in topic:continue
                header,_=unpack(raw)
                item=self.stream.inflight[header['input_id']]
                member=next(iter(item['targets']));sample=item['sequence']-1
                phase=int(sample>=count//2);compute_ms=durations[phase][member]
                transit=network[phase][member]/2000
                arrival=now+transit;finish=max(arrival,worker_free[member])+compute_ms/1000
                worker_free[member]=finish;serial+=1
                heapq.heappush(events,(finish+transit,serial,'result',
                    (item,member,phase,compute_ms,(finish-arrival)*1000)))
            self.transport.sent.clear()
        self.assertEqual(done,count)
        self.assertFalse(self.stream.queue)
        return counts,[sum(values)/len(values) for values in latencies]

    def test_speed_reversal_changes_the_preferred_replica(self):
        counts,latencies=self.simulate((dict(a=20,b=80),dict(a=160,b=20)))
        self.assertGreater(counts[0]['a'],100)
        self.assertGreater(counts[1]['b'],100)
        self.assertLess(latencies[0],35)
        self.assertLess(latencies[1],45)
        print('adaptive speed reversal:',[dict(c) for c in counts],latencies)

    def test_slow_link_moves_traffic_to_a_slower_local_compute(self):
        counts,latencies=self.simulate((dict(a=20,b=70),dict(a=20,b=70)),
            (dict(a=0,b=0),dict(a=200,b=0)))
        self.assertGreater(counts[0]['a'],100)
        self.assertGreater(counts[1]['b'],90)
        self.assertLess(latencies[1],100)
        print('adaptive network reversal:',[dict(c) for c in counts],latencies)

    def test_continuous_backlog_preserves_near_sum_throughput_on_speed_reversal(self):
        counts,latencies=self.simulate((dict(a=40,b=80),dict(a=160,b=40)),count=1000,interval=0)
        self.assertEqual(sum(sum(c.values()) for c in counts),1000)
        self.assertLess(self.now-10,31)
        self.assertGreater(counts[0]['a'],300)
        self.assertGreater(counts[1]['b'],350)
        print('adaptive saturated throughput:',[dict(c) for c in counts],self.now-10)


class ReplicaTimingTests(unittest.TestCase):
    def test_serial_prefetch_prediction_uses_elapsed_time_and_link_cost(self):
        from r2r.replica_stream import ReplicaTiming
        timing=ReplicaTiming('instance')
        timing.observe(10,120,100,40,1)
        self.assertAlmostEqual(timing.predict(10,[],1),60)
        self.assertAlmostEqual(timing.predict(10,[10],1),100)
        self.assertAlmostEqual(timing.predict(10.06,[10,10],1),80)
        self.assertAlmostEqual(timing.predict(10.2,[10],1),60)

    def test_nonfinite_nonpositive_and_bool_values_cannot_corrupt_the_model(self):
        from r2r.replica_stream import ReplicaTiming
        timing=ReplicaTiming('instance')
        for value in (float('nan'),float('inf'),-1,0,True,None):
            timing.observe(10,value,20,20,0)
        self.assertEqual(timing.samples,0)
        timing.observe(10,60,40,float('nan'),1)
        self.assertEqual(timing.processing_ms,20)
        self.assertEqual(timing.overhead_ms,20)
        self.assertEqual(timing.samples,1)





from r2r.core import replica_stage
from r2r.core import _collect_replica_stages


class StagePrimitive(FakePrimitive):
    params = dict(FakePrimitive.params, __replica_stage='infer')

    @replica_stage(inputs=('image', 'depth'), outputs=('mask', 'confidence'),
                   correlation_key='frame_id')
    def infer(self, image, depth):
        return {'mask': {'frame_id': image['frame_id'], 'pixels': image['pixels']},
                'confidence': depth['confidence']}


StagePrimitive.__r2r_replica_stages__ = _collect_replica_stages(StagePrimitive)


class LiveStageRoutingTests(unittest.TestCase):
    def test_standby_owner_keeps_routing_and_returns_on_remote_loss(self):
        from r2r.replica_stage_runtime import ReplicaStageRouter

        class Camera:
            def pending(self): return 0
            def read(self, timeout): return None

        class LivePrimitive(FakePrimitive):
            params = dict(FakePrimitive.params, __replica_stage='infer')

            @replica_stage(inputs=('image',), outputs=('mask',), input_policy='latest')
            def infer(self, image):
                return {'mask': image['frame_id']}

        LivePrimitive.__r2r_replica_stages__ = _collect_replica_stages(LivePrimitive)
        endpoint = FakeEndpoint('a', 'inc-a')
        endpoint.primitive = LivePrimitive()
        endpoint._state_policy['scheduling']['stream'].update(output_mode='ordered', output_pacing='adaptive')
        stream = ReplicaStream(endpoint, FakeTransport(), lambda: 1.0)
        self.addCleanup(stream.close)
        stream.topology(dict(token='token', instance_id='inc-a', generation=1,
                             aggregator='a', members={'a': 'inc-a', 'b': 'inc-b'}, committed=True))
        mapped = ReplicaStageRouter(endpoint.primitive, stream).map('infer', {'image': Camera()})
        self.addCleanup(mapped.close)
        for _ in range(3):
            for member, cost in [('a', 1000), ('b', 90)]:
                stream._timing(member).observe(1, cost, cost, cost, 0)
        self.assertTrue(stream.live_stage)
        stream.live_stage_window(24)
        self.assertEqual(stream.freshness_standby, {'a'})
        future = mapped.submit('10', {'image': {'frame_id': '10'}})
        self.assertIsNotNone(future)
        self.assertEqual(stream.stage_queue[0]['target'], 'b')
        self.assertEqual(stream.aggregator, 'a')
        future.cancel()
        stream._timing('b').suspect = True
        stream._timing('b').retry_after = 10
        stream.live_stage_window(24)
        self.assertFalse(stream.freshness_standby)
        self.assertIsNone(mapped.submit('11', {'image': {'frame_id': '11'}}))
        self.assertEqual(stream._timing('a').assigned, 1)


class ReplicaStageTransportTests(unittest.TestCase):
    def stream_for(self, service_id):
        endpoint = FakeEndpoint(service_id=service_id, epoch='inc-' + service_id)
        endpoint.primitive = StagePrimitive()
        transport = FakeTransport()
        stream = ReplicaStream(endpoint, transport, lambda: 1.0)
        stream.generation = stream.committed_generation = 1
        stream.members = {'a': 'inc-a', 'b': 'inc-b'}
        stream.aggregator = 'a'
        return stream, transport

    def test_stage_worker_executes_named_multi_input_and_output_contract(self):
        stream, transport = self.stream_for('b')
        header = dict(kind='stage_work', token='token', stage='infer', input_id='a:stage:1',
            frame_id='frame-1', aggregator='a', aggregator_instance='inc-a', generation=1,
            sequence=1, attempt=0, inputs=['image', 'depth'])
        stream._work(header, [b'{"frame_id":"frame-1","pixels":"p"}',
                              b'{"frame_id":"frame-1","confidence":0.8}'])
        assert stream.stage_jobs.qsize() == 1
        assert stream.run_stage_jobs() == 1
        result_header, payloads = unpack(transport.sent[-1][1])
        assert result_header['kind'] == 'stage_result'
        assert result_header['output_names'] == ['mask', 'confidence']
        assert json.loads(payloads[0])['pixels'] == 'p'
        assert json.loads(payloads[1]) == 0.8

    def test_stage_dispatch_preserves_joined_sources_and_correlates_reply(self):
        stream, transport = self.stream_for('a')
        source = {'image': {'frame_id': 'f-2', 'pixels': 'raw'},
                  'depth': {'frame_id': 'f-2', 'confidence': 0.9}}
        future = stream.submit_stage('infer', 'f-2', source)
        stream._dispatch_stages()
        topic, raw, _ = transport.sent[-1]
        header, payloads = unpack(raw)
        assert header['kind'] == 'stage_work'
        assert topic == stream.work_topic('b', 'inc-b')
        assert json.loads(payloads[0])['pixels'] == 'raw'
        stream._stage_result(dict(kind='stage_result', token='token', input_id=header['input_id'],
            frame_id='f-2', member='b', instance_id='inc-b', generation=1, sequence=1,
            attempt=0, success=True, cardinality='one_to_one', result_count=1,
            output_names=['mask', 'confidence']),
            [b'{"frame_id":"f-2","pixels":"mask"}', b'0.9'])
        complete = future.result()
        assert complete.sources == source
        assert complete.frame_id == 'f-2'
        assert complete.results['confidence'] == 0.9

    def test_timed_out_stage_attempt_is_reissued_with_new_attempt_identity(self):
        stream, transport = self.stream_for('a')
        future = stream.submit_stage('infer', 'f-3', {
            'image': {'frame_id': 'f-3'}, 'depth': {'frame_id': 'f-3'}})
        stream._dispatch_stages()
        first, _ = unpack(transport.sent[-1][1])
        item = stream.stage_inflight.pop(first['input_id'])
        item['attempt'] += 1
        stream.stage_queue.append(item)
        stream._dispatch_stages()
        second, _ = unpack(transport.sent[-1][1])
        assert second['input_id'] == first['input_id']
        assert second['attempt'] == first['attempt'] + 1
        assert not future.done()


    def test_stage_dispatch_honours_reserved_target_and_reassigns_removed_members(self):
        for removed in (False, True):
            stream, transport = self.stream_for('a')
            stream.members['c'] = 'inc-c'
            source = {'image': {'frame_id': 'reserved'}, 'depth': {'frame_id': 'reserved'}}
            stream._timing('b').observe(1, 1, 1, 1, 0)
            stream._timing('c').observe(1, 100, 100, 100, 0)
            future = stream.submit_stage('infer', 'reserved', source, target='c')
            if removed:
                del stream.members['c']
            stream._dispatch_stages()
            topic, raw, _ = transport.sent[-1]
            header, _ = unpack(raw)
            target = 'b' if removed else 'c'
            assert topic == stream.work_topic(target, 'inc-' + target)
            assert stream.stage_inflight[header['input_id']]['member'] == target
            assert not future.done()


class ReplicaStageFailureTests(ReplicaStageTransportTests):
    def dispatch_admitted(self, stream):
        while stream.stage_queue:
            before = len(stream.stage_queue)
            stream._dispatch_stages()
            for item in stream.stage_inflight.values():
                item['admitted'] = True
            if len(stream.stage_queue) >= before:
                break

    def header(self, **updates):
        result = dict(kind='stage_work', token='token', stage='infer', input_id='a:stage:1',
            frame_id='f', aggregator='a', aggregator_instance='inc-a', generation=1,
            sequence=1, attempt=0, inputs=['image', 'depth'])
        result.update(updates)
        return result

    def test_malformed_stage_input_names_are_rejected_without_executing(self):
        stream, _ = self.stream_for('b')
        for names in (None, {}, 'image', ['image'], ['depth', 'image'], ['image', 'image', 'depth']):
            stream._work(self.header(inputs=names), [b'{}', b'{}'])
        assert stream.stage_jobs.empty()

    def test_queue_overflow_does_not_poison_duplicate_detection(self):
        stream, _ = self.stream_for('b')
        for index in range(stream.capacity):
            stream._work(self.header(input_id='job-' + str(index)), [b'{}', b'{}'])
        header = self.header(input_id='overflow')
        stream._work(header, [b'{}', b'{}'])
        work_id = ('inc-a', 1, 'overflow', 0)
        assert work_id not in stream.handled
        stream.stage_jobs.get_nowait()
        stream._work(header, [b'{}', b'{}'])
        assert work_id in stream.handled

    def test_stage_exception_is_terminal_and_duplicate_delivery_uses_cached_failure(self):
        stream, transport = self.stream_for('b')
        header = self.header()
        stream._work(header, [b'{}', b'{}'])
        stream.run_stage_jobs()
        response, _ = unpack(transport.sent[-1][1])
        assert not response['success']
        terminal = transport.sent[-1][1]
        stream._work(header, [b'{}', b'{}'])
        assert stream.stage_jobs.empty()
        assert transport.sent[-1][1] == terminal

    def test_stale_attempt_is_ignored_and_cardinality_cannot_change(self):
        stream, transport = self.stream_for('a')
        future = stream.submit_stage('infer', 'f', {'image': {}, 'depth': {}})
        stream._dispatch_stages()
        header, _ = unpack(transport.sent[-1][1])
        result = dict(kind='stage_result', token='token', input_id=header['input_id'],
            frame_id='f', member='b', instance_id='inc-b', generation=1, sequence=1,
            attempt=0, success=True, cardinality='one_to_one', result_count=1,
            output_names=['mask', 'confidence'])
        stream.stage_inflight[header['input_id']]['attempt'] = 1
        stream._stage_result(result, [b'{}', b'0.9'])
        assert not future.done()
        result.update(attempt=1, cardinality='one_to_many')
        stream._stage_result(result, [b'{}', b'0.9'])
        with self.assertRaisesRegex(ValueError, 'result contract'):
            future.result()

    def test_stage_drain_waits_for_old_inflight_work(self):
        stream, transport = self.stream_for('a')
        stream.lease_until = 3
        stream.submit_stage('infer', 'f', {'image': {}, 'depth': {}})
        stream._dispatch_stages()
        stream.topology(dict(token='token', instance_id='inc-a', generation=2,
            aggregator='a', members={'a': 'inc-a', 'b': 'inc-b'}, draining=['b'], committed=True))
        stream.poll()
        assert stream.drained_generation < 2
        assert not any(name.startswith('business:') for name in transport.subscriptions)
        stream.stage_inflight.clear()
        stream.poll()
        assert stream.drained_generation == 2


    def test_stage_queue_at_capacity_falls_back_without_encoding(self):
        stream, transport = self.stream_for('a')
        source = {'image': {}, 'depth': {}}
        for _ in range(stream.capacity):
            assert stream.submit_stage('infer', 'f', source) is not None
        transport.encode = lambda *args, **kwargs: self.fail('full queue must not encode')
        assert stream.submit_stage('infer', 'fallback', source) is None

    def test_remote_optional_and_batched_outputs_preserve_named_sources(self):
        for cardinality, returned, expected in (
                ('zero_or_one', None, {}),
                ('one_to_many', [], {}),
                ('one_to_many', [{'mask': 'a', 'confidence': .8},
                                 {'mask': 'b', 'confidence': .9}],
                 {'f:0': {'mask': 'a', 'confidence': .8},
                  'f:1': {'mask': 'b', 'confidence': .9}})):
            with self.subTest(cardinality=cardinality, returned=returned):
                owner, owner_transport = self.stream_for('a')
                remote, remote_transport = self.stream_for('b')
                declaration = dict(StagePrimitive.__r2r_replica_stages__['infer'], cardinality=cardinality)
                variant = type('Variant', (StagePrimitive,), {
                    '__r2r_replica_stages__': {'infer': declaration},
                    'infer': lambda self, image, depth: returned})
                owner.primitive = variant()
                remote.primitive = variant()
                source = {'image': {'frame_id': 'f'}, 'depth': {'frame_id': 'f'}}
                future = owner.submit_stage('infer', 'f', source)
                owner._dispatch_stages()
                remote._work(*unpack(owner_transport.sent[-1][1]))
                assert remote.run_stage_jobs() == 1
                owner._stage_result(*unpack(remote_transport.sent[-1][1]))
                result = future.result(timeout=.1)
                assert result.sources == source
                assert result.results == expected

    def test_cancelled_stage_future_releases_queued_and_inflight_capacity(self):
        for dispatch in (False, True):
            stream, _ = self.stream_for('a')
            future = stream.submit_stage('infer', 'f', {'image': {}, 'depth': {}})
            if dispatch:
                stream._dispatch_stages()
            assert stream.status()['pending'] == 1
            assert future.cancel()
            assert stream.status()['pending'] == 0
            assert not stream.stage_futures

    def test_detached_stage_is_never_retried_and_does_not_block_replacement(self):
        stream, _ = self.stream_for('a')
        now = [1.0]
        stream.clock = lambda: now[0]
        stream.config['frame_timeout_ms'] = 540
        src = {'image': {}, 'depth': {}}
        queued = stream.submit_stage('infer', 'queued', src, target='b')
        assert stream.retire_stage(queued) and queued.cancelled()
        old = stream.submit_stage('infer', 'old', src, target='b')
        stream._dispatch_stages()
        assert stream.retire_stage(old)
        assert not stream._available_candidates({'b'}, {})
        assert not stream._timing('b').suspect
        now[0] = 1.55
        stream._expire_stages()
        assert stream._timing('b').suspect and stream._timing('b').timeouts == 1
        assert old.cancelled() and not stream.stage_futures and not stream.stage_inflight
        assert not stream.stage_queue and stream.stats['retried'] == 0
        stream.members['b'] = 'replacement'
        assert stream._available_candidates({'b'}, {}) == {'b'}

    def test_late_detached_result_updates_timing_without_retry(self):
        stream, _ = self.stream_for('a')
        stream.clock = lambda: 1.0
        old = stream.submit_stage('infer', 'f', {'image': {}, 'depth': {}}, target='b')
        stream._dispatch_stages()
        item = next(iter(stream.stage_inflight.values()))
        assert stream.retire_stage(old)
        stream.clock = lambda: 1.42
        stream._stage_result(dict(kind='stage_result', token='token', input_id=item['input_id'],
            frame_id='f', member='b', instance_id='inc-b', generation=1, sequence=item['sequence'],
            attempt=0, success=True, cardinality='one_to_one', result_count=1,
            output_names=['mask', 'confidence']), [b'{}', b'0.9'])
        assert stream._timing('b').samples and stream._available_candidates({'b'}, {}) == {'b'}
        assert not stream.retire_stage(old)
        assert not stream.stage_futures and not stream.stage_inflight
        assert stream.stats['retried'] == 0

    def test_stage_timeout_releases_entire_dead_replica_queue_and_reselects(self):
        stream, transport = self.stream_for('a')
        now = [1.0]
        stream.clock = lambda: now[0]
        stream.config['frame_timeout_ms'] = 60000
        stream.members['c'] = 'inc-c'
        stream._timing('b').observe(1, 60, 50, 50, 0)
        stream._timing('c').observe(1, 300, 300, 300, 0)
        for index in range(3):
            stream.submit_stage('infer', str(index), {'image': {}, 'depth': {}}, target='b')
        self.dispatch_admitted(stream)
        original = list(stream.stage_inflight.values())
        assert all(item['deadline'] == 61 for item in original)
        now[0] = 2.01
        stream._expire_stages()
        assert not stream.stage_inflight
        assert len(stream.stage_queue) == 3
        assert stream.timings['b'].suspect
        assert stream.timings['b'].timeouts == 3
        self.dispatch_admitted(stream)
        assert {item['member'] for item in stream.stage_inflight.values()} == {'c'}
        assert all(item['attempt'] == 1 for item in stream.stage_inflight.values())
        assert stream.stats['retried'] == 3

    def test_stage_probe_is_bounded_and_success_restores_timing(self):
        stream, transport = self.stream_for('a')
        now = [1.0]
        stream.clock = lambda: now[0]
        timing = stream._timing('b')
        timing.suspect, timing.retry_after = True, 6.0
        source = {'image': {}, 'depth': {}}
        unavailable = stream.submit_stage('infer', 'before', source)
        stream._dispatch_stages()
        from r2r.replica_stage_runtime import StageReplicaUnavailable
        with self.assertRaises(StageReplicaUnavailable):
            unavailable.result()
        now[0] = 6.0
        probe = stream.submit_stage('infer', 'probe', source)
        extra = stream.submit_stage('infer', 'extra', source)
        stream._dispatch_stages()
        assert len(stream.stage_inflight) == 1
        with self.assertRaises(StageReplicaUnavailable):
            extra.result()
        item = next(iter(stream.stage_inflight.values()))
        now[0] = 6.1
        stream._stage_result(dict(kind='stage_result', token='token', input_id=item['input_id'],
            frame_id='probe', member='b', instance_id='inc-b', generation=1, sequence=item['sequence'],
            attempt=0, success=True, cardinality='one_to_one', result_count=1,
            output_names=['mask', 'confidence'], processing_ms=40, residence_ms=60), [b'{}', b'0.9'])
        assert probe.done() and not timing.suspect
        assert timing.retry_after == 0
        self.assertAlmostEqual(timing.overhead_ms, 40)
        assert timing.samples == 1

    def test_removed_stage_incarnation_retries_without_waiting_for_deadline(self):
        stream, _ = self.stream_for('a')
        future = stream.submit_stage('infer', 'f', {'image': {}, 'depth': {}}, target='b')
        stream._dispatch_stages()
        stream.members['b'] = 'new-inc-b'
        stream._expire_stages()
        assert not stream.stage_inflight and len(stream.stage_queue) == 1
        assert not stream.timings['b'].timeouts
        stream._dispatch_stages()
        item = next(iter(stream.stage_inflight.values()))
        assert item['instance_id'] == 'new-inc-b' and item['attempt'] == 1
        assert not future.done()

    def test_result_from_removed_stage_incarnation_is_ignored_before_expiry(self):
        stream, transport = self.stream_for('a')
        future = stream.submit_stage('infer', 'f', {'image': {}, 'depth': {}}, target='b')
        stream._dispatch_stages()
        item = next(iter(stream.stage_inflight.values()))
        del stream.members['b']
        stream.timings.pop('b', None)
        stream._stage_result(dict(kind='stage_result', token='token', input_id=item['input_id'],
            frame_id='f', member='b', instance_id='inc-b', generation=1, sequence=item['sequence'],
            attempt=0, success=True, cardinality='one_to_one', result_count=1,
            output_names=['mask', 'confidence']), [b'{}', b'0.9'])
        assert not future.done() and stream.stats['duplicates'] == 1
        stream._expire_stages()
        assert not stream.stage_inflight

    def test_removed_stage_member_returns_inflight_frame_to_owner(self):
        stream, _ = self.stream_for('a')
        future = stream.submit_stage('infer', 'f', {'image': {}, 'depth': {}}, target='b')
        stream._dispatch_stages()
        del stream.members['b']
        stream.timings.pop('b', None)
        stream._expire_stages()
        stream._dispatch_stages()
        from r2r.replica_stage_runtime import StageReplicaUnavailable
        with self.assertRaises(StageReplicaUnavailable):
            future.result()
        assert not stream.stage_inflight and not stream.stage_queue and not stream.stage_futures

    def test_delayed_stage_result_cannot_complete_a_reassigned_frame(self):
        stream, _ = self.stream_for('a')
        stream.members['c'] = 'inc-c'
        now = [1.0]
        stream.clock = lambda: now[0]
        stream._timing('b').observe(1, 50, 50, 50, 0)
        future = stream.submit_stage('infer', 'f', {'image': {}, 'depth': {}}, target='b')
        stream._dispatch_stages()
        before = dict(next(iter(stream.stage_inflight.values())))
        now[0] = 2.01
        stream._expire_stages(); stream._dispatch_stages()
        result = dict(kind='stage_result', token='token', input_id=before['input_id'], frame_id='f',
            member='b', instance_id='inc-b', generation=1, sequence=before['sequence'], attempt=0,
            success=True, cardinality='one_to_one', result_count=1, output_names=['mask', 'confidence'])
        stream._stage_result(result, [b'{}', b'0.9'])
        assert not future.done() and stream.stats['duplicates'] == 1
        after = next(iter(stream.stage_inflight.values()))
        result.update(member='c', instance_id='inc-c', attempt=after['attempt'])
        stream._stage_result(result, [b'{}', b'0.9'])
        assert future.result().frame_id == 'f'

    def test_repeated_failed_probes_do_not_inflate_recovery_deadline(self):
        stream, _ = self.stream_for('a')
        now = [1.0]
        stream.clock = lambda: now[0]
        stream.config['frame_timeout_ms'] = 60000
        stream._timing('b').observe(1, 50, 50, 50, 0)
        for index in range(3):
            future = stream.submit_stage('infer', str(index), {'image': {}, 'depth': {}}, target='b')
            stream._dispatch_stages()
            item = next(iter(stream.stage_inflight.values()))
            assert item['deadline'] == now[0] + 60
            now[0] += 1.1
            stream._expire_stages()
            stream._dispatch_stages()
            from r2r.replica_stage_runtime import StageReplicaUnavailable
            with self.assertRaises(StageReplicaUnavailable):
                future.result()
            now[0] += 5

    def test_stage_backlog_keeps_running_while_worker_reports_progress(self):
        stream, _ = self.stream_for('a')
        now = [1.0]
        stream.clock = lambda: now[0]
        stream.config['frame_timeout_ms'] = 60000
        timing = stream._timing('b')
        timing.observe(1, 100, 100, 100, 0)
        for index in range(3):
            stream.submit_stage('infer', str(index), {'image': {}, 'depth': {}}, target='b')
        self.dispatch_admitted(stream)
        now[0] = 10
        timing.observe(9.9, 4000, 3900, 100, 0)
        stream._expire_stages()
        assert len(stream.stage_inflight) == 3 and not timing.suspect
        now[0] = 61
        timing.observe(60.9, 4000, 3900, 100, 0)
        stream._expire_stages()
        assert not stream.stage_inflight and timing.suspect

    def test_stage_no_progress_budget_limits_jitter_recovery_delay(self):
        stream, _ = self.stream_for('a')
        now = [1.0]
        stream.clock = lambda: now[0]
        stream.config['frame_timeout_ms'] = 60000
        stream.members['c'] = 'inc-c'
        timing = stream._timing('b')
        timing.observe(1.0, 4100, 100, 100, 0)
        stream._timing('c').observe(1.0, 300, 300, 300, 0)
        future = stream.submit_stage('infer', 'jitter', {'image': {}, 'depth': {}}, target='b')
        self.dispatch_admitted(stream)

        # The learned 4-second transport delay gets a 10-second no-progress
        # allowance; it must not expand to the old 16-second threshold.
        now[0] = 10.9
        stream._expire_stages()
        assert len(stream.stage_inflight) == 1 and not timing.suspect
        now[0] = 11.3
        stream._expire_stages()
        assert not stream.stage_inflight and timing.suspect
        assert stream.stats['retried'] == 1
        assert not future.done()
        self.dispatch_admitted(stream)
        reassigned = next(iter(stream.stage_inflight.values()))
        assert reassigned['member'] == 'c' and reassigned['attempt'] == 1

    def test_stage_deadline_respects_legitimate_queue_and_hard_timeout(self):
        stream, _ = self.stream_for('a')
        stream.config['frame_timeout_ms'] = 60000
        stream._timing('b').observe(1, 4000, 4000, 4000, 0)
        for index in range(3):
            stream.submit_stage('infer', str(index), {'image': {}, 'depth': {}}, target='b')
        self.dispatch_admitted(stream)
        assert [item['deadline'] for item in stream.stage_inflight.values()] == [61, 61, 61]
        stream.clock = lambda: 10
        stream._expire_stages()
        assert len(stream.stage_inflight) == 3


    def test_stage_admission_window_bounds_unacknowledged_payloads(self):
        owner, transport = self.stream_for('a')
        for index in range(owner.capacity):
            owner.submit_stage('infer', str(index), {'image': {}, 'depth': {}}, target='b')
        owner._dispatch_stages()
        assert len(owner.stage_inflight) == 2
        assert len(owner.stage_queue) == owner.capacity - 2
        item = next(iter(owner.stage_inflight.values()))
        owner._stage_ack(dict(item['header'], kind='stage_ack', member='b', instance_id='inc-b'))
        owner._dispatch_stages()
        assert len(owner.stage_inflight) == 3
        assert sum(not x['admitted'] for x in owner.stage_inflight.values()) == 2

    def test_stage_delivery_retries_unacknowledged_work_without_new_attempt(self):
        owner, transport = self.stream_for('a')
        now = [1.0]; owner.clock = lambda: now[0]
        future = owner.submit_stage('infer', 'f', {'image': {}, 'depth': {}}, target='b')
        owner._dispatch_stages()
        first = transport.sent[-1][1]
        now[0] = 2.1
        owner._refresh_stage_delivery()
        assert transport.sent[-1][1] == first
        assert not future.done() and owner.stats['retried'] == 0
        item = next(iter(owner.stage_inflight.values()))
        owner._stage_ack(dict(item['header'], kind='stage_ack', member='b', instance_id='inc-b'))
        now[0] = 3.2; owner._refresh_stage_delivery()
        query, payloads = unpack(transport.sent[-1][1])
        assert query['kind'] == 'stage_query' and not payloads
        assert query['attempt'] == 0

    def test_stage_result_query_recovers_a_lost_result_without_reexecution(self):
        owner, transport = self.stream_for('a')
        remote, remote_transport = self.stream_for('b')
        source = {'image': {'frame_id': 'f', 'pixels': 'raw'},
                  'depth': {'frame_id': 'f', 'confidence': .9}}
        future = owner.submit_stage('infer', 'f', source, target='b')
        owner._dispatch_stages()
        header, payloads = unpack(transport.sent[-1][1])
        remote._work(header, payloads)
        ack, empty = unpack(remote_transport.sent[-1][1])
        assert ack['kind'] == 'stage_ack' and not empty
        owner._stage_ack(ack)
        assert remote.run_stage_jobs() == 1
        terminal = remote_transport.sent[-1][1]
        remote._work(dict(header, kind='stage_query'), [])
        assert remote.stage_jobs.empty()
        assert remote_transport.sent[-1][1] == terminal
        owner._stage_result(*unpack(terminal))
        assert future.result().sources == source

    def test_duplicate_stage_admission_reacks_without_requeueing(self):
        remote, transport = self.stream_for('b')
        header = self.header()
        remote._work(header, [b'{}', b'{}'])
        ack = transport.sent[-1][1]
        remote._work(header, [b'{}', b'{}'])
        assert transport.sent[-1][1] == ack
        assert remote.stage_jobs.qsize() == 1

    def test_stage_ack_rejects_wrong_identity_and_boolean_attempt(self):
        owner, _ = self.stream_for('a')
        owner.submit_stage('infer', 'f', {'image': {}, 'depth': {}}, target='b')
        owner._dispatch_stages()
        item = next(iter(owner.stage_inflight.values()))
        ack = dict(item['header'], kind='stage_ack', member='b', instance_id='inc-b')
        for fields in ({'attempt': False}, {'token': 'wrong'}, {'instance_id': 'old'}, {'generation': 2}):
            owner._stage_ack(dict(ack, **fields))
            assert not item['admitted']
        owner._stage_ack(ack)
        assert item['admitted']



if __name__ == '__main__':
    unittest.main()
