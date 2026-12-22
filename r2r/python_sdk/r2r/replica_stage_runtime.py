"""Frame identity and completion handling for declared compute stages."""
from collections import OrderedDict
from concurrent.futures import wait
from dataclasses import dataclass, replace
import time


class StageRequestCancelled(Exception):
    """Cancel this request's pending frames while keeping the iterator reusable."""


class StageReplicaUnavailable(RuntimeError):
    """Return queued computation to the owner after remote capacity disappears."""


@dataclass(frozen=True)
class StageCompletion:
    """One completed stage invocation joined to the exact source messages."""
    frame_id: str
    sources: dict
    results: dict
    sequence: int


def field_value(value, path):
    for field in path.split('.'):
        if isinstance(value, str):
            import json
            value = json.loads(value)
        value = value[field] if isinstance(value, dict) else getattr(value, field)
    if isinstance(value, bool) or not isinstance(value, (str, int)) or not str(value):
        raise ValueError('stage correlation key must resolve to a nonempty string or integer')
    return str(value)


def normalize_stage_results(value, output_names, cardinality):
    """Validate one-to-one, optional and batched named outputs consistently."""
    if cardinality == 'zero_or_one' and value is None:
        return None
    if cardinality == 'one_to_many':
        if not isinstance(value, (list, tuple)):
            raise ValueError('one_to_many stages must return a list or tuple of result mappings')
        batches = value
    else:
        batches = [value]
    normalized = []
    for result in batches:
        if not isinstance(result, dict) or set(result) != set(output_names):
            raise ValueError('stage result must contain exactly the declared output names')
        normalized.append(dict(result))
    if cardinality == 'one_to_one' and len(normalized) != 1:
        raise ValueError('one_to_one stage must return exactly one result')
    if cardinality == 'zero_or_one' and len(normalized) > 1:
        raise ValueError('zero_or_one stage may return at most one result')
    return normalized


class StageJoinBuffer:
    """Join named input streams by explicit identity and retain source values.

    Frames are emitted in first-seen order. An incomplete earlier frame blocks
    later completions until it completes or expires, preserving deterministic
    delivery without comparing clocks across source devices.
    """
    def __init__(self, input_names, correlation_key, *, capacity=64, timeout_ms=5000,
                 clock=time.monotonic):
        if not input_names or len(set(input_names)) != len(input_names):
            raise ValueError('stage inputs must be a nonempty unique sequence')
        if type(capacity) is not int or capacity < 1:
            raise ValueError('stage capacity must be positive')
        if type(timeout_ms) is not int or timeout_ms < 1:
            raise ValueError('stage timeout must be positive')
        self.input_names = tuple(input_names)
        self.correlation_key = correlation_key
        self.capacity = capacity
        self.timeout = timeout_ms / 1000
        self.clock = clock
        self.frames = OrderedDict()
        self.sequence = 0
        self.dropped = 0
        self.retired = OrderedDict()

    def add(self, name, value, *, raw=None):
        if name not in self.input_names:
            raise ValueError('undeclared stage input: ' + str(name))
        frame_id = field_value(value, self.correlation_key)
        if frame_id in self.retired:
            self.dropped += 1
            return None
        frame = self.frames.get(frame_id)
        if frame is None:
            if len(self.frames) >= self.capacity:
                self.expire()
            if len(self.frames) >= self.capacity:
                self.dropped += 1
                return None
            self.sequence += 1
            frame = dict(sequence=self.sequence, first_seen=self.clock(), sources={}, raw={})
            self.frames[frame_id] = frame
        if name in frame['sources']:
            self.dropped += 1
            return None
        frame['sources'][name] = value
        frame['raw'][name] = value if raw is None else raw
        return frame_id

    def _retire(self, frame_id):
        self.retired[frame_id] = None
        while len(self.retired) > self.capacity * 2:
            self.retired.popitem(last=False)

    def expire(self):
        now = self.clock()
        for frame_id, frame in list(self.frames.items()):
            if now - frame['first_seen'] < self.timeout:
                break
            if len(frame['sources']) == len(self.input_names):
                continue
            self.frames.pop(frame_id)
            self._retire(frame_id)
            self.dropped += 1

    def take_ready(self):
        self.expire()
        if not self.frames:
            return None
        frame_id, frame = next(iter(self.frames.items()))
        if set(frame['sources']) != set(self.input_names):
            return None
        self.frames.pop(frame_id)
        self._retire(frame_id)
        return StageCompletion(frame_id, dict(frame['sources']), {}, frame['sequence'])


