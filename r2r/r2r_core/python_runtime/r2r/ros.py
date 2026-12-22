"""Optional ROS bridge clients and providers. Importing this module requires no ROS."""
import copy
import os
import queue
import re
import threading
import time
import uuid

from .invocation import InvocationContext
from .ros_contracts import QoS, Stamp, TimeAligner, interface_hash, transform_point, transform_stamped_point
from .ros_protocol import Ledger, ProtocolError, TERMINAL, encode, result_wait_ms, serialized_size


def endpoint_key(endpoint):
    if not isinstance(endpoint, str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,128}', endpoint):
        raise ValueError('invalid ROS bridge endpoint')
    return 'r2r/ros2/' + endpoint + '/rpc'


class RosError(RuntimeError):
    def __init__(self, code, message, request_id=None):
        self.code, self.request_id = code, request_id
        super().__init__(message)


def _transport():
    import r2r_worker_zenoh
    return r2r_worker_zenoh


class RosBridgeClient:
    def __init__(self, endpoint='default', *, timeout_ms=3000, secret_file=None, transport=None, session_id="", step_id=""):
        self.key = endpoint_key(endpoint)
        self.rpc_key = None
        self.timeout_ms = timeout_ms
        self.secret_file = secret_file if secret_file is not None else os.getenv('R2R_ROS_SECRET_FILE', '')
        self.transport = transport or _transport()
        self.session_id, self.step_id = session_id, step_id
        self.epoch = None
        self.description = None
        self.interface_hashes = {}
        self._value_rpc = callable(getattr(self.transport, "query_rpc_value", None))
        self._encoding, self._local_endpoint = "json", None

    def call(self, operation, **fields):
        if operation != 'describe' and self.rpc_key is None:
            self.describe()
        request = dict(protocol='r2r.ros.v1', operation=operation, epoch=self.epoch, session_id=self.session_id, step_id=self.step_id, **fields)
        try:
            if self._value_rpc and operation != 'describe':
                try:
                    response = self.transport.query_rpc_value(self.rpc_key, request, self.timeout_ms,
                        self.secret_file, self._encoding, self._local_endpoint)
                except (OverflowError, TypeError):
                    # The native argument conversion failed before transport I/O.
                    import json
                    response = json.loads(self.transport.query_rpc(self.rpc_key, encode(request),
                                                                   self.timeout_ms, self.secret_file))
            else:
                import json
                raw = self.transport.query_rpc(self.key if operation == "describe" else self.rpc_key,
                                               encode(request), self.timeout_ms, self.secret_file)
                response = json.loads(raw)
        except RuntimeError as error:
            raise RosError('UNAVAILABLE', str(error), fields.get('request_id')) from error
        if response.get('protocol') != 'r2r.ros.v1':
            raise RosError('PROTOCOL_MISMATCH', 'unexpected bridge protocol')
        if not response.get('ok'):
            raise RosError(response.get('code', 'ERROR'), response.get('message', 'bridge rejected request'), fields.get('request_id'))
        return response['data']

    def describe(self):
        description = self.call('describe')
        self.epoch = description['epoch']
        self.rpc_key = description['rpc_key']
        self.description = description
        if self._value_rpc:
            self._encoding = 'msgpack' if 'msgpack' in description.get('rpc_encodings', []) else 'json'
            self._local_endpoint = description.get('local_rpc')
        return description

    def _start(self, kind, name, payload, type_name=None, request_id=None, result_wait_ms=0):
        if type(result_wait_ms) is not int or not 0 <= result_wait_ms <= 10:
            raise ValueError("result_wait_ms must be an integer in 0..10")
        if self.epoch is None:
            self.describe()
        target = self.description.get(kind + 's', {}).get(name)
        if not target:
            raise RosError('UNKNOWN_TARGET', name)
        if type_name is not None and target['type'] != type_name:
            raise RosError('TYPE_MISMATCH', 'interface type does not match mapping')
        if target['type'] not in self.interface_hashes:
            self.interface_hashes[target['type']] = interface_hash(target['type'])
        expected = self.interface_hashes[target['type']]
        if target['interface_hash'] != expected:
            raise RosError('TYPE_MISMATCH', 'interface structure differs from bridge')
        ident = request_id or uuid.uuid4().hex
        result = self.call('submit', kind=kind, target=name, payload=payload, request_id=ident,
                           interface_hash=expected, result_wait_ms=result_wait_ms)
        return RosRequest(self, ident, result)

    def call_service(self, name, request, *, type_name=None, request_id=None, result_wait_ms=1):
        return self._start('service', name, request, type_name, request_id, result_wait_ms)

    def send_goal(self, name, goal, *, type_name=None, request_id=None, result_wait_ms=0):
        return self._start('action', name, goal, type_name, request_id, result_wait_ms)

    def request(self, request_id):
        return RosRequest(self, request_id)

    def clock(self):
        return self.call('clock')

    def lookup_transform(self, target_frame, source_frame, *, stamp_ns=0, timeout_ms=100,
                         clock_id=None, epoch=None):
        return self.call('lookup_transform', target_frame=target_frame, source_frame=source_frame,
                         stamp_ns=stamp_ns, timeout_ms=timeout_ms, clock_id=clock_id, clock_epoch=epoch)

    def transform_point(self, target_frame, message, *, timeout_ms=100):
        header = message['header']
        stamp = header['stamp']
        transform = self.lookup_transform(target_frame, header['frame_id'],
            stamp_ns=int(stamp['sec'])*1_000_000_000+int(stamp['nanosec']), timeout_ms=timeout_ms,
            clock_id=message.get('clock_id'),epoch=message.get('clock_epoch'))
        return transform_stamped_point(message,transform)

    def publisher(self, topic, *, qos=None):
        return RosPublisher(self, topic, QoS.parse(qos))

    def subscriber(self, topic, *, qos=None):
        return RosSubscription(self, topic, QoS.parse(qos))


