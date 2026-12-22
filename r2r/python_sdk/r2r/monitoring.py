"""Bounded, optional sensor monitoring inside a resident arbitrator."""
from dataclasses import dataclass, field
import copy
import json
import threading
import time
import uuid


@dataclass(frozen=True)
class MonitorSample:
    input: str
    message: object
    observed_at_ms: int
    received_at_ms: int
    message_type: str
    coordinate_frame: str = ''


@dataclass(frozen=True)
class Detection:
    """One named condition. None means unknown, not absent."""
    key: str
    present: bool
    data: dict = field(default_factory=dict)


class MonitorContext:
    def __init__(self, stop, timeout_ms, conditions):
        self._stop = stop
        self._deadline = time.monotonic() + timeout_ms / 1000
        self.conditions = copy.deepcopy(conditions)

    def cancelled(self):
        return self._stop.is_set() or time.monotonic() >= self._deadline

    @property
    def remaining_ms(self):
        return max(0, int((self._deadline - time.monotonic()) * 1000))


class MonitorRunner:
    """Callbacks retain latest data; one worker calls user code outside transport."""
    def __init__(self, primitive, config):
        self.primitive = primitive
        self.config = config
        self.conditions = config['conditions']
        self.stop = threading.Event()
        self.changed = threading.Condition()
        self.latest = {}
        self.stamps = {}
        self.states = {}
        self.subscribed = []
        self.stats = dict(state='STARTING', received=0, rejected=0, processed=0,
                          triggered=0, errors=0, error=None)
        self.thread = None

    def start(self):
        try:
            for name, source in self.config['inputs'].items():
                topic = source['topic'].replace('{session}', self.primitive._session_id)
                if topic in self.subscribed:
                    raise ValueError('monitor input topics must be distinct')
                def receive(message, name=name, source=source):
                    self.receive(name, source, message)
                if self.primitive.subscribe(topic, receive, type=source['type'],
                        queue_max_messages=1, queue_max_bytes=source.get('max_bytes', 1048576) + 16388,
                        overflow_policy='latest') is False:
                    raise RuntimeError('monitor subscription failed')
                self.subscribed.append(topic)
            self.thread = threading.Thread(target=self._run, name='r2r-arbitrator-monitor', daemon=True)
            self.thread.start()
        except BaseException:
            self.close()
            raise
        return self

    def receive(self, name, source, message):
        try:
            if type(message) in (bytes, bytearray, str) or getattr(message, '_type', None) != source['type']:
                raise ValueError('monitor message type mismatch')
            now = int(time.time() * 1000)
            frame = ''
            if hasattr(message, 'header'):
                header = message.header
                if type(header.stamp.sec) is not int or type(header.stamp.nanosec) is not int or not 0 <= header.stamp.nanosec < 1000000000:
                    raise ValueError('invalid monitor timestamp')
                stamp = header.stamp.sec * 1000000000 + header.stamp.nanosec
                frame = header.frame_id
                if stamp <= 0 or not isinstance(frame, str) or len(frame) > 256:
                    raise ValueError('invalid monitor header')
                observed = stamp // 1000000
            else:
                stamp = None
                observed = now
            if source['type'] in ('sensor_msgs/msg/Image', 'sensor_msgs/msg/CompressedImage'):
                from .camera import image_metadata
                image_metadata(message)
            if hasattr(message, 'data') and isinstance(message.data, (bytes, bytearray, memoryview)) and len(message.data) > source.get('max_bytes', 1048576):
                raise ValueError('monitor sample exceeds byte budget')
            if not -1000 <= now - observed <= source.get('max_age_ms', 2000):
                raise ValueError('stale monitor sample')
            with self.changed:
                if self.stop.is_set():return
                if stamp is not None and stamp <= self.stamps.get(name, 0):
                    raise ValueError('duplicate or out-of-order monitor sample')
                if stamp is not None:self.stamps[name] = stamp
                self.latest[name] = (MonitorSample(name, message, observed, now, source['type'], frame), time.monotonic())
                self.stats['received'] += 1
                self.changed.notify_all()
        except (ValueError, TypeError, AttributeError):
            with self.changed:self.stats['rejected'] += 1

    def snapshot(self):
        with self.changed:
            result = dict(self.stats)
            now = time.monotonic()
            result['conditions'] = {
                key: {'present': state['active'] if state is not None and state['last'] is not None
                      and now - state['last'] <= state['max_age'] / 1000 else None}
                for key in self.conditions for state in (self.states.get(key),)}
            result['pending_inputs'] = len(self.latest)
            return result

    def _run(self):
        next_run = 0
        while not self.stop.is_set():
            with self.changed:
                while not self.stop.is_set() and (not self.latest or time.monotonic() < next_run):
                    self.stats['state'] = 'WAITING'
                    self.changed.wait(max(.01, next_run - time.monotonic()) if self.latest else None)
                if self.stop.is_set():break
                name = min(self.latest, key=lambda key: self.latest[key][1])
                sample, received = self.latest.pop(name)
                self.stats['state'] = 'MONITORING'
            source = self.config['inputs'][name]
            max_age = source.get('max_age_ms', 2000)
            if int(time.time() * 1000) - sample.observed_at_ms > max_age:
                with self.changed:self.stats['rejected'] += 1
                continue
            context = MonitorContext(self.stop, self.config.get('timeout_ms', 1000), self.conditions)
            try:
                values = self.primitive.monitor(sample, context)
                if context.cancelled() or int(time.time() * 1000) - sample.observed_at_ms > max_age:
                    raise TimeoutError('monitor result expired')
                values = [] if values is None else values if isinstance(values, (list, tuple)) else [values]
                if len(values) > len(self.conditions):raise ValueError('too many monitor conditions')
                seen = set()
                # Validate the whole batch before changing any condition state.
                for value in values:
                    if not isinstance(value, Detection) or value.key not in self.conditions or value.key in seen:
                        raise ValueError('unknown or duplicate monitor condition')
                    if type(value.present) is not bool or not isinstance(value.data, dict):
                        raise ValueError('invalid monitor detection')
                    if len(json.dumps(value.data, allow_nan=False).encode()) > 8192:
                        raise ValueError('monitor detection exceeds data budget')
                    seen.add(value.key)
                with self.changed:
                    for key, state in self.states.items():
                        if key not in seen and state['input'] == name:
                            state['candidate'] = None
                            state['last'] = None
                for value in values:self._detection(value, sample, received, max_age)
                with self.changed:
                    self.stats['processed'] += 1
                    self.stats['error'] = None
            except Exception as error:
                with self.changed:
                    self.stats['errors'] += 1
                    self.stats['error'] = type(error).__name__
                    for state in self.states.values():
                        if state['input'] == name:
                            state['candidate'] = None
                            state['last'] = None
            next_run = time.monotonic() + self.config.get('interval_ms', 200) / 1000
        with self.changed:self.stats['state'] = 'STOPPED'

    def _detection(self, value, sample, received, max_age):
        now = time.monotonic()
        with self.changed:
            state = self.states.setdefault(value.key, dict(active=False, candidate=None, since=now,
                                                           last=None, arrival=None, max_age=max_age, input=sample.input))
            state['max_age'] = max_age
            state['input'] = sample.input
            if state['last'] is None or received - state['last'] > max_age / 1000:
                state['candidate'] = None
            state['last'] = received
            if value.present == state['active']:
                state['candidate'] = None
                return
            if state['candidate'] != value.present:
                state['candidate'] = value.present
                state['since'] = now
            window = self.config.get('stable_ms', 500) if value.present else self.config.get('release_ms', 1500)
            if (now - state['since']) * 1000 < window:return
            if value.present and state['arrival'] is not None and (now-state['arrival'])*1000 < self.config.get('cooldown_ms', 30000):return
            if self.stop.is_set():return
            data = {'key': value.key, 'condition': self.conditions[value.key], 'present': value.present,
                    'kind': 'arrived' if value.present else 'departed',
                    'observed_at_ms': sample.observed_at_ms,
                    'input': sample.input, 'message_type': sample.message_type,
                    'coordinate_frame': sample.coordinate_frame,
                    'result': copy.deepcopy(value.data)}
        should_emit = value.present or self.config.get('emit_departure', False)
        if should_emit:
            accepted = self.primitive.emit_task_event(self.config['source'], data,
                event_id=uuid.uuid4().hex, event_type='arbitration.monitor', timestamp_ms=sample.observed_at_ms)
            if not accepted:
                with self.changed:state['candidate'] = None
                return
            with self.changed:self.stats['triggered'] += 1
        with self.changed:
            state['active'] = value.present
            state['candidate'] = None
            if value.present:state['arrival'] = now

    def close(self):
        self.stop.set()
        with self.changed:self.changed.notify_all()
        if self.thread is not None:
            self.thread.join(timeout=2)
            if self.thread.is_alive():
                raise RuntimeError('monitor did not stop; Worker must not be reused')
        errors = []
        for topic in self.subscribed:
            try:self.primitive.unsubscribe(topic)
            except Exception as error:errors.append(error)
        self.subscribed.clear()
        if errors:raise RuntimeError('monitor subscriptions did not close') from errors[0]