def completion(frame_id, sources, values, sequence, output_names, cardinality):
    normalized = normalize_stage_results(values, output_names, cardinality)
    if normalized is None:
        return StageCompletion(frame_id, dict(sources), {}, sequence)
    if cardinality == 'one_to_many':
        results = {f'{frame_id}:{index}': item for index, item in enumerate(normalized)}
    else:
        results = normalized[0]
    return StageCompletion(frame_id, dict(sources), results, sequence)


@dataclass(frozen=True)
class _LocalStageCall:
    ready: StageCompletion


class LocalStageMap:
    """Run a stage locally over named message streams with frame-safe joins."""
    def __init__(self, primitive, method, declaration, streams, *, submit=None, safe_point=None, prefetch=None, discard=None, scheduler=None):
        names = tuple(declaration.get('inputs') or ())
        if not names:
            names = tuple(streams)
        if set(streams) != set(names):
            raise ValueError('stage map streams must match its declared input names')
        outputs = declaration.get('outputs')
        if not outputs:
            raise ValueError('stage map requires declared output names')
        self.primitive = primitive
        self.method = method
        self.declaration = declaration
        self.streams = dict(streams)
        self.names = names
        self.latest_input = declaration.get('input_policy') == 'latest'
        if self.latest_input and (len(names) != 1 or not callable(getattr(streams[names[0]], 'pending', None))):
            raise ValueError('latest input requires one stream with pending()')
        self.dropped_inputs = 0
        self.outputs = tuple(outputs)
        params = getattr(primitive, 'params', {})
        policy = params.get('__replica_policy', getattr(type(primitive), '__r2r_spec__', {}))
        config = policy.get('scheduling', {}).get('stream', {})
        self.join = StageJoinBuffer(names, declaration['correlation_key'],
            capacity=params.get('__stage_queue_capacity', config.get('queue_capacity', 64)),
            timeout_ms=params.get('__stage_frame_timeout_ms', config.get('frame_timeout_ms', 5000)))
        self._pending = []
        self._ended = set()
        self._sequence = 0
        self._transport = None
        self.submit = submit
        self.safe_point = safe_point
        self.prefetch = prefetch
        self.discard = discard
        self.scheduler = scheduler
        self.closed = False
        self.pacing_prefetch_s = 0.0
        self.cold_probe_lead = 0
        # Explicitly opt in only for replaceable latest-input work. Retired
        # frames leave gaps in StageCompletion.sequence; never relabel them.
        self.retire_head = None

    def __iter__(self):
        return self

    def _local(self, ready):
        try:
            result = self.method(**{name: ready.sources[name] for name in self.names})
        except StageReplicaUnavailable as exc:
            # Only the transport can request a retry on the owner.
            raise RuntimeError('local stage failed') from exc
        return completion(ready.frame_id, ready.sources, result, ready.sequence,
                          self.outputs, self.declaration['cardinality'])

    def _discard_pending(self):
        for _, pending, _ in self._pending:
            if hasattr(pending, 'cancel'):
                pending.cancel()
        if self.scheduler is not None:
            # A running local call owns the model until it returns. Do not
            # race cancellation, reuse or teardown with that call.
            wait([job for _, job, _ in self._pending if hasattr(job, 'running') and job.running()])
        self._pending.clear()
        if self.discard is not None:
            self.discard()
        for frame_id in self.join.frames:
            self.join._retire(frame_id)
        self.join.frames.clear()

    def close(self):
        self.closed = True
        self._discard_pending()

    def __next__(self):
        try:
            result = self._next()
            if self.scheduler is not None and result.results:
                self._pace()
            return result
        except StageRequestCancelled:
            self._discard_pending()
            raise
        except BaseException:
            self.close()
            raise

    def _pace(self):
        stream = self.scheduler
        while True:
            ready = 1
            for _, job, _ in self._pending[:6]:
                if not hasattr(job, 'done') or not job.done():
                    break
                ready += 1
            with stream.stage_lock:
                delay = stream.delivery_delay(ready)
                if not delay:
                    stream.last_delivery = stream.clock()
                    stream._record_output(stream.last_delivery)
                    return
            # The completed head no longer occupies a compute slot. Refill
            # the window near release without changing the delivery order.
            if (self.latest_input and delay <= self.pacing_prefetch_s
                    and self.prefetch is not None and not self.closed):
                if self.safe_point is not None:
                    self.safe_point()
                if self.prefetch():
                    limit = stream.live_stage_window(self.join.capacity)
                    if len(self._pending) + len(self.join.frames) < limit and self._read_available():
                        self._admit(True)
                        continue
            time.sleep(min(delay, .01))
            if self.safe_point is not None:
                self.safe_point()

    def _admit(self, deferred):
        while len(self._pending) < self.join.capacity:
            ready = self.join.take_ready()
            if ready is None:
                break
            future = self.submit(ready.frame_id, ready.sources) if self.submit else None
            if future is None and self.scheduler is not None and (deferred or self.scheduler.stage_executor is not None):
                future = self.scheduler.submit_local_stage(self._local, ready)
            if future is None:
                pending = _LocalStageCall(ready) if deferred else self._local(ready)
            else:
                pending = future
            self._pending.append((ready.sequence, pending, ready))

    def _read_available(self):
        progressed = False
        for name in self.names:
            if name in self._ended:
                continue
            stream = self.streams[name]
            if self.latest_input:
                # Snapshot the queue once: a continuously writing camera must
                # not keep the reader busy draining forever. Only decode the winner.
                discard = getattr(stream, 'read_raw', stream.read)
                for _ in range(stream.pending() - 1):
                    if discard(0) is None:
                        break
                    self.dropped_inputs += 1
            raw = stream.read(0)
            if raw is None:
                if getattr(stream, 'closed', False) or getattr(stream, 'eof', False):
                    self._ended.add(name)
                continue
            value = self._decode(name, bytes(raw)) if isinstance(raw, (bytes, bytearray, memoryview)) else raw
            self.join.add(name, value, raw=raw)
            progressed = True
        return progressed

    def _next(self):
        while not self.closed:
            if self.safe_point is not None:
                self.safe_point()
            else:
                import r2r
                if r2r.is_cancelled():
                    raise StopIteration
            deferred = self.prefetch is not None and self.prefetch()
            limit = self.join.capacity
            if deferred and self.latest_input and self.scheduler is not None:
                limit = self.scheduler.live_stage_window(limit)
            self._admit(deferred)
            if deferred:
                # Keep feeding replicas while earlier frames are still computing.
                while len(self._pending) + len(self.join.frames) < limit:
                    if not self._read_available():
                        break
                    self._admit(True)
            if self._pending:
                sequence, pending, ready = self._pending[0]
                if isinstance(pending, _LocalStageCall):
                    self._pending.pop(0)
                    return self._local(ready)
                if not hasattr(pending, 'result'):
                    self._pending.pop(0)
                    return pending
                retire = (self.retire_head if self.latest_input and self.scheduler is not None
                          and self.declaration['cardinality'] == 'one_to_one' else None)
                if retire is not None and not pending.done():
                    successor = self._pending[1][1] if len(self._pending) > 1 else None
                    ready_next = (hasattr(successor, 'done') and successor.done()
                                  and not successor.cancelled() and successor.exception() is None)
                    if retire(ready, pending, ready_next, False):
                        self._pending.pop(0)
                        continue
                if pending.done():
                    try:
                        result = pending.result()
                    except StageReplicaUnavailable:
                        if retire is not None and retire(ready, pending, False, True):
                            self._pending.pop(0)
                            continue
                        if self.scheduler is not None:
                            job = self.scheduler.submit_local_stage(self._local, ready)
                            self._pending[0] = (sequence, job, ready)
                            continue
                        self._pending.pop(0)
                        return self._local(ready)
                    self._pending.pop(0)
                    return replace(result, sequence=sequence) if isinstance(result, StageCompletion) else result
                import r2r
                if r2r.is_cancelled():
                    pending.cancel()
                    raise StopIteration
                if self.scheduler is not None:
                    time.sleep(.001)
                    continue
                # Work on a later owner frame while an earlier remote frame
                # runs. Retain its result until all earlier frames settle.
                for index, (seq, call, source) in enumerate(self._pending):
                    if isinstance(call, _LocalStageCall):
                        self._pending[index] = (seq, self._local(source), source)
                        break
                else:
                    if deferred:
                        time.sleep(.001)
            if self._ended == set(self.names) and not self.join.frames and not self._pending:
                raise StopIteration
            progressed = len(self._pending) < self.join.capacity and self._read_available()
            if not progressed:
                import r2r
                if r2r.is_cancelled():
                    raise StopIteration
                time.sleep(.001)
        raise StopIteration

    def _decode(self, port, raw):
        if self._transport is None:
            from .replica_stream import WorkerStreamTransport
            self._transport = WorkerStreamTransport(self.primitive)
        return self._transport.decode(port, raw)