class RosRequest:
    def __init__(self, client, request_id, initial=None):
        self.client, self.request_id, self.initial = client, request_id, initial

    def status(self):
        return self.client.call('status', request_id=self.request_id)

    def cancel(self):
        return self.client.call('cancel', request_id=self.request_id)

    def feedback(self, after=0):
        return self.client.call('feedback', request_id=self.request_id, after=after)

    def wait(self, timeout_s=30, poll_s=.02):
        if self.initial and self.initial.get('state') in TERMINAL - {'UNKNOWN'}:
            return copy.deepcopy(self.initial)
        deadline = time.monotonic() + timeout_s
        while True:
            remaining = max(0, deadline-time.monotonic())
            state = self.client.call('wait', request_id=self.request_id, timeout_ms=min(1000, int(remaining*1000)))
            if state['state'] in TERMINAL:
                return state
            if time.monotonic() >= deadline:
                raise TimeoutError('request is still active; query it by request_id')
            time.sleep(min(poll_s, max(0, deadline-time.monotonic())))

    def result(self, timeout_s=30):
        state = self.wait(timeout_s)
        if state['state'] != 'SUCCEEDED':
            raise RosError(state['state'], state.get('message', state['state']), self.request_id)
        return state['result']


class RosPublisher:
    def __init__(self, client, topic, qos):
        self.client, self.topic, self.id, self.qos = client, topic, uuid.uuid4().hex, qos
        if client.epoch is None:
            client.describe()
        self.sequence = 0
        self.closed = False
        self._stop = threading.Event()
        self._thread = None
        self._write_lock = threading.Lock()
        client.call('topic_open_writer', topic=topic, writer_id=self.id, qos=qos.to_dict())
        self._thread = threading.Thread(target=self._heartbeat, name='r2r ROS publisher lease', daemon=True)
        self._thread.start()

    def _heartbeat(self):
        automatic = self.qos.liveliness == 'automatic' and self.qos.liveliness_lease_duration_ns > 0
        interval = min(20, max(.001, self.qos.liveliness_lease_duration_ns / 3e9)) if automatic else 20
        while not self._stop.wait(interval):
            try:
                if automatic:
                    self.assert_liveliness()
                else:
                    self.client.call('topic_keepalive', topic=self.topic, writer_id=self.id)
            except RosError:
                self._stop.set()

    def assert_liveliness(self):
        return self.client.call('topic_assert_liveliness', topic=self.topic, writer_id=self.id)

    def publish(self, message):
        if self.closed:
            raise ValueError('publisher is closed')
        with self._write_lock:
            result = self.client.call('topic_write', topic=self.topic, writer_id=self.id,
                                      sequence=self.sequence, message=message)
            self.sequence += 1
            return result

    def close(self):
        if self.closed:
            return
        self.closed = True
        self._stop.set()
        if self._thread:
            self._thread.join()
        self.client.call('topic_close_writer', topic=self.topic, writer_id=self.id)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


