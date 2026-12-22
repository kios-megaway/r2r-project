"""Associate synchronous port operations with one admitted replica input."""
from collections import deque
import threading
import time
import json


class StreamContractError(RuntimeError):
    pass


class StreamStopped(Exception):
    """Unwind a cooperative business loop when its transport stops."""


class StreamProcessing:
    def __init__(self, input_port, output_port, *, capacity=64, allow_skip=False,
                 processing=None, max_bytes=63 << 20, max_outputs=256):
        if not all(isinstance(port, str) and port for port in (input_port, output_port)):
            raise ValueError('input and output ports must be nonempty strings')
        if type(capacity) is not int or capacity < 1:
            raise ValueError('capacity must be a positive integer')
        self.input_port, self.output_port = input_port, output_port
        self.model = processing or ('zero_or_one' if allow_skip else 'one_to_one')
        if self.model not in ('one_to_one', 'zero_or_one', 'one_to_many'):
            raise ValueError('invalid stream processing contract')
        self.capacity = capacity
        self.max_bytes, self.max_outputs = max_bytes, max_outputs
        self.condition = threading.Condition()
        self.inputs, self.results = deque(), deque()
        self.closed = False
        self.error = None
        self.owner = self.active = None
        self.batch, self.batch_bytes = [], 0
        self.safe_point = self.begin = self.finish = self.release = None
        self.decode = self.encode = None
        self.on_demand = False
        self.ticket = self.waiting = 0

    def submit(self, identity, value, raw_value=None, *, ticket=None):
        if identity is None or value is None:
            raise ValueError('input identity and value are required')
        with self.condition:
            if self.on_demand and (not self.waiting or ticket != self.waiting):
                return False
            if self.closed or len(self.inputs) >= self.capacity:
                return False
            if self.on_demand:
                self.waiting = 0  # Claim this read exactly once.
            self.inputs.append((identity, value, value if raw_value is None else raw_value))
            self.condition.notify_all()
            return True

    def take_result(self):
        with self.condition:
            if self.results:
                result = self.results.popleft()
                self.condition.notify_all()
                return result
            return None

    def _claim(self):
        thread = threading.current_thread()
        with self.condition:
            if self.owner is None:
                self.owner = thread
            if self.owner is not thread:
                raise StreamContractError('stream processing requires one business thread')

    def read(self, port, timeout_ms=1000, mode='read'):
        self._claim()
        if port != self.input_port or self.active is not None:
            raise StreamContractError('unexpected port or previous input has not completed')
        deadline = time.monotonic() + timeout_ms / 1000 if timeout_ms >= 0 else None
        # A request may arrive at an execute-loop safe point and read a frame
        # itself. Run that hook before opening this read's credit.
        if self.safe_point:
            self.safe_point()
        with self.condition:
            if self.on_demand:
                self.ticket += 1
                self.waiting = self.ticket
        try:
            while True:
                with self.condition:
                    if self.error:
                        raise self.error
                    if self.closed:
                        raise StreamStopped()
                    if self.inputs:
                        self.active, value, raw = self.inputs.popleft()
                        break
                    remaining = deadline - time.monotonic() if deadline is not None else None
                    if remaining is not None and remaining <= 0:
                        self.waiting = 0
                        return None
                    if self.safe_point:
                        remaining = .025 if remaining is None else min(.025, remaining)
                    self.condition.wait(remaining)
                if self.safe_point:
                    self.safe_point()
        except BaseException:
            with self.condition:
                self.waiting = 0
                if self.on_demand and self.inputs and not self.closed:
                    self.active, _, _ = self.inputs.popleft()
            if self.active is not None and not self.closed:
                self.fail('request ended before reading')
            raise
        try:
            if self.begin:
                self.begin(self.active)
            return self.decode(raw, mode) if self.decode else (value if mode == 'read' else raw)
        except Exception as error:
            self.fail(type(error).__name__ + ': ' + str(error))
            return None

    def _require_active(self):
        self._claim()
        if self.active is None:
            raise StreamContractError('no active input')
        if self.closed:
            raise StreamStopped()

    def _finish(self, record):
        self._require_active()
        with self.condition:
            while len(self.results) >= self.capacity:
                if record['kind'] != 'failure':
                    return False
                self.condition.wait_for(lambda: self.closed or len(self.results) < self.capacity)
                if self.closed:
                    raise StreamStopped()
        active = self.active
        record['input_id'] = active
        try:
            if self.finish and record['kind'] != 'failure':
                try:
                    self.finish(active, record)
                except Exception as error:
                    record = dict(kind='failure', reason=type(error).__name__, input_id=active)
            with self.condition:
                if self.closed:
                    raise StreamStopped()
                self.results.append(record)
                self.active = None
                self.batch, self.batch_bytes = [], 0
            return True
        finally:
            if self.release and self.active is None:
                self.release(active)

    def write(self, port, value):
        self._require_active()
        if port != self.output_port:
            raise StreamContractError('unexpected output port')
        if self.encode:
            try:
                value = self.encode(value, self.active)
            except Exception as error:
                self.fail(type(error).__name__ + ': ' + str(error))
                raise
        if self.model == 'one_to_many':
            size = len(value) if isinstance(value, (bytes, bytearray, memoryview)) else len(
                json.dumps(value, separators=(',', ':'), ensure_ascii=False).encode())
            if len(self.batch) == self.max_outputs or self.batch_bytes + size > self.max_bytes:
                raise StreamContractError('output batch exceeds frame budget')
            self.batch.append(value)
            self.batch_bytes += size
            return True
        return self._finish(dict(kind='output', port=port, value=value))

    def skip(self, reason=''):
        if self.batch:
            raise StreamContractError('cannot skip after writing outputs')
        if self.model == 'one_to_one':
            raise StreamContractError('skip is not permitted by one_to_one')
        if not isinstance(reason, str) or len(reason.encode()) > 256:
            raise ValueError('skip reason exceeds 256 bytes')
        return self._finish(dict(kind='skip', reason=reason))

    def complete(self):
        if self.model != 'one_to_many' or not self.batch:
            raise StreamContractError('complete requires one or more outputs for one_to_many')
        return self._finish(dict(kind='batch', port=self.output_port, values=self.batch))

    def fail(self, reason):
        return self._finish(dict(kind='failure', reason=str(reason)[:256]))

    def close(self, error=None):
        active = None
        with self.condition:
            if self.owner is threading.current_thread():
                active, self.active = self.active, None
                self.batch, self.batch_bytes = [], 0
            self.error = error or self.error
            self.closed = True
            self.condition.notify_all()
        if active is not None and self.release:
            self.release(active)


class _Port:
    def __init__(self, processing, port, type_name):
        self.processing, self.stream_id = processing, port
        self.type_name, self.closed = type_name, False

    def close(self):
        self.closed = True

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


class InputPort(_Port):
    def read(self, timeout_ms=1000):
        return None if self.closed else self.processing.read(self.stream_id, timeout_ms)

    def read_msg(self, timeout_ms=1000):
        return None if self.closed else self.processing.read(self.stream_id, timeout_ms, 'read_msg')

    def read_raw(self, timeout_ms=1000):
        return None if self.closed else self.processing.read(self.stream_id, timeout_ms, 'read_raw')

    def pending(self):
        with self.processing.condition:
            return len(self.processing.inputs)

    def skip(self, reason=''):
        return not self.closed and self.processing.skip(reason)


class OutputPort(_Port):
    def write(self, data):
        return not self.closed and self.processing.write(self.stream_id, data)

    def complete(self):
        return not self.closed and self.processing.complete()