class ReplicaStageRouter:
    """Route explicitly mapped frames through the resident replica aggregator."""
    def __init__(self, primitive, replica_stream):
        self.primitive = primitive
        self.stream = replica_stream

    def map(self, stage_name, streams):
        stages = getattr(type(self.primitive), '__r2r_replica_stages__', {})
        declaration = stages.get(stage_name)
        if declaration is None:
            raise ValueError('primitive does not declare replica stage: ' + str(stage_name))
        if not declaration.get('inputs') or not declaration.get('outputs'):
            raise ValueError('distributed stages require explicit input and output names')

        local_pending = OrderedDict()
        cold_deferrals = {}

        def distributed():
            stream = self.stream
            return (self.primitive.params.get('__replica_stage') == stage_name
                    and stream.aggregator == stream.member
                    and stream.committed_generation == stream.generation
                    and stream.clock() < stream.lease_until
                    and bool(set(stream.members) - {stream.member} - stream.draining))

        def submit(frame_id, sources):
            stream = self.stream
            with stream.stage_lock:
                if not distributed():
                    return None
                outstanding = {member: [entry['sent'] for entry in stream.stage_inflight.values()
                                        if entry['member'] == member]
                               for member in stream.members if member not in stream.draining}
                outstanding[stream.member] = list(local_pending.values())
                for item in stream.stage_queue:
                    member = item.get('target')
                    if member in outstanding:
                        outstanding[member].append(item['queued'])
                candidates = set(outstanding) - stream.freshness_standby
                targets, probe = stream._route_candidates(candidates, frame_id, outstanding)
                # Put useful owner work ahead of a cold probe when possible.
                # Bound the number of deferrals per incarnation even when inputs
                # arrive too slowly to accumulate the requested lead.
                lead = min(mapped.cold_probe_lead, mapped.join.capacity - 1)
                if (probe and stream.live_stage and lead and targets[0] != stream.member
                        and stream.member in candidates and not stream._timing(stream.member).suspect
                        and not stream._timing(targets[0]).samples and len(local_pending) < lead):
                    for member in list(cold_deferrals):
                        if stream.members.get(member) != cold_deferrals[member][0]:
                            del cold_deferrals[member]
                    target = targets[0]
                    incarnation = stream.members[target]
                    _, deferred = cold_deferrals.get(target, (incarnation, 0))
                    if deferred < lead:
                        cold_deferrals[target] = (incarnation, deferred + 1)
                        targets = [stream.member]
                if not targets or targets == [stream.member]:
                    timing = stream._timing(stream.member)
                    timing.assigned += 1
                    timing.last_sent = stream.clock()
                    local_pending[frame_id] = timing.last_sent
                    return None
                return stream.submit_stage(stage_name, frame_id, sources, target=targets[0])

        method = getattr(self.primitive, stage_name)
        def local(**sources):
            started = self.stream.clock()
            frame_id = field_value(next(iter(sources.values())), declaration['correlation_key'])
            try:
                result = method(**sources)
            except BaseException:
                with self.stream.stage_lock:
                    local_pending.pop(frame_id, None)
                raise
            ended = self.stream.clock()
            with self.stream.stage_lock:
                local_pending.pop(frame_id, None)
                elapsed = (ended - started) * 1000
                self.stream._timing(self.stream.member).observe(ended, elapsed, elapsed, elapsed, 0)
            return result

        service = getattr(self.primitive, '_resident_service', None)
        mapped = LocalStageMap(self.primitive, local, declaration, streams, submit=submit,
                               safe_point=service._stage_safe_point if service else None,
                               discard=local_pending.clear,
                               scheduler=self.stream if self.stream.paced else None,
                               prefetch=distributed)
        return mapped