class RosSubscription:
    def __init__(self, client, topic, qos):
        self.client, self.topic, self.id = client, topic, uuid.uuid4().hex
        if client.epoch is None:
            client.describe()
        self.cursor = client.call('topic_open_reader', topic=topic, reader_id=self.id, qos=qos.to_dict())['cursor']
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._heartbeat, name='r2r ROS reader lease', daemon=True)
        self._thread.start()

    def _heartbeat(self):
        while not self._stop.wait(20):
            try:
                self.client.call('topic_keepalive', topic=self.topic, reader_id=self.id)
            except RosError:
                self._stop.set()

    def read(self, timeout_s=1):
        deadline = time.monotonic() + timeout_s
        while True:
            started = time.monotonic_ns()
            response = self.client.call('topic_read', topic=self.topic, reader_id=self.id, after=self.cursor,
                                        wait_ms=min(500, int(max(0, deadline-time.monotonic())*1000)))
            if response['gap']:
                raise RosError('HISTORY_GAP', 'reader fell behind retained history')
            if response['samples']:
                sample = response['samples'][0]
                self.cursor = sample['sequence']
                remaining = sample.get('remaining_lifespan_ns')
                if remaining is not None and remaining <= time.monotonic_ns()-started:
                    continue
                return sample
            if time.monotonic() >= deadline:
                return None
            time.sleep(min(.01, max(0, deadline-time.monotonic())))

    def stats(self):
        return self.client.call('topic_status', topic=self.topic)

    def close(self):
        self._stop.set()
        self._thread.join()
        self.client.call('topic_close_reader', topic=self.topic, reader_id=self.id)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


class RosOutcome:
    def __init__(self, state, result, message=''):
        self.state, self.result, self.message = state, result, message


class RosInvocation(InvocationContext):
    def __init__(self, provider, record):
        ident = record['request_id']
        super().__init__(session_id=provider.session_id, request_id=ident,
                         cancelled=lambda: provider.stopped.is_set() or provider.cancelled() or provider.ledger.get(ident)['cancel_requested'])
        self.provider = provider

    def result(self, data=None, *, success=True, message='OK', checkpoint=None):
        from .base import PrimitiveResult
        if type(success) is not bool or not isinstance(message, str):
            raise ValueError('result needs a boolean success and a string message')
        if checkpoint is not None and not isinstance(checkpoint, dict):
            raise ValueError('checkpoint must be an object')
        content = dict(success=success, message=message, data={} if data is None else data)
        if checkpoint is not None:
            content['checkpoint'] = checkpoint
        serialized_size(content)
        result = PrimitiveResult(success, message)
        result._content = copy.deepcopy(content)
        return result

    def feedback(self, value):
        self.provider.ledger.feedback(self.request_id, value)

    def canceled(self, result, message=''):
        return RosOutcome('CANCELED', result, message)

    def abort(self, result, message=''):
        return RosOutcome('ABORTED', result, message)


