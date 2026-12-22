"""Opt-in managed topic endpoints with bounded history and explicit loss accounting."""
import collections
import copy
import hashlib
import threading
import time

from r2r.ros_contracts import QoS
from .ledger import ProtocolError, encode


class TopicHistory:
    def __init__(self, qos, *, max_messages=256, max_bytes=64*1024*1024, clock=time.monotonic_ns):
        self.qos = QoS.parse(qos)
        self.max_messages, self.max_bytes = max_messages, max_bytes
        self.clock = clock
        self.lock = threading.RLock()
        self.changed = threading.Condition(self.lock)
        self.records = collections.deque()
        self.readers = {}
        self.bytes = 0
        self.sequence = 0
        self.last_received = 0
        self.deadline_missed = 0
        self.expired = 0
        self.lost = 0
        self._last_deadline_period = 0

    def _prune(self):
        now = self.clock()
        retained = collections.deque()
        for record in self.records:
            if record['expires_at'] and now >= record['expires_at']:
                self.bytes -= record['bytes']
                self.expired += 1
            else:
                retained.append(record)
        self.records = retained
        for reader_id, reader in list(self.readers.items()):
            if now-reader['last_seen'] > 60_000_000_000:
                del self.readers[reader_id]
        if self.last_received and self.qos.deadline_ns:
            elapsed = max(0, (now-self.last_received)//self.qos.deadline_ns)
            if elapsed > self._last_deadline_period:
                self.deadline_missed += elapsed-self._last_deadline_period
                self._last_deadline_period = elapsed

    def open(self, ident, requested):
        failures = self.qos.compatible_with(requested)
        if failures:
            raise ProtocolError('INCOMPATIBLE_QOS', ', '.join(failures))
        with self.lock:
            self._prune()
            if ident not in self.readers and len(self.readers) >= 1024:
                raise ProtocolError('OVERLOADED', 'reader limit reached')
            qos = QoS.parse(requested)
            cursor = (self.records[0]['sequence']-1 if self.records and qos.durability == 'transient_local'
                      else self.sequence)
            self.readers[ident] = dict(cursor=cursor, last_seen=self.clock(), gap=False)
            return dict(cursor=cursor, offered=self.qos.to_dict())

    def keepalive(self, ident):
        with self.lock:
            self._prune()
            if ident not in self.readers:
                raise ProtocolError('UNKNOWN_READER', 'reader expired; reopen explicitly')
            self.readers[ident]['last_seen'] = self.clock()
            return {}

    def close_reader(self, ident):
        with self.changed:
            self.readers.pop(ident, None)
            self.changed.notify_all()
            return {}

    def append(self, message, *, writer='ros', stamp=None, remaining_lifespan_ns=None):
        size = len(encode(message))
        if size > self.max_bytes:
            raise ProtocolError('TOO_LARGE', 'topic sample exceeds byte budget')
        with self.lock:
            self._prune()
            if self.qos.history == 'keep_all' and (len(self.records) >= self.max_messages or self.bytes+size > self.max_bytes):
                self.lost += 1
                for reader in self.readers.values():
                    reader['gap'] = True
                raise ProtocolError('RESOURCE_EXHAUSTED', 'KEEP_ALL history budget reached')
            limit = min(self.max_messages, self.qos.depth) if self.qos.history == 'keep_last' else self.max_messages
            while self.records and (len(self.records) >= limit or self.bytes+size > self.max_bytes):
                old = self.records.popleft()
                self.bytes -= old['bytes']
                for reader in self.readers.values():
                    if reader['cursor'] < old['sequence']:
                        reader['gap'] = True
                self.lost += 1
            now = self.clock()
            self.sequence += 1
            lifespan = self.qos.lifespan_ns if remaining_lifespan_ns is None else remaining_lifespan_ns
            self.records.append(dict(sequence=self.sequence, message=copy.deepcopy(message), writer_id=writer,
                                     stamp=stamp, received_monotonic_ns=now, bytes=size,
                                     expires_at=now+lifespan if lifespan else 0))
            self.bytes += size
            self.last_received = now
            self._last_deadline_period = 0
            self.changed.notify_all()
            return self.sequence

    def read(self, ident, after, wait_ms=0):
        with self.lock:
            self._prune()
            if ident not in self.readers:
                raise ProtocolError('UNKNOWN_READER', 'reader expired; reopen explicitly')
            reader = self.readers[ident]
            if type(after) is not int or not reader['cursor'] <= after <= self.sequence:
                raise ProtocolError('INVALID_CURSOR', 'topic cursor cannot move backwards or beyond history')
            if type(wait_ms) is not int or not 0 <= wait_ms <= 1000:
                raise ProtocolError('INVALID_TIMEOUT', 'topic wait must be 0..1000 ms')
            reader.update(cursor=after, last_seen=self.clock())
            if wait_ms and not reader['gap']:
                self.changed.wait_for(lambda: self.readers.get(ident) is not reader or
                                      reader['gap'] or any(r['sequence'] > after for r in self.records), wait_ms/1000)
                self._prune()
                if self.readers.get(ident) is not reader:
                    raise ProtocolError('UNKNOWN_READER', 'reader closed or replaced; reopen explicitly')
            values = [record for record in self.records if record['sequence'] > after]
            samples = []
            if values:
                record = values[0]
                sample = {k:v for k,v in record.items() if k not in ('bytes','expires_at')}
                sample['remaining_lifespan_ns'] = max(0,record['expires_at']-self.clock()) if record['expires_at'] else None
                samples.append(sample)
            result = dict(samples=samples,
                          gap=reader['gap'], sequence=self.sequence)
            if self.qos.history == 'keep_all' and self.readers:
                acknowledged = min(r['cursor'] for r in self.readers.values())
                if self.qos.durability == 'volatile':
                    while self.records and self.records[0]['sequence'] <= acknowledged:
                        self.bytes -= self.records.popleft()['bytes']
            return result

    def status(self):
        with self.lock:
            self._prune()
            return dict(qos=self.qos.to_dict(), retained=len(self.records), retained_bytes=self.bytes,
                        readers=len(self.readers), sequence=self.sequence, history_lost=self.lost,
                        expired=self.expired, deadline_missed=self.deadline_missed)


class ManagedTopic:
    def __init__(self, node, spec, clock_state):
        from rosidl_runtime_py.utilities import get_message
        from rosidl_runtime_py.convert import message_to_ordereddict
        from .qos import make_qos, event_callbacks, endpoint_callback_group
        from r2r.msg import default_registry
        from r2r.msg.registry import normalize_type_name
        from ament_index_python.packages import get_package_share_directory
        from .typecheck import check_type
        spec = dict(spec, type=normalize_type_name(spec['type'])[0])
        valid, detail = check_type(spec['type'], default_registry(), get_package_share_directory)
        if not valid:
            raise ValueError('managed topic interface differs: '+detail)
        self.type_hash = detail
        self.node, self.spec = node, spec
        self.clock_state = clock_state
        self.type = get_message(spec['type'])
        self.lock = threading.RLock()
        self.writers = {}
        self.ros_events = collections.Counter()
        self.history = TopicHistory(spec.get('qos'), max_messages=spec['queue']['max_messages'],
                                    max_bytes=spec['queue']['max_bytes'])
        self.subscription = None
        self.subscription_group = endpoint_callback_group()
        self.qos = make_qos(self.history.qos.to_dict())
        if spec['direction'] == 'ros_to_r2r':
            def receive(message):
                try:
                    value = message_to_ordereddict(message)
                    stamp = self.clock_state.validate(value,spec.get('temporal'))
                    lifespan = None
                    if stamp and self.history.qos.lifespan_ns and self.clock_state.uncertainty_ns is not None:
                        age = max(0,self.clock_state.clock()['nanoseconds']-stamp['nanoseconds'])+self.clock_state.uncertainty_ns
                        lifespan = self.history.qos.lifespan_ns-age
                        if lifespan <= 0:
                            raise ProtocolError('EXPIRED','source data lifespan elapsed')
                    self.history.append(value, stamp=stamp,remaining_lifespan_ns=lifespan)
                except ProtocolError as error:
                    self.ros_events[error.code.lower()] += 1
                    self.ros_events['sample_lost'] += 1
            self.subscription = node.create_subscription(self.type, spec['ros'], receive, self.qos,
                                                         event_callbacks=event_callbacks('subscriber', self.ros_events),
                                                         callback_group=self.subscription_group)

    def dispatch(self, operation, request):
        # History has its own condition lock. Never hold the writer/maintenance
        # lock while waiting for a sample that the ROS event loop must deliver.
        if operation == 'topic_read':
            return self.history.read(request['reader_id'], request['after'], request.get('wait_ms',0))
        from rosidl_runtime_py.set_message import set_message_fields
        ident = request.get('writer_id')
        with self.lock:
            now = time.monotonic_ns()
            self._expire_writers(now)
            if operation == 'topic_open_reader':
                if self.spec['direction'] != 'ros_to_r2r':
                    raise ProtocolError('INVALID_DIRECTION', 'mapping does not expose an R2R reader')
                return self.history.open(request['reader_id'], request.get('qos'))
            if operation == 'topic_keepalive' and 'reader_id' in request:
                return self.history.keepalive(request['reader_id'])
            if operation == 'topic_close_reader':
                return self.history.close_reader(request['reader_id'])
            if operation == 'topic_status':
                from .qos import peer_compatibility
                return dict(self.history.status(), writers=len(self.writers), ros_events=dict(self.ros_events),
                            qos_peers=peer_compatibility(self.node, self.spec['ros'], self.qos,
                            'subscriber' if self.subscription else 'publisher'))
            if self.spec['direction'] != 'r2r_to_ros':
                raise ProtocolError('INVALID_DIRECTION', 'mapping does not expose an R2R writer')
            if operation == 'topic_open_writer':
                qos = QoS.parse(request.get('qos'))
                if qos != self.history.qos:
                    raise ProtocolError('INCOMPATIBLE_QOS', 'writer QoS must match configured ROS publisher QoS')
                if ident in self.writers:
                    return {}
                if len(self.writers) >= 64:
                    raise ProtocolError('OVERLOADED', 'writer limit reached')
                from .qos import event_callbacks, endpoint_callback_group
                group = endpoint_callback_group()
                publisher = self.node.create_publisher(self.type, self.spec['ros'], self.qos,
                                                       event_callbacks=event_callbacks('publisher', self.ros_events), callback_group=group)
                self.writers[ident] = dict(publisher=publisher, group=group, last_seen=now, owner_seen=now, sequence=-1, fingerprint=None)
                return {}
            if ident not in self.writers:
                raise ProtocolError('UNKNOWN_WRITER', 'writer expired; reopen explicitly')
            writer = self.writers[ident]
            if operation == 'topic_close_writer':
                writer['group'].retire()
                self.node.destroy_publisher(writer['publisher'])
                del self.writers[ident]
                return {}
            if operation == 'topic_keepalive':
                writer['owner_seen'] = now
                return {}
            if operation == 'topic_assert_liveliness':
                writer['last_seen'] = writer['owner_seen'] = now
                writer['publisher'].assert_liveliness()
                return {}
            if operation != 'topic_write':
                raise ProtocolError('UNKNOWN_OPERATION', operation)
            sequence = request['sequence']
            fingerprint = hashlib.sha256(encode(request['message'])).hexdigest()
            if sequence == writer['sequence'] and fingerprint == writer['fingerprint']:
                return dict(sequence=sequence, duplicate=True)
            if sequence != writer['sequence']+1:
                raise ProtocolError('SEQUENCE_CONFLICT', 'writer sequence is not consecutive')
            self.clock_state.validate(request['message'],self.spec.get('temporal'))
            message = self.type()
            set_message_fields(message, request['message'])
            writer['publisher'].publish(message)
            writer.update(sequence=sequence, fingerprint=fingerprint, last_seen=now, owner_seen=now)
            return dict(sequence=sequence, duplicate=False)

    def _expire_writers(self, now):
        lease = self.history.qos.liveliness_lease_duration_ns
        for ident, writer in list(self.writers.items()):
            if now-writer['owner_seen'] > 60_000_000_000 or (lease and now-writer['last_seen'] > lease):
                writer['group'].retire()
                self.node.destroy_publisher(writer['publisher'])
                del self.writers[ident]
                self.ros_events['liveliness_lost'] += 1

    def maintain(self):
        with self.lock:
            self._expire_writers(time.monotonic_ns())

    def close(self):
        with self.lock:
            for writer in self.writers.values():
                writer['group'].retire()
                self.node.destroy_publisher(writer['publisher'])
            self.writers.clear()
            if self.subscription:
                self.subscription_group.retire()
                self.node.destroy_subscription(self.subscription)
