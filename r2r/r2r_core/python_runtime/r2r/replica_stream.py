"""Worker-owned Stream routing for scheduled compute services.

Only the elected Worker opens business ports. Internal frames carry a topology
term and an input identity. Adaptive partial stages can offload local compute.
"""
from collections import Counter, OrderedDict, deque
from .invocation import InvocationContext
from .primitive_result import PrimitiveResult
import hashlib
import json
import math
import queue
import struct
import sys
import time
import threading
import uuid
from concurrent.futures import Future

MAX_FRAME_BYTES = 64 * 1024 * 1024
MAX_HEADER_BYTES = 65536


def pack(header, payloads=()):
    payloads = [bytes(value) for value in payloads]
    metadata = dict(header, sizes=[len(value) for value in payloads])
    raw = json.dumps(metadata, separators=(',', ':'), allow_nan=False).encode()
    if len(raw) > MAX_HEADER_BYTES or sum(metadata['sizes']) + len(raw) > MAX_FRAME_BYTES:
        raise ValueError('replica stream frame exceeds transport budget')
    return struct.pack('!I', len(raw)) + raw + b''.join(payloads)


def unpack(raw):
    if len(raw) < 4 or len(raw) > MAX_FRAME_BYTES + 4:
        raise ValueError('invalid replica stream frame length')
    length = struct.unpack('!I', raw[:4])[0]
    if length > MAX_HEADER_BYTES or length + 4 > len(raw):
        raise ValueError('invalid replica stream header')
    header = json.loads(bytes(raw[4:4 + length]))
    sizes = header.pop('sizes')
    if not isinstance(sizes, list) or any(type(n) is not int or n < 0 for n in sizes):
        raise ValueError('invalid replica payload lengths')
    if 4 + length + sum(sizes) != len(raw):
        raise ValueError('replica payload length mismatch')
    offset = 4 + length
    payloads = []
    for size in sizes:
        payloads.append(bytes(raw[offset:offset + size]))
        offset += size
    return header, payloads


def select_instances(key, instances, broadcast=False):
    instances = sorted(set(instances))
    if broadcast or not instances:
        return instances
    return [max(instances, key=lambda item: hashlib.sha256((key + '\0' + item).encode()).digest())]


def _field(value, path):
    """Resolve declared message fields, including an explicitly traversed JSON string."""
    for field in path.split('.'):
        if isinstance(value, str):
            value = json.loads(value)
        value = value[field] if isinstance(value, dict) else getattr(value, field)
    if isinstance(value, bool) or not isinstance(value, (str, int)) or not str(value) or len(str(value).encode()) > 256:
        raise ValueError('Stream correlation key must be a nonempty string or integer within 256 bytes')
    return value


def field_value(value, path):
    return str(_field(value, path))


class ReplicaTiming:
    """One incarnation's round-trip observations, measured at the aggregator."""
    def __init__(self, incarnation):
        self.incarnation = incarnation
        self.samples = self.assigned = self.probes = self.timeouts = self.failures = 0
        self.e2e_ms = self.processing_ms = self.overhead_ms = 0.0
        self.last_sample = self.last_sent = None
        self.timeout_floor_ms = 0.0
        self.retry_after = 0.0
        self.suspect = False

    @staticmethod
    def duration(value):
        return type(value) in (int, float) and math.isfinite(value) and 0 < value < 3600000

    def observe(self, now, elapsed_ms, residence_ms, processing_ms, ahead):
        if not self.duration(elapsed_ms):
            return
        # Residence includes the Worker's prefetch queue. Only a local read-to-
        # terminal duration isolates service time; older Workers use a bound.
        if not self.duration(processing_ms):
            processing_ms = (residence_ms if self.duration(residence_ms) else elapsed_ms) / (ahead + 1)
        overhead_ms = max(0.0, elapsed_ms - residence_ms) if self.duration(residence_ms) else 0.0
        alpha = .2 if self.samples else 1.0
        for field, value in (('e2e_ms', elapsed_ms), ('processing_ms', processing_ms), ('overhead_ms', overhead_ms)):
            setattr(self, field, (1 - alpha) * getattr(self, field) + alpha * value)
        self.samples += 1
        self.last_sample = now
        self.timeout_floor_ms = 0.0
        self.retry_after = 0.0
        self.suspect = False

    def predict(self, now, outstanding, fallback_ms):
        service = self.processing_ms if self.samples else fallback_ms
        overhead = self.overhead_ms if self.samples else 0.0
        # Split the measured round-trip overhead to estimate arrival and return.
        # Both durations use local clocks; no device clock synchronization is needed.
        finish = float('-inf')
        for sent in outstanding:
            arrival = overhead / 2 - max(0.0, (now - sent) * 1000)
            finish = max(finish, arrival) + service
        return max(self.timeout_floor_ms, max(overhead / 2, finish) + service + overhead / 2)

    def should_probe(self, now):
        # An idle, disfavoured replica occasionally gets real work so a speedup
        # can be discovered without synthetic probes or an extra RPC.
        interval = max(5.0, 8 * (self.processing_ms + self.overhead_ms) / 1000)
        return self.last_sent is None or now - self.last_sent >= interval


class CycleWindow:
    """Bounded timing samples from one observer clock; message IDs correlate boundaries."""
    def __init__(self, target, capacity=256, clock=time.monotonic):
        self.target, self.capacity, self.clock = target, capacity, clock
        self.pending = OrderedDict()
        self.finished = OrderedDict()
        self.outputs_seen = OrderedDict()
        self.samples = deque(maxlen=128)
        self.total_samples = self.total_misses = 0
        self.last_output = None
        self.output_interval_ms = 0.0
        self.invalid = self.expired = self.evicted = 0
        self.lock = threading.Lock()

    def observe(self, direction, value, now=None):
        try:
            key = field_value(value, self.target['correlation_key'])
        except (ValueError, KeyError, AttributeError, TypeError):
            with self.lock:
                self.invalid += 1
            return
        now = self.clock() if now is None else now
        with self.lock:
            self._expire(now)
            if direction == 'output' and key not in self.outputs_seen:
                self.outputs_seen[key] = now
                while len(self.outputs_seen) > self.capacity:
                    self.outputs_seen.popitem(last=False)
                if self.last_output is not None:
                    interval = max(0, (now - self.last_output) * 1000)
                    self.output_interval_ms = interval if not self.output_interval_ms else .8*self.output_interval_ms+.2*interval
                self.last_output = now
            if key in self.finished:
                return
            item = self.pending.setdefault(key, {})
            item.setdefault(direction, now)
            if 'input' in item and 'output' in item:
                # Cross-topic arrival reversal cannot establish latency.
                if item['output'] >= item['input']:
                    self._record((item['output'] - item['input']) * 1000)
                else:
                    self.invalid += 1
                del self.pending[key]
                self._finish(key, now)
            while len(self.pending) > self.capacity:
                key, item = self.pending.popitem(last=False)
                if 'input' in item:
                    self._record(float('inf'))
                self._finish(key, now)
                self.evicted += 1

    def _finish(self, key, now):
        self.finished[key] = now
        while len(self.finished) > self.capacity:
            self.finished.popitem(last=False)

    def _record(self, elapsed_ms):
        self.samples.append(elapsed_ms)
        self.total_samples += 1
        self.total_misses += int(elapsed_ms > self.target['period_ms'])

    def record_latency(self, elapsed_ms):
        with self.lock:
            self._record(elapsed_ms)

    def _expire(self, now):
        timeout = max(1.0, self.target['period_ms'] / 1000 * 4)
        for key, item in list(self.pending.items()):
            if now - min(item.values()) >= timeout:
                del self.pending[key]
                self._finish(key, now)
                if 'input' in item:
                    self._record(float('inf'))
                    self.expired += 1

    def status(self):
        with self.lock:
            self._expire(self.clock())
            valid = [sample for sample in self.samples if sample != float('inf')]
            return dict(id=self.target['id'], samples=len(self.samples),
                        total_samples=self.total_samples, total_misses=self.total_misses,
                        latency_ms=sum(valid)/len(valid) if valid else None,
                        miss_rate=sum(sample > self.target['period_ms'] for sample in self.samples)/len(self.samples) if self.samples else 0,
                        output_interval_ms=self.output_interval_ms, pending=len(self.pending),
                        expired=self.expired, evicted=self.evicted, invalid=self.invalid)


class StreamContext(InvocationContext):
    """A service invocation associated with one admitted Stream message."""
    def __init__(self, input_id, partition_key, sequence, generation, replica_id,
                 cancelled, session_id='', instance_id=''):
        super().__init__(session_id=session_id, request_id=input_id, cancelled=cancelled)
        self.input_id = input_id
        self.partition_key = partition_key
        self.affinity_key = partition_key
        self.sequence = sequence
        self.generation = generation
        self.replica_id = replica_id
        self.service_id = replica_id
        self.instance_id = instance_id
        self.interface = 'serve'

    def result(self, data=None, *, success=True, message='OK', checkpoint=None):
        # Stream payloads can contain typed messages and large images.
        if type(success) is not bool or not isinstance(message, str):
            raise ValueError('result needs a boolean success and a string message')
        if checkpoint is not None:
            raise ValueError('Stream results do not support checkpoints')
        return PrimitiveResult(success, message, {} if data is None else data)