class RosProvider:
    """One bounded service/action owner. Business handlers run on its serve thread."""
    def __init__(self, primitive=None, *, endpoint='provider', secret_file=None, ledger='',
                 max_pending=16, transport=None, cancelled=None):
        self.transport = transport or _transport()
        self.key = endpoint_key(endpoint)
        self.secret_file = secret_file if secret_file is not None else os.getenv('R2R_ROS_SECRET_FILE', '')
        self.session_id = getattr(primitive, '_session_id', '') or uuid.uuid4().hex
        if type(max_pending) is not int or not 1 <= max_pending <= 1024:
            raise ValueError('provider max_pending must be 1..1024')
        if cancelled is None and primitive is not None:
            from .core import is_cancelled
            cancelled = is_cancelled
        self.cancelled = cancelled or (lambda: False)
        self.ledger = Ledger(ledger)
        self.rpc_key = self.key[:-3]+"instances/"+self.ledger.epoch+"/rpc"
        self.max_pending = max_pending
        self.handlers = {}
        self.inbox = queue.Queue(maxsize=max_pending)
        self.stopped = threading.Event()
        self._receiver = None
        self._started = False
        self._waiters, self._waiters_lock = [], threading.Lock()

    def service(self, name, type_name, handler):
        return self._register('service', name, type_name, handler)

    def action(self, name, type_name, handler):
        return self._register('action', name, type_name, handler)

    def _register(self, kind, name, type_name, handler):
        if (kind, name) in self.handlers or self._started:
            raise ValueError('register unique handlers before starting provider')
        self.handlers[kind, name] = dict(type=type_name, interface_hash=interface_hash(type_name), handler=handler)
        return self

    def _dispatch(self, request):
        operation = request['operation']
        if operation == 'describe':
            description = dict(epoch=self.ledger.epoch, rpc_key=self.rpc_key, **{kind+'s': {name: {k: v for k,v in item.items() if k != 'handler'}
                for (category, name),item in self.handlers.items() if category == kind} for kind in ('service','action')})
            if callable(getattr(self.transport, 'receive_rpc_value', None)):
                description['rpc_encodings'] = ['msgpack', 'json']
                description['local_rpc'] = self.transport.local_rpc_endpoint(self.rpc_key)
            return description
        if request.get('epoch') != self.ledger.epoch and operation not in ('status', 'feedback', 'wait'):
            raise ProtocolError('STALE_EPOCH', 'provider restarted; describe before a new request')
        ident = request.get('request_id')
        if operation == 'submit':
            result_wait_ms(request)
            key = request.get('kind'), request.get('target')
            handler = self.handlers.get(key)
            if not handler:
                raise ProtocolError('UNKNOWN_TARGET', 'provider target is not registered')
            if request.get('interface_hash') != handler['interface_hash']:
                raise ProtocolError('TYPE_MISMATCH', 'provider interface structure differs')
            record, fresh = self.ledger.submit(ident, key[1], request['payload'], key[0], max_pending=self.max_pending)
            if fresh:
                try:
                    self.inbox.put_nowait((record, copy.deepcopy(request['payload']), handler['handler']))
                except queue.Full:
                    record = self.ledger.update(ident, state='REJECTED', message='provider queue full')
            return record
        record = self.ledger.get(ident)
        if operation in ('status', 'wait'):
            return record
        if operation == 'feedback':
            after = request.get('after', 0)
            entries = [f for f in record['feedback'] if f['sequence'] > after]
            return dict(feedback=entries, gap=bool(entries and entries[0]['sequence'] > after+1), sequence=record['feedback_sequence'])
        if operation == 'cancel':
            if record['kind'] == 'service':
                return dict(accepted=False, state=record['state'], message='ROS Service has no cancellation protocol')
            if record['state'] in TERMINAL:
                return dict(accepted=False, state=record['state'])
            record = self.ledger.update(ident, cancel_requested=True, cancel_accepted=True, state='CANCELING')
            return dict(accepted=True, state=record['state'])
        raise ProtocolError('UNKNOWN_OPERATION', operation)

    def _receive(self, key):
        import json
        while not self.stopped.is_set():
            self._flush_waiters()
            timeout = self._receive_timeout()
            native = callable(getattr(self.transport, 'receive_rpc_value', None))
            message = (self.transport.receive_rpc_value(key, timeout) if native
                       else self.transport.receive_rpc(key, timeout))
            if not message:
                continue
            ident, raw = message[:2]
            encoding = message[2] if native else 'json'
            try:
                if native and len(message) > 3:
                    raise ProtocolError('INVALID_REQUEST', message[3])
                request = raw if native else json.loads(raw)
                if request.get('protocol') != 'r2r.ros.v1':
                    raise ProtocolError('PROTOCOL_MISMATCH', 'expected r2r.ros.v1')
                if key == self.key and request.get('operation') != 'describe':
                    raise ProtocolError('ENDPOINT_BINDING_REQUIRED', 'bind an instance before sending requests')
                data = self._dispatch(request)
                operation = request.get('operation')
                wait_ms = request.get('timeout_ms', 1000) if operation == 'wait' else result_wait_ms(request) if operation == 'submit' else 0
                if wait_ms and data.get('state') not in TERMINAL:
                    with self._waiters_lock:
                        if len(self._waiters) < self.max_pending:
                            self._waiters.append((time.monotonic() + wait_ms/1000, key, ident,
                                                  request['request_id'], encoding))
                            continue
                response = dict(protocol='r2r.ros.v1', ok=True, data=data)
            except ProtocolError as error:
                response = dict(protocol='r2r.ros.v1', ok=False, code=error.code, message=str(error))
            except Exception as error:
                response = dict(protocol='r2r.ros.v1', ok=False, code='INVALID_REQUEST', message=str(error))
            self._reply(key, ident, response, encoding)

    def _receive_timeout(self):
        with self._waiters_lock:
            if not self._waiters:
                return 100
            return max(1, min(100, int((min(item[0] for item in self._waiters) - time.monotonic())*1000)+1))

    def _flush_waiters(self, force=False):
        replies, pending = [], []
        now = time.monotonic()
        with self._waiters_lock, self.ledger.lock:
            for deadline, key, ident, request_id, encoding in self._waiters:
                record = self.ledger.records.get(request_id)
                if record is not None and record['state'] not in TERMINAL and now < deadline and not force:
                    pending.append((deadline, key, ident, request_id, encoding))
                    continue
                try:
                    response = dict(protocol='r2r.ros.v1', ok=True, data=self.ledger.get(request_id))
                except ProtocolError as error:
                    response = dict(protocol='r2r.ros.v1', ok=False, code=error.code, message=str(error))
                replies.append((key, ident, response, encoding))
            self._waiters = pending
        for key, ident, response, encoding in replies:
            self._reply(key, ident, response, encoding)

    def _reply(self, key, ident, response, encoding='json'):
        if callable(getattr(self.transport, 'reply_rpc_value', None)):
            try:
                return self.transport.reply_rpc_value(key, ident, response, encoding)
            except (OverflowError, TypeError):
                pass  # JSON preserves values outside the packed integer/key domain.
        return self.transport.reply_rpc(key, ident, encode(response))

    def start(self):
        if self._started:
            return self
        keys = (self.key, self.rpc_key)
        self.transport.declare_rpc(self.key, self.secret_file, min(1024, self.max_pending+16))
        try:
            declare = getattr(self.transport, 'declare_rpc_local', self.transport.declare_rpc)
            declare(self.rpc_key, self.secret_file, min(1024, self.max_pending+16))
        except BaseException:
            self.transport.undeclare_rpc(self.key)
            raise
        self._started = True
        self._receiver = [threading.Thread(target=self._receive, args=(key,), name='r2r ROS requests', daemon=True) for key in keys]
        for thread in self._receiver:
            thread.start()
        return self

    def serve(self):
        self.start()
        try:
            while not self.stopped.is_set() and not self.cancelled():
                self.process_one(.1)
        finally:
            self.close()

    def process_one(self, timeout_s=.1):
        try:
            record, payload, handler = self.inbox.get(timeout=timeout_s)
        except queue.Empty:
            return False
        ident = record['request_id']
        if self.ledger.get(ident)['state'] in TERMINAL:
            return True
        context = RosInvocation(self, record)
        try:
            if not self.ledger.get(ident)['cancel_requested']:
                self.ledger.update(ident, state='EXECUTING')
            value = handler(payload, context)
            if isinstance(value, RosOutcome):
                self.ledger.update(ident, state=value.state, result=value.result, message=value.message)
            else:
                from .base import PrimitiveResult
                if isinstance(value, PrimitiveResult):
                    value = value.to_dict()
                    if (not isinstance(value, dict) or type(value.get('success')) is not bool
                            or not isinstance(value.get('message', ''), str)
                            or set(value) - {'success', 'message', 'data', 'checkpoint'}):
                        raise ValueError('invalid ROS handler result')
                elif isinstance(value, dict):
                    value = dict(success=True, message='OK', data=value)
                else:
                    raise ValueError('handler must return a data dictionary or context.result()')
                serialized_size(value)
                self.ledger.update(ident, state='SUCCEEDED' if value['success'] else 'ABORTED',
                                   result=value.get('data', {}), message=value.get('message', ''))
        except Exception as error:
            self.ledger.update(ident, state='ABORTED', message=str(error))
        finally:
            self._flush_waiters()
        return True

    def close(self):
        self.stopped.set()
        for thread in self._receiver or []:
            if threading.current_thread() is not thread:
                thread.join()
        self._flush_waiters(force=True)
        if self._started:
            self.transport.undeclare_rpc(self.key)
            self.transport.undeclare_rpc(self.rpc_key)
            self._started = False
        self.ledger.close()

    def __enter__(self):
        return self.start()

    def __exit__(self, *_):
        self.close()