class WorkerStreamTransport:
    """Raw Stream endpoints over the existing Worker Zenoh session."""
    def __init__(self, primitive, capacity=64):
        import r2r_worker_stream as worker_stream
        self.worker_stream = worker_stream
        self.bridge = worker_stream._zenoh
        if self.bridge is None:
            raise RuntimeError('replica Stream requires the Worker Zenoh bridge')
        if not self.bridge.is_open() and not worker_stream.init_zenoh():
            raise RuntimeError('replica Stream could not open the Worker Zenoh session')
        self.primitive = primitive
        policy = primitive.params.get('__replica_policy', {})
        self.stage_protocol = bool(primitive.params.get('__replica_stage')
                                   and not policy.get('scheduling', {}).get('stream', {}).get('processing'))
        self.capacity = capacity
        self.queues = {}
        self.publishers = {}
        self.publisher_serial = 0
        self.topics = {}

    def subscribe(self, name, topic, capacity=64, ready_id=''):
        self.bridge.declare_subscriber(name, topic, 'zenoh', capacity,
                                       MAX_FRAME_BYTES, 'drop_oldest', ready_id)
        self.queues[name] = True
        self.topics[name] = topic

    def unsubscribe(self, name):
        self.queues.pop(name, None)
        self.topics.pop(name, None)
        if self.bridge.is_open():
            self.bridge.undeclare(name)

    def read(self, name):
        if name not in self.queues:
            return None
        return self.bridge.read(name, 0)

    def send(self, topic, raw, ready_ids=()):
        name = self.publishers.get(topic)
        if name is None:
            name = '__replica_stream_pub__:' + str(self.publisher_serial)
            self.publisher_serial += 1
            if ready_ids:
                self.bridge.declare_publisher(name, topic, 'zenoh', list(ready_ids))
            else:
                # Partial stages acknowledge admission and bound their send window.
                # A broken link must not block the shared heartbeat/polling loop.
                self.bridge.advertise_topic(name, topic, 'drop' if self.stage_protocol else 'block')
            self.publishers[topic] = name
        if not self.bridge.publish(name, bytes(raw)):
            raise RuntimeError('replica Stream publish failed')

    def unpublish(self, topic):
        name = self.publishers.pop(topic, None)
        if name is not None and self.bridge.is_open():
            self.bridge.undeclare(name)

    def decode(self, port, raw, *, fetch_blobs=True, output=False):
        worker_stream = self.worker_stream
        pt = worker_stream._declared_port(self.primitive, port, output)
        if pt is None or worker_stream._msgport is None:
            return raw
        header, ok, error = worker_stream._msgport.check_incoming(pt, raw)
        if not ok:
            if worker_stream._msgport.check_mode() == 'strict':
                raise ValueError(error)
            print(f'[WorkerStream] {port}: {error}', file=sys.stderr)
        if header is not None:
            return worker_stream._msgport.decode_frame(header, raw, fetch_blobs=fetch_blobs)
        return worker_stream._msgport.to_message(pt, raw)

    def decode_mode(self, port, raw, mode):
        if mode == 'read_raw':
            return raw
        worker_stream = self.worker_stream
        pt = worker_stream._declared_port(self.primitive, port, False)
        if pt is None or worker_stream._msgport is None:
            return raw
        header, ok, error = worker_stream._msgport.check_incoming(pt, raw)
        if not ok:
            if worker_stream._msgport.check_mode() == 'strict':
                raise ValueError(error)
            print(f'[WorkerStream] {port}: {error}', file=sys.stderr)
        if header is not None:
            return worker_stream._msgport.decode_frame(header, raw)
        if mode == 'read_msg':
            return worker_stream._msgport.to_message(pt, raw)
        return raw

    def encode(self, port, data, sequence, *, output=True):
        worker_stream = self.worker_stream
        pt = worker_stream._declared_port(self.primitive, port, output)
        if pt is None or worker_stream._msgport is None:
            return data.encode() if isinstance(data, str) else bytes(data)
        return worker_stream._msgport.encode_for_port(pt, data, port, seq=sequence)

    def decode_observation(self, raw):
        from .msg import frame, port
        header = frame.parse(raw)
        if header is None:
            return json.loads(raw)
        return port.decode_frame(header, raw, fetch_blobs=False)

    def close(self):
        for name in list(self.queues):
            self.unsubscribe(name)
        for topic in list(self.publishers):
            self.unpublish(topic)


class ReplicaStream:
    def __init__(self, endpoint, transport=None, clock=time.monotonic, journal_dir=None):
        self.endpoint = endpoint
        self.primitive = endpoint.primitive
        self.policy = endpoint._state_policy
        self.scheduling = self.policy['scheduling']
        self.config = self.scheduling['stream']
        self.transport = transport or WorkerStreamTransport(self.primitive, self.config.get('queue_capacity', 64))
        self.clock = clock
        self.root = 'r2r/replica_stream/' + endpoint.session_id + '/' + self.policy['token']
        self.member = endpoint.service_id
        self.incarnation = endpoint.epoch
        self.generation = 0
        self.committed_generation = 0
        self.aggregator = self.compute_target = ''
        self.drained_generation = 0
        self.draining = set()
        self.execution_ms = 0.0
        self.timings = {}
        self.worker_terminals = OrderedDict()
        self.members = {}
        self.lease_until = 0
        self.sequence = 0
        self.committed = 0
        self.queue = deque()
        self.inflight = OrderedDict()
        self.results = {}
        self.latest = OrderedDict()
        self.snapshots = {}
        self.faulted_keys = set()
        self.handled = OrderedDict()
        self.processing = getattr(endpoint, "_stream_processing", None)
        self.stage_mode = self.primitive.params.get('__replica_stage') is not None
        self.processing_pending = {}
        # Remote stage jobs run on the receiving service's owner thread.
        self.stage_jobs = queue.Queue(maxsize=self.capacity)
        self.stage_lock = threading.RLock()
        self.stage_queue = deque()
        self.stage_inflight = OrderedDict()
        self.stage_futures = {}
        self.stage_serial = 0
        self.stage_executor = None
        self.paced = self.config.get('output_pacing') == 'adaptive'
        stage = getattr(type(self.primitive), '__r2r_replica_stages__', {}).get(
            self.primitive.params.get('__replica_stage'), {})
        self.live_stage = self.paced and stage.get('input_policy') == 'latest'
        self.freshness_standby = set()
        self.live_settle_until = 0.0
        self.last_delivery = None
        self.processing_contexts = {}
        self.demand = {}
        self.used_tickets = {}
        self.last_credit = None
        self.credit_renewal = 0
        self.business_inputs = {}
        self.business_outputs = {}
        self.stats = dict(received=0, completed=0, skipped=0, dropped=0, duplicates=0, failed=0, retried=0)
        self.cycle_period_ms = 0.0
        self.cycle_samples = 0
        self.last_output = None
        self.output_interval_ms = 0.0
        self.cycle_windows = {t['id']: CycleWindow(t, clock=clock) for t in self.policy.get('cycle_targets', [])}
        self.observer_stop = threading.Event()
        self.observer_thread = None
        self.observer_ports = {}
        tunnels = self.primitive.params.get('__replica_stream_tunnels', self.primitive.params.get('__tunnels', {}))
        for key, tunnel in tunnels.items():
            port = tunnel.get('primitive_port') or key.split(':', 1)[-1]
            (self.business_inputs if tunnel.get('direction') == 'input' else self.business_outputs)[port] = tunnel
        self.merges = queue.Queue(maxsize=self.capacity)
        self.merged = queue.Queue(maxsize=self.capacity)
        self.sources = {}
        for port, tunnel in self.business_inputs.items():
            source = tunnel.get('__stream_source')
            if self.config.get('processing') and not (isinstance(source, (tuple, list)) and len(source) == 2
                    and all(isinstance(part, str) and part for part in source)):
                raise ValueError('partitioned Stream requires one identified upstream step/port: ' + port)
            self.sources[port] = tuple(source or ('topic', tunnel.get('topic', port)))
        sources = sorted(set(self.sources.values()))
        self.source_handles = {source: index + 1 for index, source in enumerate(sources)}
        self.source_ids = {source: hashlib.sha256(json.dumps([self.root, *source],
            separators=(',', ':')).encode()).hexdigest()[:32] for source in sources}
        self.source_epochs = {self.source_ids[source]: uuid.uuid4().hex for source in sources}
        self.source_sequences = Counter()
        if self.config.get('processing'):
            if len(self.business_inputs) != 1 or len(self.business_outputs) != 1:
                raise ValueError('port processing requires one bound input and output')
            from .stream_processing import StreamProcessing
            input_port, output_port = next(iter(self.business_inputs)), next(iter(self.business_outputs))
            self.processing = StreamProcessing(input_port, output_port, capacity=self.capacity,
                processing=self.config['processing'], max_bytes=MAX_FRAME_BYTES - MAX_HEADER_BYTES)
            from .base import R2RPrimitiveBase
            self.processing.on_demand = getattr(type(self.primitive), 'execute', None) is R2RPrimitiveBase.execute
            self.processing.decode = lambda raw, mode: self.transport.decode_mode(input_port, raw, mode)
            self.processing.encode = lambda value, ident: bytes(self.transport.encode(output_port, value,
                self.processing_contexts[ident]['sequence']))
            self.processing.begin = self._processing_begin
            self.processing.finish = self._processing_finish
            self.processing.release = self._processing_release
            endpoint._stream_processing = self.processing
        self.transport.subscribe('replica:work', self.work_topic(self.member, self.incarnation), self.capacity)
        self.result_members = set()
        self.business_open = False
        self.journal = None
        self.recovery_peer = ''
        self.peer_revision = 0
        self.peer_seeded = False
        self.journal_seed = None
        self.journal_send_after = 0
        self.journal_batch_until = 0
        self.recovered = False
        if journal_dir is not None or isinstance(self.transport, WorkerStreamTransport):
            from .stream_journal import StreamJournal, default_directory
            self.journal = StreamJournal(journal_dir or default_directory(), self.root + '/' + self.member)
            self.transport.subscribe('replica:journal', self.root + '/journal/' + self.member + '/' + self.incarnation, self.capacity)

    def _journal_meta(self):
        return dict(sequence=self.sequence, committed=self.committed, snapshots=self.snapshots,
                    latest=list(self.latest.items()), faulted_keys=sorted(self.faulted_keys),
                    source_epochs=self.source_epochs, source_sequences=dict(self.source_sequences), stats=self.stats)

    def _journal(self, kind, payloads=(), **fields):
        if self.journal is None:
            return 0
        metadata = json.dumps(self._journal_meta(), separators=(',', ':'), allow_nan=False).encode()
        return self.journal.append(pack(dict(kind=kind, meta_payload=True, **fields), [metadata, *payloads]),
                                   keep_change=bool(self.recovery_peer))

    def _restore_journal(self):
        if self.journal is None or self.recovered:
            return
        meta, frames = self.journal.read()
        self.recovered = True
        if meta is None:
            return
        for field in ('sequence', 'committed', 'snapshots', 'source_epochs', 'stats'):
            setattr(self, field, meta[field])
        self.stats.setdefault('retried', 0)
        self.latest = OrderedDict(meta['latest'])
        self.source_sequences = Counter(meta['source_sequences'])
        self.faulted_keys = set(meta['faulted_keys'])
        for item, raw, terminal in frames:
            item['raw'], item['accepted'] = raw, self.clock()
            if terminal is not None:
                header, payloads = unpack(terminal)
                item['winner'] = (header, payloads) if header else None
                item['generation'] = self.generation - 1
                item['journal_revision'] = self.journal.revision
                self.results[item['sequence']] = item
            else:
                item['attempt'] = item.get('attempt', 0) + 1
                item['journal_revision'] = self.journal.revision
                if self._retry_allowed(item):
                    self.queue.append(item)
                    self.stats['retried'] += 1
                else:
                    self.faulted_keys.add(item['key'])
                    item['generation'] = self.generation - 1
                    item['winner'] = None
                    self.results[item['sequence']] = item
                    self.stats['failed'] += 1

    def _journal_ready(self, revision):
        return not self.journal or not self.recovery_peer or (self.peer_seeded and self.peer_revision >= revision)

    def _sync_journal(self):
        if self.journal is None:
            return
        for _ in range(16):
            raw = self.transport.read('replica:journal')
            if raw is None:
                break
            header, payloads = unpack(raw)
            if header.get('token') != self.policy['token'] or header.get('generation') != self.generation:
                continue
            sender = header.get('sender')
            if self.members.get(sender) != header.get('instance_id'):
                continue
            if header.get('kind') == 'journal_ack' and sender == self.recovery_peer:
                revision = header.get('revision')
                seed = self.journal_seed
                if not self.peer_seeded:
                    if (seed is None or header.get('seed') != seed.id or revision != seed.revision
                            or type(header.get('next_chunk')) is not int):
                        continue
                    index = header['next_chunk']
                    if index == seed.count and header.get('installed') is True:
                        self.peer_revision, self.peer_seeded = revision, True
                        self.journal_send_after = 0
                        seed.close()
                        self.journal_seed = None
                        self.journal.prune(revision)
                    elif 0 <= index <= seed.index + 1 and index < seed.count:
                        seed.index = max(seed.index, index)
                        self.journal_send_after = 0
                elif header.get('seed') is None and type(revision) is int and 0 <= revision <= self.journal.revision:
                    self.peer_revision = max(self.peer_revision, revision)
                    self.journal.prune(self.peer_revision)
                    if self.peer_revision >= self.journal_batch_until:
                        self.journal_send_after = 0
            elif header.get('kind') == 'journal' and sender == self.aggregator and sender != self.member:
                if len(payloads) != 1:
                    continue
                ack = dict(kind='journal_ack', token=self.policy['token'], generation=self.generation,
                           sender=self.member, instance_id=self.incarnation)
                if header.get('checkpoint'):
                    index, installed = self.journal.receive_checkpoint(header, payloads[0])
                    ack.update(seed=header['seed'], revision=header['revision'], next_chunk=index, installed=installed)
                else:
                    if not self.journal.installed_seed:
                        continue
                    try:
                        self.journal.apply(header['revision'], payloads[0], keep_change=False)
                    except ValueError:
                        continue
                    ack['revision'] = self.journal.revision
                self.transport.send(self.root + '/journal/' + sender + '/' + self.members[sender], pack(ack))
        if self.aggregator != self.member or not self.recovery_peer or self.committed_generation != self.generation:
            return
        if self.clock() < self.journal_send_after:
            return
        topic = self.root + '/journal/' + self.recovery_peer + '/' + self.members[self.recovery_peer]
        header = dict(kind='journal', token=self.policy['token'], generation=self.generation,
                      sender=self.member, instance_id=self.incarnation)
        if not self.peer_seeded:
            self.journal_send_after = self.clock() + .25
            if self.journal_seed is None:
                self.journal_seed = self.journal.checkpoint()
            seed = self.journal_seed
            self.transport.send(topic, pack(dict(header, checkpoint=True, revision=seed.revision,
                seed=seed.id, chunk=seed.index, bytes=seed.size), [seed.chunk()]))
        else:
            # One acknowledged window prevents retries from flooding a slower peer's queue.
            limit = min(8, self.capacity)
            if self.peer_revision < self.journal_batch_until:
                limit = min(limit, self.journal_batch_until - self.peer_revision)
            changes = self.journal.changes(self.peer_revision, limit=limit)
            if not changes:
                return
            self.journal_batch_until = changes[-1][0]
            self.journal_send_after = self.clock() + .25
            for revision, raw in changes:
                self.transport.send(topic, pack(dict(header, checkpoint=False, revision=revision), [raw]))

    @property
    def capacity(self):
        return self.config.get('queue_capacity', 64)

    def work_topic(self, member, incarnation):
        return self.root + '/worker/' + member + '/' + incarnation

    def result_topic(self, member, incarnation):
        return self.root + '/results/' + member + '/' + incarnation

    def topology(self, message):
        if self.stage_mode:
            with self.stage_lock:
                return self._topology(message)
        return self._topology(message)

    def _topology(self, message):
        if (message.get('token') != self.policy['token'] or message.get('instance_id') != self.incarnation
                or type(message.get('generation')) is not int or message['generation'] < self.generation):
            return
        members = message['members']
        if not isinstance(members, dict) or len(members) > self.scheduling.get('max_replicas', 3):
            raise ValueError('invalid stream membership')
        generation = message['generation']
        aggregator = message['aggregator']
        target = message.get('compute_target', '')
        peer = message.get('recovery_peer', '')
        if peer and (peer not in members or peer == aggregator):
            raise ValueError('invalid recovery peer')
        draining = set(message.get('draining', ()))
        if not draining <= set(members) or aggregator in draining or target in draining:
            raise ValueError('invalid draining Stream membership')
        if target and target not in members:
            raise ValueError('unknown Stream compute target')
        if generation == self.generation and (members != self.members or aggregator != self.aggregator or target != self.compute_target or draining != self.draining or peer != self.recovery_peer):
            raise ValueError('conflicting stream generation')
        was_aggregator = self.aggregator == self.member
        previous_members = self.result_members
        previous_incarnations = self.members
        if generation != self.generation:
            self.demand.clear()
            self.used_tickets = {k: v for k, v in self.used_tickets.items() if members.get(k[0]) == k[1]}
        # Routing generations do not invalidate an unchanged journal replication pair.
        changed_generation = generation != self.generation
        journal_pair = (self.aggregator, self.members.get(self.aggregator),
                        self.recovery_peer, self.members.get(self.recovery_peer))
        next_pair = (aggregator, members.get(aggregator), peer, members.get(peer))
        self.generation, self.members, self.aggregator, self.compute_target = generation, members, aggregator, target
        self.draining = draining
        if changed_generation:
            self.last_delivery = None
            self.freshness_standby.clear()
            self.live_settle_until = 0.0
        self.timings = {member: timing for member, timing in self.timings.items()
                        if members.get(member) == timing.incarnation}
        if was_aggregator and aggregator != self.member:
            self.timings.clear()
        if journal_pair != next_pair:
            self.journal_batch_until = 0
            self.peer_revision, self.peer_seeded = 0, False
            if self.journal_seed is not None:
                self.journal_seed.close()
                self.journal_seed = None
            if self.journal is not None:
                self.journal.reset_transfer()
        self.recovery_peer = peer
        if changed_generation or journal_pair != next_pair:
            self.journal_send_after = 0
        if message.get('committed') is True:
            self.committed_generation = generation
        wanted = set(members) if aggregator == self.member else set()
        for member in previous_members - wanted:
            self.transport.unsubscribe('result:' + member)
        for member in wanted:
            if member in previous_members and previous_incarnations.get(member) == members[member]:
                continue
            if member in previous_members:
                self.transport.unsubscribe('result:' + member)
            self.transport.subscribe('result:' + member, self.result_topic(member, members[member]), self.capacity)
        self.result_members = wanted
        self.lease_until = self.clock() + 2
        if was_aggregator and aggregator != self.member:
            self.recovered = False
            self._close_business()
            self.queue.clear()
            self.inflight.clear()
            self.results.clear()
        if aggregator == self.member:
            self._restore_journal()
        if aggregator == self.member and message.get('committed') is True and not self.business_open:
            if not self.stage_mode:
                for port, tunnel in self.business_inputs.items():
                    self.transport.subscribe('business:' + port, tunnel['topic'], self.capacity,
                                             tunnel.get('__consumer_id', tunnel.get('consumer_id', '')))
            self.business_open = True
            for target in self.policy.get('cycle_targets', []):
                for direction in ('input', 'output'):
                    name = 'cycle:' + target['id'] + ':' + direction
                    topic = target.get('__' + direction + '_topic')
                    if topic:
                        self.transport.subscribe(name, topic, self.capacity)
                        self.observer_ports[name] = (target['id'], direction)
            if self.observer_ports:
                self.observer_stop.clear()
                self.observer_thread = threading.Thread(target=self._observe_cycles, daemon=True)
                self.observer_thread.start()

    def _observe_cycles(self):
        while not self.observer_stop.is_set():
            for name, (target_id, direction) in self.observer_ports.items():
                for _ in range(8):
                    raw = self.transport.read(name)
                    if raw is None:
                        break
                    received = self.clock()
                    try:
                        value = self.transport.decode_observation(raw)
                        self.cycle_windows[target_id].observe(direction, value, received)
                    except (ValueError, KeyError, AttributeError, TypeError):
                        with self.cycle_windows[target_id].lock:
                            self.cycle_windows[target_id].invalid += 1
            self.observer_stop.wait(.001)

    def _close_business(self):
        self.observer_stop.set()
        if self.observer_thread is not None:
            self.observer_thread.join()
            self.observer_thread = None
        for name in self.observer_ports:
            self.transport.unsubscribe(name)
        self.observer_ports.clear()
        for port in self.business_inputs:
            self.transport.unsubscribe('business:' + port)
        for tunnel in self.business_outputs.values():
            self.transport.unpublish(tunnel['topic'])
        self.business_open = False

    def _key(self, value, port):
        value = port if self.config['input_mode'] == 'broadcast' else _field(value, self.config['partition_key'])
        if not self.config.get('processing'):
            return str(value)
        return self.source_ids[self.sources[port]] + (':i:' if type(value) is int else ':s:') + str(value)

    def _processing_begin(self, ident):
        header = self.processing_contexts.get(ident)
        if header is not None:
            header['_processing_started'] = self.clock()
        if header and self.scheduling.get('stateful_handoff') and header.get('state') is not None:
            self.primitive.import_state(header['state'], self._state_context(header))

    def _processing_finish(self, ident, record):
        if record is not None and self.scheduling.get('stateful_handoff'):
            context = self._state_context(self.processing_contexts[ident])
            if self.scheduling.get('state_model') == 'mergeable':
                record['delta'] = self.primitive.export_delta(context)
            else:
                record['state'] = self.primitive.export_state(context)

        if record is not None:
            started = self.processing_contexts.get(ident, {}).get('_processing_started')
            if started is not None:
                record['processing_ms'] = max(0.0, (self.clock() - started) * 1000)

    def _processing_release(self, ident):
        self.processing_contexts.pop(ident, None)

    def apply_merges(self):
        """Run application state hooks on the owner, never in the transport loop."""
        for _ in range(8):
            try:
                item, delta = self.merges.get_nowait()
            except queue.Empty:
                break
            if self.aggregator != self.member or self.clock() >= self.lease_until or self.inflight.get(item['input_id']) is not item:
                self.merged.put_nowait((item, False, None))
                continue
            try:
                ctx = self._state_context(item)
                self.primitive.merge_state(delta, ctx)
                snapshot = self.primitive.export_state(ctx)
                self.merged.put_nowait((item, True, snapshot))
            except Exception:
                self.merged.put_nowait((item, False, None))

    def _settle_merges(self):
        for _ in range(8):
            try:
                item, success, snapshot = self.merged.get_nowait()
            except queue.Empty:
                return
            if self.inflight.get(item['input_id']) is not item:
                continue
            if success:
                self.snapshots[item['key']] = snapshot
            else:
                self.stats['failed'] += 1
                self.faulted_keys.add(item['key'])
                item.pop('winner', None)
            self._settle(item['input_id'])

    def _accept(self, port, raw):
        self.stats['received'] += 1
        try:
            value = self.transport.decode(port, raw, fetch_blobs=False)
            key = self._key(value, port)
        except (ValueError, KeyError, AttributeError, TypeError):
            self.stats['failed'] += 1
            return
        if len(self.queue) + len(self.inflight) + len(self.results) >= self.capacity or key in self.faulted_keys:
            self.stats['dropped'] += 1
            return
        self.sequence += 1
        source = self.sources[port]
        source_id = self.source_ids[source]
        self.source_sequences[source_id] += 1
        self.queue.append(dict(sequence=self.sequence, key=key, port=port, raw=raw,
                               source_id=source_id, source_handle=self.source_handles[source],
                               source_epoch=self.source_epochs[source_id],
                               source_sequence=self.source_sequences[source_id], accepted=self.clock()))
        item = self.queue[-1]
        fields = {k: v for k, v in item.items() if k not in ('raw', 'accepted')}
        item['journal_revision'] = self._journal('accept', [raw], item=fields)

    def _timing(self, member):
        timing = self.timings.get(member)
        if timing is None or timing.incarnation != self.members[member]:
            timing = self.timings[member] = ReplicaTiming(self.members[member])
        return timing

    def _available_candidates(self, candidates, outstanding):
        now = self.clock()
        if self.stage_inflight:
            # Do not deepen the queue behind an abandoned live request. A
            # late valid result still measures health for this incarnation.
            candidates = set(candidates) - {i['member'] for i in self.stage_inflight.values()
                if i.get('retired') and self.members.get(i['member']) == i['instance_id']}
        return {member for member in candidates
                if not self._timing(member).suspect
                or (now >= self._timing(member).retry_after and not outstanding.get(member))}

    def _route_candidates(self, candidates, key, outstanding):
        candidates = self._available_candidates(candidates, outstanding)
        if not candidates:
            return [], False
        now = self.clock()
        # The median is a cold-start prior only. Measured replicas keep their
        # own model, including their own network path and result payload cost.
        measured = sorted(t.processing_ms + t.overhead_ms for t in self.timings.values() if t.samples)
        fallback = measured[len(measured) // 2] if measured else 1.0
        probes = [member for member in candidates if not outstanding.get(member)
                  and self._timing(member).should_probe(now)]
        if probes:
            oldest = min(self._timing(member).last_sent or float('-inf') for member in probes)
            choices = [m for m in probes if (self._timing(m).last_sent or float('-inf')) == oldest]
            return select_instances(key, choices), True
        if self.live_stage:
            # A probe can outlive the temporary live-window pause. Do not use
            # the fast cohort's median to queue another frame behind an
            # unmeasured probe: both frames would block ordered delivery.
            # Keep the original choices if every eligible worker is probing.
            known_or_idle = {m for m in candidates
                             if not outstanding.get(m) or self._timing(m).samples}
            candidates = known_or_idle or candidates
        costs = {member: self._predict(member, now, outstanding.get(member, ()), fallback)
                 for member in candidates}
        minimum = min(costs.values())
        if self.live_stage and all(len(outstanding.get(m, ())) >= 2
                                   for m in candidates if costs[m] == minimum):
            # A cold or interfered replica can stay idle for the entire probe
            # interval while the owner builds a deep serial queue. Accept at
            # most half a service time of prediction error on a healthy idle
            # worker, only when the earliest finish already has two jobs.
            slack = min(self._timing(m).processing_ms for m in candidates if costs[m] == minimum) / 2
            idle = {m for m in candidates if not outstanding.get(m)
                    and not self._timing(m).suspect and self._timing(m).samples
                    and costs[m] <= minimum + slack}
            if idle:
                candidates = idle
                minimum = min(costs[m] for m in idle)
        return select_instances(key, [m for m in candidates if costs[m] == minimum]), False

    def _predict(self, member, now, outstanding, fallback):
        timing = self._timing(member)
        if self.paced and outstanding and timing.last_sample is not None:
            # A prefetched serial queue cannot start its next job before the
            # previous one finished. Subtract the return leg from the receipt.
            floor = timing.last_sample - timing.overhead_ms / 1000
            outstanding = (max(sent, floor) for sent in outstanding)
        return timing.predict(now, outstanding, fallback)

    def _routing_status(self):
        now = self.clock()
        measured = sorted(t.processing_ms + t.overhead_ms for t in self.timings.values() if t.samples)
        fallback = measured[len(measured) // 2] if measured else 1.0
        rows = []
        for member in sorted(self.members):
            timing = self._timing(member)
            outstanding = [item['sent'] for item in self.inflight.values()
                           if member in item['targets'] and member not in item['replies']]
            outstanding.extend(item['sent'] for item in self.stage_inflight.values()
                               if item['member'] == member)
            rows.append(dict(member=member, instance_id=timing.incarnation, samples=timing.samples,
                freshness_standby=member in self.freshness_standby,
                e2e_ms=timing.e2e_ms if timing.samples else None,
                processing_ms=timing.processing_ms if timing.samples else None,
                overhead_ms=timing.overhead_ms if timing.samples else None,
                predicted_completion_ms=self._predict(member, now, outstanding, fallback),
                in_flight=len(outstanding), assigned=timing.assigned, probes=timing.probes,
                timeouts=timing.timeouts, failures=timing.failures,
                suspect=timing.suspect, retry_after_ms=max(0.0, (timing.retry_after-now)*1000),
                last_sample_age_ms=max(0.0, (now - timing.last_sample) * 1000) if timing.samples else None))
        return rows

    def _dispatch(self):
        busy = {item['key'] for item in self.inflight.values()}
        outstanding = {member: [item['sent'] for item in self.inflight.values()
                               if member in item['targets'] and member not in item.get('replies', ())]
                       for member in self.members}
        loads = Counter({member: len(work) for member, work in outstanding.items()})
        pooled = (self.config['input_mode'] == 'partitioned'
                  and self.scheduling.get('routing_mode', 'pool') == 'pool'
                  and not self.scheduling.get('stateful_handoff'))
        for _ in range(len(self.queue)):
            item = self.queue.popleft()
            key = item['key']
            if not self._journal_ready(item.get('journal_revision', 0)):
                self.queue.appendleft(item)
                break
            if key in self.faulted_keys:
                self.stats['dropped'] += 1
                continue
            if key in busy:
                self.queue.append(item)
                continue
            candidates = (self.compute_target,) if self.compute_target else set(self.members) - self.draining
            demand = self.processing is not None and self.processing.on_demand
            if demand:
                available = {m for m, (inst, gen, ticket, expiry) in self.demand.items()
                             if m in candidates and self.members.get(m) == inst and gen == self.generation and expiry > self.clock()
                             and ticket > self.used_tickets.get((m, inst), 0) and not loads[m]}
                if self.scheduling.get('routing_mode', 'pool') == 'affinity':
                    available.intersection_update(select_instances(key, candidates))
                candidates = available
            elif pooled:
                # One executing frame and one prefetched frame hide the aggregator's
                # own inference time without concurrent calls into an instance.
                candidates = [member for member in candidates if loads[member] < 2]
            probe = False
            if pooled:
                targets, probe = self._route_candidates(candidates, key, outstanding)
            else:
                targets = select_instances(key, candidates, self.config['input_mode'] == 'broadcast')
            if not targets:
                if demand and self.scheduling.get('routing_mode') == 'affinity':
                    self.queue.append(item)
                    continue
                self.queue.appendleft(item)
                break
            if not pooled and any(loads[target] for target in targets):
                self.queue.append(item)
                continue
            loads.update(targets)
            ident = (str(item['source_handle']) + ':' + item['source_epoch'] + ':' + str(item['source_sequence'])
                     if 'source_handle' in item else self.incarnation + ':' + str(item['sequence']))
            metadata = dict(kind='work', token=self.policy['token'], input_id=ident,
                aggregator=self.member, aggregator_instance=self.incarnation,
                generation=self.generation, sequence=item['sequence'], key=key, port=item['port'],
                attempt=item.get('attempt', 0))
            if demand:
                target = targets[0]
                metadata['ticket'] = item['ticket'] = self.demand[target][2]
                self.used_tickets[target, self.members[target]] = metadata['ticket']
            if self.scheduling.get('stateful_handoff'):
                metadata['state'] = self.snapshots.get(key)
            item['ahead'] = {target: loads[target] - 1 for target in targets}
            item.update(targets={target:self.members[target] for target in targets},
                        generation=self.generation, input_id=ident, sent=self.clock(), replies=set(), responses=[])
            self.inflight[ident] = item
            busy.add(key)
            raw = pack(metadata, [item['raw']])
            for target in targets:
                outstanding.setdefault(target, []).append(item['sent'])
                timing = self._timing(target)
                timing.assigned += 1
                timing.probes += int(probe)
                timing.last_sent = item['sent']
                self.transport.send(self.work_topic(target, self.members[target]), raw)

    def _state_context(self, header):
        from .replica_state import StateContext
        return StateContext(affinity_key=header['key'], version=header['sequence'],
            epoch=header['generation'], state_format=self.scheduling.get('state_format', ''),
            request_id=header['input_id'], replica_id=self.member, update_id=header['input_id'])

    def _work(self, header, payloads):
        if header.get('kind') == 'stage_query' and not payloads:
            self._stage_query(header)
            return
        if header.get('kind') == 'stage_work':
            self._stage_work(header, payloads)
            return
        if (header.get('kind') != 'work' or header.get('token') != self.policy['token']
                or header.get('aggregator') != self.aggregator
                or self.members.get(self.aggregator) != header.get('aggregator_instance')
                or type(header.get('generation')) is not int or not 0 < header['generation'] <= self.generation
                or self.members.get(self.member) != self.incarnation or len(payloads) != 1
                or not isinstance(header.get('input_id'), str) or not 1 <= len(header['input_id']) <= 128
                or type(header.get('sequence')) is not int or header['sequence'] < 1
                or header.get('port') not in self.business_inputs
                or type(header.get('attempt', 0)) is not int or header.get('attempt', 0) < 0):
            return
        ident = header['input_id']
        work_id = (header.get('aggregator_instance'), header['generation'], ident, header.get('attempt', 0))
        if work_id in self.worker_terminals:
            self.transport.send(self.result_topic(self.member, self.incarnation), self.worker_terminals[work_id])
            return
        if ident in self.processing_pending:
            return
        if work_id in self.handled:
            return
        result = dict(kind='result', token=self.policy['token'], input_id=ident,
                      member=self.member, instance_id=self.incarnation,
                      generation=header['generation'], sequence=header['sequence'], ports=[],
                      attempt=header.get('attempt', 0))
        if 'ticket' in header:
            result['ticket'] = header['ticket']
        encoded = []
        if self.processing is not None:
            try:
                if header['port'] != self.processing.input_port:
                    raise ValueError('unexpected stream input port')
                self.processing_contexts[ident] = header
                if not self.processing.submit(ident, payloads[0], ticket=header.get('ticket')):
                    self.processing_contexts.pop(ident, None)
                    if self.processing.on_demand:
                        self.transport.send(self.result_topic(self.member, self.incarnation),
                            pack(dict(result, kind='unclaimed', ticket=header.get('ticket'))))
                        return
                    raise RuntimeError('stream processing queue is full or closed')
                self._remember(work_id)
                self.processing_pending[ident] = (result, self.clock(), work_id)
                return
            except Exception as error:
                self._remember(work_id)
                result.update(success=False, error=type(error).__name__ + ': ' + str(error))
                terminal = pack(result)
                self._send_terminal(work_id, terminal)
                return
        self._remember(work_id)
        started = self.clock()
        try:
            ctx = StreamContext(ident, header['key'], header['sequence'], header['generation'], self.member,
                                self.endpoint.service_cancelled, self.endpoint.session_id, self.incarnation)
            if self.scheduling.get('stateful_handoff') and header.get('state') is not None:
                self.primitive.import_state(header['state'], self._state_context(header))
            outputs = self.primitive.process_stream(header['port'], self.transport.decode(header['port'], payloads[0]), ctx)
            if isinstance(outputs, PrimitiveResult):
                if not outputs.success:
                    raise ValueError(outputs.message)
                outputs = outputs.data
            if not isinstance(outputs, dict) or not set(outputs) <= set(self.business_outputs):
                raise ValueError('expected a mapping of declared output ports to messages')
            if self.scheduling.get('stateful_handoff'):
                if self.scheduling.get('state_model') == 'mergeable':
                    result['delta'] = self.primitive.export_delta(self._state_context(header))
                else:
                    result['state'] = self.primitive.export_state(self._state_context(header))
            encoded = [self.transport.encode(port, value, header['sequence']) for port, value in outputs.items()]
            elapsed_ms = (self.clock() - started) * 1000
            terminal = pack(dict(result, success=True, ports=list(outputs),
                                 processing_ms=elapsed_ms, execution_ms=elapsed_ms), encoded)
        except Exception as error:
            result.pop('state', None)
            result.pop('delta', None)
            terminal = pack(dict(result, success=False, error=str(error)[:256]))
        self._send_terminal(work_id, terminal)

    def _stage_work(self, header, payloads):
        with self.stage_lock:
            self._stage_work_locked(header, payloads)

    def _stage_work_locked(self, header, payloads):
        """Admit a declared stage invocation without running application code here."""
        declaration = getattr(type(self.primitive), '__r2r_replica_stages__', {}).get(
            self.primitive.params.get('__replica_stage'))
        stage_name = self.primitive.params.get('__replica_stage')
        if (declaration is None or stage_name != header.get('stage')
                or header.get('token') != self.policy['token']
                or header.get('aggregator') != self.aggregator
                or self.members.get(self.aggregator) != header.get('aggregator_instance')
                or type(header.get('generation')) is not int
                or not 0 < header['generation'] <= self.generation
                or self.members.get(self.member) != self.incarnation
                or not isinstance(header.get('input_id'), str) or not header['input_id']
                or type(header.get('sequence')) is not int or header['sequence'] < 1
                or type(header.get('attempt')) is not int or header['attempt'] < 0
                or not isinstance(header.get('frame_id'), str)
                or header.get('inputs') != declaration.get('inputs')
                or len(payloads) != len(declaration.get('inputs') or ())):
            return
        work_id = (header['aggregator_instance'], header['generation'],
                   header['input_id'], header['attempt'])
        cached = self.worker_terminals.get(work_id)
        if cached is not None:
            self.transport.send(self.result_topic(self.member, self.incarnation), cached)
            return
        if work_id in self.handled:
            self._ack_stage(header)
            return
        self._remember(work_id)
        try:
            self.stage_jobs.put_nowait((header, payloads, work_id, self.clock()))
            self._ack_stage(header)
        except queue.Full:
            # No terminal response means the aggregator may safely retry this
            # idempotent, side-effect-free stage invocation on another worker.
            self.handled.pop(work_id, None)

    def _ack_stage(self, header):
        ack = {key: header[key] for key in ('input_id', 'frame_id', 'generation', 'sequence', 'attempt')}
        ack.update(kind='stage_ack', token=self.policy['token'], member=self.member, instance_id=self.incarnation)
        self.transport.send(self.result_topic(self.member, self.incarnation), pack(ack))

    def _stage_query(self, header):
        if (header.get('token') != self.policy['token']
                or header.get('aggregator') != self.aggregator
                or header.get('aggregator_instance') != self.members.get(self.aggregator)
                or type(header.get('generation')) is not int or not 0 < header['generation'] <= self.generation
                or type(header.get('attempt')) is not int or header['attempt'] < 0
                or type(header.get('sequence')) is not int or header['sequence'] < 1
                or not isinstance(header.get('input_id'), str)
                or not isinstance(header.get('frame_id'), str)):
            return
        work_id = (header['aggregator_instance'], header.get('generation'),
                   header.get('input_id'), header.get('attempt'))
        terminal = self.worker_terminals.get(work_id)
        if terminal is not None:
            self.transport.send(self.result_topic(self.member, self.incarnation), terminal)
        elif work_id in self.handled:
            self._ack_stage(header)

    def run_stage_jobs(self, limit=8):
        """Execute admitted stage methods on the Worker owner thread."""
        completed = 0
        for _ in range(limit):
            try:
                header, payloads, work_id, received = self.stage_jobs.get_nowait()
            except queue.Empty:
                break
            stage_name = header['stage']
            declaration = getattr(type(self.primitive), '__r2r_replica_stages__', {})[stage_name]
            inputs = declaration.get('inputs') or ()
            outputs = declaration.get('outputs') or ()
            try:
                started = self.clock()
                values = {name: self.transport.decode(name, payload)
                          for name, payload in zip(inputs, payloads)}
                result = getattr(self.primitive, stage_name)(**values)
                from .replica_stage_runtime import normalize_stage_results
                normalized = normalize_stage_results(
                    result, outputs, declaration['cardinality'])
                if normalized is None:
                    header_out = dict(kind='stage_result', token=self.policy['token'],
                        input_id=header['input_id'], frame_id=header['frame_id'],
                        member=self.member, instance_id=self.incarnation,
                        generation=header['generation'], sequence=header['sequence'],
                        attempt=header['attempt'], success=True, cardinality='zero_or_one',
                        result_count=0, output_names=list(outputs), processing_ms=(self.clock()-started)*1000)
                    encoded = []
                else:
                    encoded = []
                    for result_row in normalized:
                        encoded.extend(self.transport.encode(name, result_row[name], header['sequence'])
                                       for name in outputs)
                    header_out = dict(kind='stage_result', token=self.policy['token'],
                        input_id=header['input_id'], frame_id=header['frame_id'],
                        member=self.member, instance_id=self.incarnation,
                        generation=header['generation'], sequence=header['sequence'],
                        attempt=header['attempt'], success=True,
                        cardinality=declaration['cardinality'], result_count=len(normalized),
                        output_names=list(outputs), processing_ms=(self.clock()-started)*1000)
                header_out['residence_ms'] = (self.clock() - received) * 1000
                terminal = pack(header_out, encoded)
            except Exception as error:
                terminal = pack(dict(kind='stage_result', token=self.policy['token'],
                    input_id=header['input_id'], frame_id=header['frame_id'],
                    member=self.member, instance_id=self.incarnation,
                    generation=header['generation'], sequence=header['sequence'],
                    attempt=header['attempt'], success=False,
                    error=(type(error).__name__ + ': ' + str(error))[:256]))
            with self.stage_lock:
                self._send_terminal(work_id, terminal)
            completed += 1
        return completed

    def submit_stage(self, stage_name, frame_id, sources, *, target=None):
        with self.stage_lock:
            return self._submit_stage_locked(stage_name, frame_id, sources, target=target)

    def _submit_stage_locked(self, stage_name, frame_id, sources, *, target=None):
        """Queue one joined frame for a remote stage replica."""
        if self.aggregator != self.member or self.committed_generation != self.generation:
            raise RuntimeError('this Worker is not the committed stage aggregator')
        declaration = getattr(type(self.primitive), '__r2r_replica_stages__', {}).get(stage_name)
        if declaration is None:
            raise ValueError('undeclared replica stage: ' + str(stage_name))
        names = tuple(declaration.get('inputs') or ())
        outputs = tuple(declaration.get('outputs') or ())
        if set(sources) != set(names):
            raise ValueError('stage source names do not match its declaration')
        if len(self.stage_queue) + len(self.stage_inflight) >= self.capacity:
            return None
        encoded = [self.transport.encode(name, sources[name], self.sequence + 1, output=False) for name in names]
        future = Future()
        self.sequence += 1
        sequence = self.sequence
        ident = self.incarnation + ':stage:' + str(sequence)
        self.stage_futures[ident] = future
        future.add_done_callback(lambda completed, job_id=ident:
                                 self._cancel_stage(job_id) if completed.cancelled() else None)
        self.stats['received'] += 1
        self.stage_queue.append(dict(stage=stage_name, frame_id=str(frame_id), sources=dict(sources),
            encoded=encoded, names=names, outputs=outputs, sequence=sequence, input_id=ident,
            attempt=0, queued=self.clock(), target=target))
        return future

    def retire_stage(self, future):
        """Detach replaceable work without treating a slow reply as a failure."""
        with self.stage_lock:
            if future.done():
                return False
            ident = next((k for k, f in self.stage_futures.items() if f is future), None)
            if ident is None:
                return False
            item = self.stage_inflight.get(ident)
            if item is None:
                # Not dispatched (or awaiting retry): ordinary cancellation.
                return future.cancel()
            item['retired'] = True
            return True

    def _cancel_stage(self, ident):
        with self.stage_lock:
            self.stage_queue = deque(item for item in self.stage_queue
                                     if item['input_id'] != ident)
            self.stage_inflight.pop(ident, None)
            self.stage_futures.pop(ident, None)

    def _dispatch_stages(self):
        with self.stage_lock:
            self._dispatch_stages_locked()

    def _dispatch_stages_locked(self):
        if self.aggregator != self.member or self.committed_generation != self.generation:
            return
        for _ in range(len(self.stage_queue)):
            item = self.stage_queue.popleft()
            candidates = set(self.members) - {self.member} - self.draining
            if not candidates:
                from .replica_stage_runtime import StageReplicaUnavailable
                future = self.stage_futures.pop(item['input_id'], None)
                if future is not None and not future.done():
                    future.set_exception(StageReplicaUnavailable('remote stage capacity disappeared'))
                continue
            outstanding = {member: [entry['sent'] for entry in self.stage_inflight.values()
                                    if entry['member'] == member] for member in candidates}
            unacknowledged = Counter(entry['member'] for entry in self.stage_inflight.values()
                                     if not entry.get('admitted'))
            if item.get('target') in candidates and unacknowledged[item['target']] >= 2:
                self.stage_queue.append(item)
                continue
            candidates = {member for member in candidates if unacknowledged[member] < 2}
            if not candidates:
                self.stage_queue.append(item)
                continue
            candidates = self._available_candidates(candidates, outstanding)
            if not candidates:
                from .replica_stage_runtime import StageReplicaUnavailable
                future = self.stage_futures.pop(item['input_id'], None)
                if future is not None and not future.done():
                    future.set_exception(StageReplicaUnavailable('remote stage replicas are recovering'))
                continue
            target = item.get('target')
            targets = [target] if target in candidates else self._route_candidates(candidates, item['frame_id'], outstanding)[0]
            if not targets:
                self.stage_queue.appendleft(item)
                break
            member = targets[0]
            header = dict(kind='stage_work', token=self.policy['token'], stage=item['stage'],
                input_id=item['input_id'], frame_id=item['frame_id'], aggregator=self.member,
                aggregator_instance=self.incarnation, generation=self.generation,
                sequence=item['sequence'], attempt=item['attempt'], inputs=list(item['names']))
            item.update(member=member, instance_id=self.members[member], generation=self.generation,
                        sent=self.clock())
            item.update(header=header, admitted=False, last_transmit=item['sent'])
            self.stage_inflight[item['input_id']] = item
            timing = self._timing(member)
            timing.assigned += 1
            timing.last_sent = item['sent']
            hard_timeout = self.config.get('frame_timeout_ms', 5000) / 1000
            item['deadline'] = item['sent'] + hard_timeout
            self.transport.send(self.work_topic(member, self.members[member]), pack(header, item['encoded']))

    def _stage_ack(self, header):
        item = self.stage_inflight.get(header.get('input_id'))
        if (item is not None and header.get('token') == self.policy['token']
                and all(type(header.get(key)) is int for key in ('generation', 'attempt', 'sequence'))
                and self.members.get(item['member']) == item['instance_id']
                and all(header.get(key) == item[key] for key in
                        ('member', 'instance_id', 'generation', 'attempt', 'sequence', 'frame_id'))):
            item['admitted'] = True

    def _refresh_stage_delivery(self):
        now = self.clock()
        sent = set()
        for item in self.stage_inflight.values():
            member = item['member']
            if (item.get('retired') or member in sent or self.members.get(member) != item['instance_id']
                    or now - item.get('last_transmit', item['sent']) < 1):
                continue
            header = item.get('header')
            if header is None:
                continue
            if item.get('admitted'):
                raw = pack(dict(header, kind='stage_query'))
            else:
                raw = pack(header, item['encoded'])
            self.transport.send(self.work_topic(member, item['instance_id']), raw)
            item['last_transmit'] = now
            sent.add(member)

    def _expire_stages(self):
        with self.stage_lock:
            now = self.clock()
            hard_timeout = self.config.get('frame_timeout_ms', 5000) / 1000
            failed = set()
            outstanding = {}
            for item in self.stage_inflight.values():
                member = item['member']
                outstanding.setdefault(member, []).append(item)
                if (self.members.get(member) != item['instance_id']
                        or now >= item.get('deadline', item['sent'] + hard_timeout)):
                    failed.add(member)
            for member, items in outstanding.items():
                if member in failed:
                    continue
                timing = self._timing(member)
                if not timing.samples:
                    continue
                # Queued work is healthy while this serial Worker completes
                # frames. Detect loss of progress without expiring its backlog.
                since = max(timing.last_sample, min(item['sent'] for item in items))
                # Reassign after a sustained no-progress interval, not after a
                # single slow sample. A 2.5x budget tolerates transient jitter
                # while avoiding the long stalls caused by multiplying a noisy
                # round-trip EWMA by four.
                budget = min(hard_timeout, max(1.0, 2.5 * (timing.processing_ms + timing.overhead_ms) / 1000))
                if now - since >= budget:
                    failed.add(member)
            for member in failed:
                if any(item['member'] == member and self.members.get(member) == item['instance_id']
                       for item in self.stage_inflight.values()):
                    timing = self._timing(member)
                    timing.suspect = True
                    timing.retry_after = now + 5.0
            # Release the entire stalled replica queue together. Retries keep
            # frame identity but use a new attempt fence and a fresh target.
            for ident, item in list(self.stage_inflight.items()):
                if item['member'] not in failed:
                    continue
                if self.members.get(item['member']) == item['instance_id']:
                    timing = self._timing(item['member'])
                    timing.timeouts += 1
                    timing.timeout_floor_ms = max(timing.timeout_floor_ms, (now-item['sent'])*1000)
                self.stage_inflight.pop(ident)
                if item.get('retired'):
                    # Retain normal timeout/suspect accounting but never retry
                    # a frame the consumer has explicitly superseded.
                    future = self.stage_futures.pop(ident, None)
                    if future is not None:
                        future.cancel()
                    continue
                item['attempt'] += 1
                item['queued'] = now
                item.pop('target', None)
                self.stage_queue.append(item)
                self.stats['retried'] += 1

    def _stage_result(self, header, payloads):
        with self.stage_lock:
            self._stage_result_locked(header, payloads)

    def _stage_result_locked(self, header, payloads):
        ident = header.get('input_id')
        item = self.stage_inflight.get(ident)
        if (item is None or header.get('token') != self.policy['token']
                or self.members.get(item['member']) != item['instance_id']
                or header.get('member') != item['member']
                or header.get('instance_id') != item['instance_id']
                or header.get('generation') != item['generation']
                or header.get('attempt') != item['attempt']
                or header.get('frame_id') != item['frame_id']
                or type(header.get('sequence')) is not int or header['sequence'] != item['sequence']
                or type(header.get('generation')) is not int
                or type(header.get('attempt')) is not int):
            self.stats['duplicates'] += 1
            return
        if header.get('success') is not True:
            self.stage_inflight.pop(ident, None)
            future = self.stage_futures.pop(ident, None)
            if future is not None and not future.done():
                future.set_exception(RuntimeError(header.get('error', 'remote stage failed')))
            self.stats['failed'] += 1
            return
        names = item['outputs']
        cardinality = header.get('cardinality')
        count = header.get('result_count')
        if (header.get('output_names') != list(names) or type(count) is not int or count < 0
                or len(payloads) != count * len(names)
                or cardinality != getattr(type(self.primitive), '__r2r_replica_stages__')[item['stage']]['cardinality']
                or (cardinality == 'one_to_one' and count != 1)
                or (cardinality == 'zero_or_one' and count > 1)):
            future = self.stage_futures.pop(ident, None)
            self.stage_inflight.pop(ident, None)
            if future and not future.done():
                future.set_exception(ValueError('invalid remote stage result contract'))
            return
        from .replica_stage_runtime import StageCompletion
        timing = self._timing(item['member'])
        timing.observe(self.clock(), (self.clock() - item['sent']) * 1000,
                       header.get('residence_ms', (self.clock() - item['sent']) * 1000),
                       header.get('processing_ms'), 0)
        rows = []
        offset = 0
        for _ in range(count):
            row = {}
            for name in names:
                row[name] = self.transport.decode(name, payloads[offset], output=True)
                offset += 1
            rows.append(row)
        results = ({f"{item['frame_id']}:{index}": row for index, row in enumerate(rows)}
                   if cardinality == 'one_to_many' else (rows[0] if rows else {}))
        work_ms = header.get('processing_ms')
        if type(work_ms) in (float, int) and 0 < work_ms < 3600000:
            self.execution_ms = work_ms if not self.execution_ms else .8*self.execution_ms + .2*work_ms
        now = self.clock()
        if not self.paced:
            self._record_output(now)
        completion = StageCompletion(item['frame_id'], item['sources'], results, item['sequence'])
        self.stage_inflight.pop(ident, None)
        future = self.stage_futures.pop(ident, None)
        if future is not None and not future.done():
            future.set_result(completion)
        self.stats['completed'] += 1

    def _send_terminal(self, work_id, terminal):
        self.worker_terminals[work_id] = terminal
        while len(self.worker_terminals) > self.capacity * 2:
            self.worker_terminals.popitem(last=False)
        self.transport.send(self.result_topic(self.member, self.incarnation), terminal)

    def _remember(self, ident):
        self.handled[ident] = None
        while len(self.handled) > self.capacity * 2:
            self.handled.popitem(last=False)

    def _processing_results(self):
        if self.processing is None:
            return False
        worked = False
        for _ in range(8):
            record = self.processing.take_result()
            if record is None:
                break
            worked = True
            self.processing_contexts.pop(record['input_id'], None)
            pending = self.processing_pending.pop(record.get('input_id'), None)
            if pending is None:
                self.stats['duplicates'] += 1
                continue
            result, started, work_id = pending
            try:
                encoded = []
                if record['kind'] == 'output':
                    port = record['port']
                    if port not in self.business_outputs:
                        raise ValueError('undeclared stream output port')
                    result['ports'] = [port]
                    encoded.append(record['value'])
                elif record['kind'] == 'batch':
                    port = record['port']
                    if port not in self.business_outputs:
                        raise ValueError('undeclared stream output port')
                    result['ports'] = [port] * len(record['values'])
                    encoded.extend(record['values'])
                elif record['kind'] == 'failure':
                    raise RuntimeError(record['reason'])
                elif record['kind'] != 'skip':
                    raise ValueError('invalid stream terminal record')
                result.update(success=True, execution_ms=(self.clock() - started) * 1000,
                              processing_ms=record.get('processing_ms'), skipped=record['kind'] == 'skip')
                if record['kind'] == 'skip':
                    result['skip_reason'] = record['reason']
                if 'state' in record:
                    result['state'] = record['state']
                if 'delta' in record:
                    result['delta'] = record['delta']
            except Exception as error:
                result.update(success=False, error=type(error).__name__ + ': ' + str(error), ports=[])
                encoded = []
            try:
                terminal = pack(result, encoded)
            except (TypeError, ValueError) as error:
                result.update(success=False, error='result exceeds transport budget: ' + str(error), ports=[])
                result.pop('state', None)
                result.pop('delta', None)
                terminal = pack(result)
            self._send_terminal(work_id, terminal)
        return worked

    def _result(self, header, payloads):
        if header.get('kind') not in ('result', 'unclaimed') or header.get('token') != self.policy['token']:
            return
        item = self.inflight.get(header.get('input_id'))
        if item is None:
            self.stats['duplicates'] += 1
            return
        member = header.get('member')
        if (member not in item['targets'] or header.get('sequence') != item['sequence']
                or item['targets'][member] != header.get('instance_id')
                or item['generation'] != header.get('generation') or member in item['replies']
                or header.get('attempt', 0) != item.get('attempt', 0)
                or ('ticket' in item and (type(header.get('ticket')) is not int or header['ticket'] != item['ticket']))):
            self.stats['duplicates'] += 1
            return
        if header['kind'] == 'unclaimed':
            if (self.processing and self.processing.on_demand and not payloads
                    and type(header.get('ticket')) is int and header['ticket'] == item.get('ticket')):
                self.inflight.pop(item['input_id'])
                self.queue.appendleft(item)
            return
        ports = header.get('ports', [])
        if (not isinstance(ports, list) or any(not isinstance(port, str) for port in ports)
                or len(ports) != len(payloads) or not set(ports) <= set(self.business_outputs)):
            self.stats['failed'] += 1
            return
        if self.processing is not None:
            success, skipped = header.get('success'), header.get('skipped', False)
            if (type(success) is not bool or type(skipped) is not bool or
                    (not success and ports) or (skipped and (ports or self.processing.model == 'one_to_one')) or
                    (success and not skipped and not (1 <= len(ports) <=
                     (self.processing.max_outputs if self.processing.model == 'one_to_many' else 1)))):
                self.stats['failed'] += 1
                return
        if self.members.get(member) == header.get('instance_id'):
            timing = self._timing(member)
            if not header.get('success'):
                timing.failures += 1
            elif not item.get('attempt', 0):
                timing.observe(self.clock(), (self.clock() - item['sent']) * 1000,
                               header.get('execution_ms'), header.get('processing_ms'),
                               item.get('ahead', {}).get(member, 0))
        work_ms = header.get('execution_ms')
        if isinstance(work_ms, (float, int)) and 0 < work_ms < 3600000:
            self.execution_ms = work_ms if not self.execution_ms else .8*self.execution_ms + .2*work_ms
        item['replies'].add(member)
        if not header.get('success'):
            self.stats['failed'] += 1
            if self.scheduling.get('stateful_handoff'):
                self.faulted_keys.add(item['key'])
        elif 'winner' not in item:
            item['winner'] = (header, payloads)
        if header.get('success'):
            item['responses'].append((member, header, payloads))
        if self.scheduling.get('stateful_handoff') and header.get('success'):
            if self.scheduling.get('state_model') == 'mergeable':
                if self.processing:
                    item['merging'] = True
                    self.merges.put_nowait((item, header['delta']))
                    return
                ctx = self._state_context(item)
                self.primitive.merge_state(header['delta'], ctx)
                self.snapshots[item['key']] = self.primitive.export_state(ctx)
            else:
                self.snapshots[item['key']] = header['state']
        if len(item['replies']) == len(item['targets']):
            self._settle(header['input_id'])

    def _retry_allowed(self, item):
        # A retry contract covers external effects as well as deterministic computation.
        return (self.processing is not None and self.config.get('retry_safe', False)
                and self.config['input_mode'] == 'partitioned'
                and (not self.scheduling.get('stateful_handoff') or
                     (self.scheduling.get('state_model') == 'partitioned' and item['key'] in self.snapshots)))

    def _retry(self, ident):
        item = self.inflight[ident]
        for member, incarnation in item['targets'].items():
            if member not in item['replies'] and self.members.get(member) == incarnation:
                timing = self._timing(member)
                timing.timeouts += 1
                timing.timeout_floor_ms = max(timing.timeout_floor_ms, (self.clock() - item['sent']) * 1000)
        if not self._retry_allowed(item) or item.get('attempt', 0) >= 2:
            self._settle(ident, timeout=True)
            return
        self.inflight.pop(ident)
        item['attempt'] = item.get('attempt', 0) + 1
        item.pop('winner', None)
        item.pop('ticket', None)
        self.queue.appendleft(item)
        self.stats['retried'] += 1

    def _settle(self, ident, timeout=False):
        item = self.inflight.pop(ident)
        if self.config['input_mode'] == 'broadcast' and (timeout or len(item['responses']) != len(item['targets'])):
            item.pop('winner', None)
        if self.config['input_mode'] == 'broadcast' and not timeout and len(item['responses']) == len(item['targets']):
            decoded = []
            for member, header, payloads in sorted(item['responses'], key=lambda result: result[0]):
                decoded.append(dict(member=member, outputs={port:self.transport.decode(port, raw)
                    for port, raw in zip(header['ports'], payloads)}))
            context = StreamContext(item['input_id'], item['key'], item['sequence'],
                                    item['generation'], self.member, lambda: False, self.endpoint.session_id, self.incarnation)
            try:
                outputs = self.primitive.aggregate_stream_results(decoded, context)
                if not isinstance(outputs, dict) or not set(outputs) <= set(self.business_outputs):
                    raise ValueError('aggregate_stream_results returned undeclared ports')
                ports = list(outputs)
                item['winner'] = (dict(ports=ports), [self.transport.encode(port, outputs[port], item['sequence'])
                                                       for port in ports])
            except Exception:
                self.stats['failed'] += 1
                item.pop('winner', None)
        if timeout:
            self.stats['dropped'] += 1
            if self.scheduling.get('stateful_handoff'):
                self.faulted_keys.add(item['key'])
        winner = item.get('winner')
        terminal = pack(winner[0], winner[1]) if winner else pack({})
        item['journal_revision'] = self._journal('settle', [terminal], sequence=item['sequence'])
        if self.config['output_mode'] == 'ordered' or not self._journal_ready(item['journal_revision']):
            self.results[item['sequence']] = item
        else:
            self._emit(item)

    def _emit(self, item):
        winner = item.get('winner')
        if winner is None or item['sequence'] <= self.latest.get(item['key'], 0):
            self._journal('emit', sequence=item['sequence'])
            return
        header, payloads = winner
        if header.get('skipped'):
            self.stats['skipped'] += 1
            self.latest[item['key']] = item['sequence']
            self.latest.move_to_end(item['key'])
            while len(self.latest) > self.capacity * 2:
                self.latest.popitem(last=False)
            self._journal('emit', sequence=item['sequence'])
            return
        for port, raw in zip(header['ports'], payloads):
            tunnel = self.business_outputs[port]
            self.transport.send(tunnel['topic'], raw, tunnel.get('__expected_consumers', ()))
        self.latest[item['key']] = item['sequence']
        self.latest.move_to_end(item['key'])
        while len(self.latest) > self.capacity * 2:
            self.latest.popitem(last=False)
        now = self.clock()
        self._record_output(now)
        self.stats['completed'] += 1
        self._journal('emit', sequence=item['sequence'])
        accepted = item.get('accepted')
        if accepted is not None:
            elapsed_ms = max(0.0, (self.clock() - accepted) * 1000.0)
            self.cycle_samples += 1
            for target_id, window in self.cycle_windows.items():
                if 'input' not in window.target:
                    window.record_latency(elapsed_ms)
            # An EWMA follows the current path cost without retaining payloads
            # or exposing a second clock to the coordinator.
            self.cycle_period_ms = elapsed_ms if self.cycle_samples == 1 else (
                self.cycle_period_ms * 0.8 + elapsed_ms * 0.2)

    def _record_output(self, now):
        if self.last_output is not None:
            interval = max(0, (now - self.last_output) * 1000)
            self.output_interval_ms = interval if not self.output_interval_ms else .8*self.output_interval_ms + .2*interval
        self.last_output = now

    def _ordered_output_interval(self):
        if self.compute_target or self.config['input_mode'] != 'partitioned':
            return 0.0
        rates = [1000 / timing.processing_ms for member, timing in self.timings.items()
                 if member in self.members and member not in self.draining
                 and member not in self.freshness_standby and timing.samples and not timing.suspect and timing.processing_ms > 0]
        return 1000 / sum(rates) if len(rates) > 1 else 0.0

    def _live_standby(self, measured):
        # In an ordered stream the slowest admitted computation sets a lower
        # bound on frame age. Retain at least 90% of estimated capacity when
        # entering standby; use a separate exit threshold to avoid flapping.
        if self.compute_target or len(measured) < 2 or any(t.samples < 3 for t in measured.values()):
            return set()
        by_latency = sorted(measured, key=lambda m: measured[m].processing_ms + measured[m].overhead_ms)
        total = sum(1 / t.processing_ms for t in measured.values())
        slowest = measured[by_latency[-1]]
        full_age = slowest.processing_ms + slowest.overhead_ms
        rate = 0.0
        for i, member in enumerate(by_latency[:-1], 1):
            t = measured[member]
            rate += 1 / t.processing_ms
            standby = set(by_latency[i:])
            retained = .88 if standby == self.freshness_standby else .90
            if rate >= retained * total and t.processing_ms + t.overhead_ms <= .75 * full_age:
                return standby
        return set()

    def live_stage_window(self, capacity):
        """Select live compute members and bound their ordered queue together."""
        with self.stage_lock:
            members = set(self.members) - self.draining
            measured = {m: t for m, t in self.timings.items() if m in members
                        and t.samples and not t.suspect and t.processing_ms > 0}
            previous = self.freshness_standby
            self.freshness_standby = self._live_standby(measured)
            active = [t for m, t in measured.items() if m not in self.freshness_standby]
            if not active or len(members) < 2:
                return min(capacity, max(1, len(members)))
            # Keep one slow round trip of useful work, plus a fraction of one
            # output interval for dispatch jitter, not an extra full frame.
            duration = max(t.processing_ms + t.overhead_ms for t in active)
            rate = sum(1 / t.processing_ms for t in active)
            if self.live_stage:
                # Give a joining replica one probe before committing more
                # old-cohort work behind it. Never wait past one old interval.
                now = self.clock()
                for member in members - measured.keys():
                    timing = self.timings.get(member)
                    if (timing and not timing.samples and not timing.suspect
                            and timing.last_sent is not None and now - timing.last_sent < .001 / rate):
                        return 0
                if self.freshness_standby != previous:
                    self.live_settle_until = now + 8 * duration / 1000 if self.freshness_standby else 0.0
                # Taper the temporary handover buffer over eight slow rounds.
                duration += min(duration / 2, max(0, self.live_settle_until - now) * 1000 / 16)
            frames = duration * rate
            return min(capacity, max(len(members - self.freshness_standby), math.ceil(frames + .25)))

    def delivery_delay(self, ready):
        # Retain a small cushion for service-time jitter. A growing ready
        # prefix spends that cushion without releasing a whole burst at once.
        if self.last_delivery is None:
            return 0.0
        interval = self._ordered_output_interval() / 1000
        reserve = 1 if self.live_stage else 3
        scale = 1 + max(-.08, min(.08, (reserve - ready) * .025))
        return max(0.0, self.last_delivery + interval * scale - self.clock())

    def _credit(self, member, header):
        ticket = header.get('ticket')
        if (header.get('token') == self.policy['token'] and member in self.members
                and header.get('instance_id') == self.members[member] and header.get('generation') == self.generation
                and type(ticket) is int and ticket >= 0):
            self.demand[member] = (self.members[member], self.generation, ticket, self.clock() + 1)

    def _advertise_read(self):
        if not self.processing or not self.processing.on_demand:
            return
        ticket = self.processing.waiting
        credit = (self.generation, ticket)
        if credit != self.last_credit or (ticket and self.clock() >= self.credit_renewal):
            self.last_credit, self.credit_renewal = credit, self.clock() + .25
            header = dict(kind='read', ticket=ticket, instance_id=self.incarnation,
                          token=self.policy['token'], generation=self.generation)
            if self.aggregator == self.member:
                self._credit(self.member, header)
            else:
                self.transport.send(self.result_topic(self.member, self.incarnation), pack(header))

    def poll(self):
        if self.stage_mode:
            with self.stage_lock:
                return self._poll()
        return self._poll()

    def _poll(self):
        if self.clock() >= self.lease_until:
            if self.business_open:
                self._close_business()
            return False
        self._sync_journal()
        self._advertise_read()
        worked = self._processing_results()
        raw = self.transport.read('replica:work')
        if raw is not None:
            self._work(*unpack(raw))
            worked = True
        if self.aggregator != self.member:
            return worked
        self._settle_merges()
        for member in sorted(self.result_members):
            for _ in range(8):
                raw = self.transport.read('result:' + member)
                if raw is None:
                    break
                header, payloads = unpack(raw)
                if header.get('kind') == 'read' and not payloads:
                    self._credit(member, header)
                elif header.get('kind') == 'stage_ack' and header.get('member') == member and not payloads:
                    self._stage_ack(header)
                elif header.get('kind') == 'stage_result' and header.get('member') == member:
                    self._stage_result(header, payloads)
                elif header.get('member') == member:
                    self._result(header, payloads)
                worked = True
        timeout = self.config.get('frame_timeout_ms', 5000) / 1000
        for ident, item in list(self.inflight.items()):
            if not item.get('merging') and self.clock() - item['sent'] >= timeout:
                self._retry(ident)
        if not self.stage_mode:
            for port in self.business_inputs:
                for _ in range(8):
                    if self.paced and len(self.queue) + len(self.inflight) + len(self.results) >= self.capacity:
                        break
                    raw = self.transport.read('business:' + port)
                    if raw is None:
                        break
                    self._accept(port, raw)
                    worked = True
        if self.committed_generation == self.generation:
            if not self.stage_mode:
                self._dispatch()
            self._dispatch_stages()
        self._expire_stages()
        if self.stage_mode:
            self._refresh_stage_delivery()
        if not self.stage_mode and self.config['output_mode'] == 'ordered':
            # Missing frames expire explicitly; they never trigger a retransmission.
            pending = {item['sequence'] for item in self.queue} | {item['sequence'] for item in self.inflight.values()}
            while self.committed < self.sequence and self.committed + 1 not in pending:
                candidate = self.results.get(self.committed + 1)
                if candidate is not None and not self._journal_ready(candidate.get('journal_revision', 0)):
                    break
                winner = candidate and candidate.get('winner')
                if self.paced and winner and not winner[0].get('skipped'):
                    ready = 1
                    while ready < 7 and self.committed + ready + 1 in self.results:
                        ready += 1
                    if self.delivery_delay(ready):
                        break
                    self.last_delivery = self.clock()
                self.committed += 1
                item = self.results.pop(self.committed, None)
                if item is not None:
                    self._emit(item)
        if not self.stage_mode and self.config['output_mode'] != 'ordered':
            for sequence, item in list(self.results.items()):
                if self._journal_ready(item.get('journal_revision', 0)):
                    self.results.pop(sequence)
                    self._emit(item)
        if self.committed_generation == self.generation and self.drained_generation < self.generation:
            if (not any(item.get('generation', self.generation) != self.generation for item in self.queue)
                    and all(item['generation'] == self.generation for item in self.inflight.values())
                    and all(item['generation'] == self.generation for item in self.results.values())
                    and not any(set(item['targets']) & self.draining for item in self.inflight.values())
                    and not self.stage_queue
                    and all(item['generation'] == self.generation and item['member'] not in self.draining
                            for item in self.stage_inflight.values())
                    and self._journal_ready(self.journal.revision if self.journal else 0)):
                self.drained_generation = self.generation
        return worked

    def _routing_policy(self):
        if self.compute_target:
            return 'fixed'
        if self.config['input_mode'] == 'broadcast':
            return 'broadcast'
        if self.scheduling.get('routing_mode') == 'affinity':
            return 'affinity'
        if self.scheduling.get('stateful_handoff'):
            return 'stateful'
        return 'predicted_completion'

    def status(self):
        with self.stage_lock:
            return self._status()

    def _status(self):
        return dict(self.stats, generation=self.generation, committed_generation=self.committed_generation,
                    aggregator=self.aggregator, drained_generation=self.drained_generation,
                    draining=sorted(self.draining), execution_ms=self.execution_ms,
                    journal_revision=self.journal.revision if self.journal else 0,
                    recovery_peer=self.recovery_peer, recovery_revision=self.peer_revision,
                    recovery_peer_seeded=self.peer_seeded,
                    protocol=2 if self.processing is not None or self.stage_mode else 1,
                    pending=len(self.queue) + len(self.inflight) + len(self.results) + len(self.stage_queue) + len(self.stage_inflight), faulted_keys=len(self.faulted_keys),
                    cycle_samples=self.cycle_samples, cycle_period_ms=self.cycle_period_ms,
                    output_interval_ms=self.output_interval_ms,
                    cycle_targets=[window.status() for window in self.cycle_windows.values()],
                    routing_policy=self._routing_policy(),
                    routing_members=self._routing_status() if self.aggregator == self.member else [])

    def submit_local_stage(self, method, ready):
        from concurrent.futures import ThreadPoolExecutor
        if self.stage_executor is None:
            self.stage_executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix='r2r-stage-compute')
        return self.stage_executor.submit(method, ready)

    def close(self):
        if self.stage_executor is not None:
            self.stage_executor.shutdown(wait=True, cancel_futures=True)
            self.stage_executor = None
        with self.stage_lock:
            for future in list(self.stage_futures.values()):
                future.cancel()
            self.stage_queue.clear()
            self.stage_inflight.clear()
        self._close_business()
        if self.processing is not None:
            self.processing.close()
            self.endpoint._stream_processing = None
        self.transport.close()
        if self.journal_seed is not None:
            self.journal_seed.close()
            self.journal_seed = None
        if self.journal is not None:
            self.journal.close()
