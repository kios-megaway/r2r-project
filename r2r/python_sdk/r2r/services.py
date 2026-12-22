"""Shared resident calls for ordinary Task steps.

Load weights in init()/before serve(). A request contains prompts and context,
not model loading options. Cancellation is scoped to an individual request and
is cooperative: returning a cancellation receipt does not attest a device stop.
"""
import threading
import queue
import time
from .stream_processing import StreamStopped
from .replica_stage_runtime import StageRequestCancelled
from .operations import OperationEndpoint, clone, identifier
from .invocation import InvocationContext, RequestValidationError, validate_invocation


class _RestartStream(Exception):
    pass


class _RequestCancelled(StageRequestCancelled):
    pass


class ServiceRequest(InvocationContext):
    """Compatibility name for the common invocation context of a service call."""
    def __init__(self, endpoint, request):
        self.replica_context = clone(request.get('replica_context', {}))
        self.affinity_key = self.replica_context.get('affinity_key', '')
        self.interface = request.get('interface', 'serve')
        self.service_id = request['service_id']
        self.replica_id = self.service_id
        self.instance_id = request['instance_id']
        super().__init__(activation=request.get('activation'),
            device_grants=request.get('device_grants'), session_id=request['session_id'],
            request_id=request['request_id'], operation_id=request['operation_id'],
            invocation=request.get('invocation'),
            cancelled=lambda ident=request['request_id']: endpoint.service_cancelled() or endpoint.request_cancelled(ident))


class ResidentService(OperationEndpoint):
    """OperationEndpoint with request-scoped cancellation/query and a serve loop.

    Runs one handler at a time in the existing Worker owner thread. Scheduler
    calls queue separately with a bounded admission wait. No model subprocess,
    retry of ambiguous calls, or automatic device command replay is introduced.
    """
    def __init__(self, primitive, channel=None, cancelled=None, **kwargs):
        if cancelled is None:
            import r2r
            cancelled = r2r.is_cancelled
        self.service_cancelled = cancelled
        self._control_lock = threading.Lock()
        self._cancelled_requests = set()
        self._control_subscribed = False
        self._state_inbox = queue.Queue(maxsize=32)
        self._state_subscribed = False
        self._state_history = {}
        self._state_versions = {}
        self._state_epochs = {}
        self._merge_cursor = 0
        self._state_policy = primitive.params.get('__replica_policy')
        self._execution_ms = None
        self._stream_inbox = queue.Queue(maxsize=8)
        self._replica_stream = None
        self._stream_subscribed = False
        self._stream_thread = None
        self._stream_stop = threading.Event()
        super().__init__(primitive, channel, cancelled=self._cancelled, **kwargs)

    def _request(self, raw):
        # Activation metadata is optional for legacy OperationEndpoint callers.
        # Validate it before admitting work, and include it in replay identity.
        try:
            request = clone(raw)
            if not isinstance(request, dict):
                return None
            replica_context = request.pop('replica_context', None)
            interface = request.pop('interface', 'serve')
            if interface not in ('serve', 'arbitrate'):
                return None
            activation = request.pop('activation', None)
            grants = request.pop('device_grants', None)
            invocation = request.pop('invocation', None)
            validated = super()._request(request)
            if validated is None:
                return None
            if self._state_policy is not None:
                if not isinstance(replica_context, dict) or set(replica_context) != {'affinity_key', 'version', 'epoch', 'state_format'}:
                    return None
                if (not isinstance(replica_context['affinity_key'], str) or len(replica_context['affinity_key']) > 256
                        or type(replica_context['version']) is not int or replica_context['version'] < 0
                        or type(replica_context['epoch']) is not int or replica_context['epoch'] < 1
                        or replica_context['state_format'] != self._state_policy['scheduling'].get('state_format', '')):
                    return None
                key = replica_context['affinity_key']
                policy = self._state_policy['scheduling']
                if policy.get('state_model', 'partitioned') == 'partitioned' and policy.get('stateful_handoff'):
                    if (replica_context['epoch'] < self._state_epochs.get(key, 1)
                            or replica_context['version'] != self._state_versions.get(key, 0)):
                        return None
                    self._state_epochs[key] = replica_context['epoch']
                validated['replica_context'] = replica_context
            elif replica_context is not None:
                return None
            validated['interface'] = interface
            if invocation is not None:
                validated['invocation'] = validate_invocation(invocation, self.session_id, request['request_id'])
            if activation is not None:
                if (not isinstance(activation, dict) or set(activation) != {
                        'session_id', 'scope_id', 'round', 'step_id', 'activation_id'}):
                    return None
                identifier(activation['scope_id'])
                identifier(activation['step_id'])
                if (activation['session_id'] != self.session_id
                        or activation['activation_id'] != self.session_id + '/' + request['request_id']
                        or type(activation['round']) is not int or not 1 <= activation['round'] <= 2147483647):
                    return None
                validated['activation'] = activation
            if grants is not None:
                from .cancellation import validate_device_grants
                if activation is None:
                    return None
                validated['device_grants'] = validate_device_grants(grants, activation['activation_id'])
            return validated
        except (ValueError, TypeError, KeyError):
            return None

    def receive(self, message):
        if getattr(self, '_maintenance_paused', False):
            # A coordinator may already have sent one request before observing
            # INITIALIZING. Retain it until READY; never run during setup/teardown.
            import queue
            try:
                message = clone(message)
                if (message.get('session_id') == self.session_id and
                        message.get('service_id') == self.service_id and
                        message.get('instance_id') == self.epoch):
                    self.inbox.put_nowait(message)
            except (ValueError, TypeError, AttributeError, queue.Full):
                pass
            return
        return super().receive(message)

    def request_cancelled(self, request_id):
        with self._control_lock:
            return request_id in self._cancelled_requests

    def _cancelled(self):
        active = self._active
        return self.service_cancelled() or (active is not None and self.request_cancelled(active[1]['request_id']))

    @property
    def control_topic(self):
        return self.root + '/control/' + self.service_id

    def start(self):
        try:
            self._control_subscribed = True
            if self.primitive.subscribe(self.control_topic, self.control) is False:
                raise RuntimeError('resident service control subscription failed')
            result = super().start()
            if self._state_policy is not None and self._state_policy['scheduling'].get('stream'):
                from .replica_stream import ReplicaStream
                self._replica_stream = ReplicaStream(self)
                if self._replica_stream.stage_mode:
                    from .replica_stage_runtime import ReplicaStageRouter
                    self.primitive._replica_stage_router = ReplicaStageRouter(
                        self.primitive, self._replica_stream)
                self._ready_metadata_provider = lambda: {'stream_status': self._replica_stream.status()}
                if self._replica_stream.processing is not None:
                    import r2r_worker_stream
                    r2r_worker_stream.set_replica_processing(self._replica_stream.processing)
            return result
        except BaseException:
            self.close()
            raise

    def control(self, message):
        try:
            message = clone(message)
            if (not isinstance(message, dict) or set(message) != {
                    'schema_version', 'session_id', 'service_id', 'instance_id', 'request_id', 'command'}
                    or message['schema_version'] != 'r2r.service.control.v1'
                    or message['session_id'] != self.session_id
                    or message['service_id'] != self.service_id
                    or message['instance_id'] != self.epoch):
                return
            request_id = message['request_id']
            if not isinstance(request_id, str) or not request_id or len(request_id) > 128:
                return
            if message['command'] == 'cancel':
                with self._control_lock:
                    if len(self._cancelled_requests) < 64:
                        self._cancelled_requests.add(request_id)
            elif message['command'] == 'query':
                # History stores settled immutable events. Never execute on query.
                previous = self.history.get(request_id)
                if previous is not None:
                    self._publish(previous[1])
        except (ValueError, TypeError, KeyError):
            return

    @property
    def state_command_topic(self):
        return self.root + '/state/' + self.service_id + '/command'

    def state_receive(self, message):
        # Transport threads enqueue; user state hooks stay on the Worker owner.
        try:
            message = clone(message)
            if (not isinstance(message, dict) or message.get('schema_version') != 'r2r.state.v1'
                    or message.get('session_id') != self.session_id or message.get('service_id') != self.service_id
                    or message.get('instance_id') != self.epoch
                    or message.get('token') != self._state_policy['token']):
                return
            self._state_inbox.put_nowait(message)
        except (ValueError, TypeError, AttributeError, queue.Full):
            return

    def _state_control(self):
        from .replica_state import StateContext
        try:
            message = self._state_inbox.get_nowait()
        except queue.Empty:
            return
        correlation = message.get('correlation_id')
        if not isinstance(correlation, str) or not 1 <= len(correlation) <= 256:
            return
        if correlation in self._state_history:
            self._publish_state(self._state_history[correlation])
            return
        event = dict(schema_version='r2r.state.v1', session_id=self.session_id,
                     service_id=self.service_id, instance_id=self.epoch, correlation_id=correlation)
        try:
            fields = message.get('context', {})
            if (not isinstance(fields, dict) or type(fields.get('version', 0)) is not int
                    or fields.get('version', 0) < 0 or type(fields.get('epoch', 1)) is not int
                    or fields.get('epoch', 1) < 1 or not isinstance(fields.get('affinity_key', ''), str)):
                raise ValueError('invalid state identity')
            context = StateContext(affinity_key=fields.get('affinity_key', ''),
                version=fields.get('version', 0), epoch=fields.get('epoch', 1),
                state_format=self._state_policy['scheduling'].get('state_format', ''),
                request_id=fields.get('request_id', ''), replica_id=self.service_id,
                update_id=fields.get('update_id', ''))
            command = message.get('command')
            key = context.affinity_key
            if command in ('export', 'import') and (context.version < self._state_versions.get(key, 0)
                    or context.epoch < self._state_epochs.get(key, 1)):
                raise ValueError('stale state snapshot')
            if command == 'export':
                value = clone(self.primitive.export_state(context))
                if not isinstance(value, dict):
                    raise ValueError('export_state must return a JSON object')
                self._state_versions[key] = context.version
                self._state_epochs[key] = context.epoch
            elif command == 'import':
                state = clone(fields['state'])
                if not isinstance(state, dict):
                    raise ValueError('import_state requires a JSON object')
                self.primitive.import_state(state, context)
                self._state_versions[key] = context.version
                self._state_epochs[key] = context.epoch
                if self._state_policy['scheduling'].get('state_model') == 'mergeable':
                    self._merge_cursor = context.version
                value = dict(version=context.version, epoch=context.epoch)
            elif command == 'delta':
                value = clone(self.primitive.export_delta(context))
                if not isinstance(value, dict):
                    raise ValueError('export_delta must return a JSON object')
            elif command == 'merge':
                if self._state_policy['scheduling'].get('state_model') != 'mergeable':
                    raise ValueError('merge requires state_model=mergeable')
                if context.version > self._merge_cursor:
                    if context.version != self._merge_cursor + 1:
                        raise ValueError('state delta gap; import a snapshot before resuming')
                    self.primitive.merge_state(clone(fields['delta']), context)
                    self._merge_cursor = context.version
                value = dict(version=self._merge_cursor)
            else:
                raise ValueError('unsupported state command')
            event.update(success=True, data=value)
            clone(event)
        except Exception as error:
            event.update(success=False, error=type(error).__name__, data={})
        self._state_history[correlation] = event
        if len(self._state_history) > 128:
            del self._state_history[next(iter(self._state_history))]
        self._publish_state(event)

    def _stream_receive(self, message):
        try:
            message = clone(message)
            if (not isinstance(message, dict) or message.get('schema_version') != 'r2r.replica_stream.topology.v1'
                    or message.get('token') != self._state_policy['token']
                    or message.get('instance_id') != self.epoch):
                return
            self._stream_inbox.put_nowait(message)
        except (ValueError, TypeError, AttributeError, queue.Full):
            return

    def _publish_state(self, event):
        if not self.primitive.publish(self.root + '/state/events', clone(event)):
            raise RuntimeError('state acknowledgement publish failed')

    def _publish(self, event):
        if self._execution_ms is not None and event.get('status') in ('OPERATION_COMPLETED', 'OPERATION_FAILED', 'OPERATION_CANCELLED'):
            event['execution_ms'] = self._execution_ms
        return super()._publish(event)

    def complete(self, request, **kwargs):
        result = super().complete(request, **kwargs)
        with self._control_lock:
            self._cancelled_requests.discard(request['request_id'])
        return result

    def serve(self, handler, *, lifecycle=None, initial_ready=True):
        """After loading resources, serve handler(payload, ServiceRequest)."""
        if self.primitive.params.get('__debug_trace', False):
            from .trace import invocation_trace
            original_handler = handler
            def handler(payload, context):
                with invocation_trace(context):
                    return original_handler(payload, context)
        if self._replica_stream is not None:
            topic = 'r2r/replica_stream/' + self.session_id + '/' + self._state_policy['token'] + '/control/' + self.service_id
            self._stream_subscribed = True
            if self.primitive.subscribe(topic, self._stream_receive) is False:
                raise RuntimeError('replica stream topology subscription failed')
        if self._state_policy is not None:
            self._state_subscribed = True
            if self.primitive.subscribe(self.state_command_topic, self.state_receive) is False:
                raise RuntimeError('state command subscription failed')
        if initial_ready:
            self.ready()
        else:
            self._maintenance_paused = True
        stream = self._replica_stream
        processing = stream.processing if stream else None
        if self.primitive.params.get('__replica_stage_only') is True:
            if stream is None:
                raise RuntimeError('stage-only replica requires the replica Stream transport')
            self._stream_thread = threading.Thread(target=self._stream_io, name='r2r-stage-io')
            self._stream_thread.start()
            try:
                while not self.service_cancelled():
                    if getattr(self, '_stage_io_error', None) is not None:
                        raise self._stage_io_error
                    if lifecycle is not None and not lifecycle.maintain(self):
                        time.sleep(.05)
                        continue
                    self._state_control()
                    worked = bool(stream.run_stage_jobs())
                    if not worked:
                        time.sleep(.001)
            finally:
                self._stream_stop.set()
                self._stream_thread.join()
                self._stream_thread = None
            return
        stage_enabled = bool(stream and stream.stage_mode)
        from .base import R2RPrimitiveBase
        stage_execute = stage_enabled and type(self.primitive).execute is not R2RPrimitiveBase.execute
        self._stage_lifecycle = lifecycle
        self._stage_handler = handler
        self._stage_poll_at = 0
        if processing:
            from .base import R2RPrimitiveBase
            execute = type(self.primitive).execute is not R2RPrimitiveBase.execute
            self._stream_thread = threading.Thread(target=self._stream_io, name='r2r-stream-io')
            self._stream_thread.start()

            def between_frames():
                if self.service_cancelled():
                    raise StreamStopped()
                stream.apply_merges()
                if self._active is not None:
                    if self._cancelled():
                        raise _RequestCancelled()
                    return
                if lifecycle is not None and lifecycle.operation and lifecycle.operation['status'] == 'PENDING':
                    raise _RestartStream()
                self._state_control()
                if execute and processing:
                    self._serve_one(handler, lifecycle, 0)

            if processing is not None:
                processing.safe_point = between_frames
        try:
            while not self.service_cancelled():
                if lifecycle is not None and not lifecycle.maintain(self):
                    time.sleep(.05)
                    continue
                if self._state_policy is not None:
                    self._state_control()
                if processing:
                    if processing.error:
                        raise processing.error
                    if not execute:
                        stream.apply_merges()
                        self._serve_one(handler, lifecycle, 50)
                        continue
                    try:
                        self.primitive.execute()
                    except _RestartStream:
                        continue
                    if not self.service_cancelled():
                        raise RuntimeError('Stream execute() returned while the service was active')
                    break
                if stage_execute:
                    try:
                        self.primitive.execute()
                    except _RestartStream:
                        continue
                    if not self.service_cancelled():
                        raise RuntimeError('Stream execute() returned while the service was active')
                    break
                if stream and (not stage_enabled or self._stream_thread is None):
                    self._poll_stream()
                    if (stage_enabled and self._stream_thread is None
                            and set(stream.members) - {stream.member}):
                        self._stream_stop.clear()
                        self._stream_thread = threading.Thread(
                            target=self._stream_io, name='r2r-stream-io')
                        self._stream_thread.start()
                self._serve_one(handler, lifecycle, 10 if stream else 100)
        except StreamStopped:
            if not self.service_cancelled():
                raise
        finally:
            if processing or self._stream_thread is not None:
                if processing is not None:
                    processing.close()
                self._stream_stop.set()
                if self._stream_thread is not None:
                    self._stream_thread.join()
                    self._stream_thread = None

    def _stage_safe_point(self):
        from .stream_processing import StreamStopped
        if self.service_cancelled():
            raise StreamStopped()
        if self._active is not None and self._cancelled():
            raise _RequestCancelled()
        if self._stream_thread is None:
            now = self.clock()
            if now >= self._stage_poll_at:
                self._stage_poll_at = now + .025
                self._poll_stream()
                if self.state in ('READY', 'BUSY') and now - self.last_ready >= .23:
                    self.emit('STREAM_STATUS', stream_status=self._replica_stream.status())
                if set(self._replica_stream.members) - {self._replica_stream.member}:
                    self._stream_stop.clear()
                    self._stream_thread = threading.Thread(target=self._stream_io, name='r2r-stream-io')
                    self._stream_thread.start()
        if getattr(self, '_stage_io_error', None) is not None:
            raise self._stage_io_error
        if self._active is None:
            lifecycle = self._stage_lifecycle
            if lifecycle is not None and lifecycle.operation and lifecycle.operation['status'] == 'PENDING':
                raise _RestartStream()
            self._state_control()
            self._serve_one(self._stage_handler, lifecycle, 0)

    def _poll_stream(self):
        try:
            self._replica_stream.topology(self._stream_inbox.get_nowait())
        except queue.Empty:
            pass
        return self._replica_stream.poll()

    def _stream_io(self):
        stream = self._replica_stream
        heartbeat = self.clock()
        try:
            while not self._stream_stop.is_set():
                worked = self._poll_stream()
                if self.clock() >= heartbeat:
                    if self.state in ('READY', 'BUSY') and self.clock() - self.last_ready >= .23:
                        self.emit('STREAM_STATUS', stream_status=stream.status())
                    heartbeat = self.clock() + .25
                if not worked:
                    self._stream_stop.wait(.002)
        except BaseException as error:
            self._stage_io_error = error
            if stream.processing is not None:
                stream.processing.close(error)
            with stream.stage_lock:
                for future in list(stream.stage_futures.values()):
                    if not future.done():
                        future.set_exception(error)

    def ready(self, **fields):
        if self._replica_stream is not None:
            fields.setdefault('stream_status', self._replica_stream.status())
        return super().ready(**fields)

    def _serve_one(self, handler, lifecycle, timeout):
        request = self.next_request() if timeout == 100 else self.next_request(timeout)
        if request is None:
            return
        context = ServiceRequest(self, request)
        if self.primitive.params.get('__debug_trace', False) and lifecycle is not None:
            context.generation = lifecycle.generation
        if lifecycle is not None:
            lifecycle.transition('RUNNING')
        started = time.monotonic()
        self._execution_ms = None
        try:
            data = handler(request['payload'], context)
            if self._replica_stream and self._replica_stream.processing and self._replica_stream.processing.active is not None:
                raise RuntimeError('serve() returned before completing its Stream input')
            self._execution_ms = (time.monotonic() - started) * 1000
        except _RequestCancelled:
            self.complete(request, success=False, message='request cancelled while waiting for Stream input')
            if lifecycle is not None:
                lifecycle.transition('READY')
            return
        except Exception as error:
            if context.interface != 'arbitrate' and not isinstance(error, RequestValidationError):
                raise
            # Invalid input has not entered the handler. Other service faults
            # still terminate the owner; no failure attests a device stop.
            self.complete(request, success=False, message=type(error).__name__ + ': ' + str(error))
            if lifecycle is not None:
                lifecycle.transition('READY')
            return
        from .base import PrimitiveResult
        if isinstance(data, PrimitiveResult):
            from .invocation import handler_result
            self.complete(request, **handler_result(data))
        else:
            self.complete(request, data=data)
        self._execution_ms = None
        if lifecycle is not None:
            lifecycle.transition('READY')

    def close(self):
        try:
            if self._replica_stream is not None and self._replica_stream.processing is not None:
                import r2r_worker_stream
                r2r_worker_stream.set_replica_processing(None)
                self._replica_stream.processing.close()
            if self._stream_thread is not None:
                self._stream_stop.set()
                self._stream_thread.join()
                self._stream_thread = None
            if self._stream_subscribed:
                self._stream_subscribed = False
                self.primitive.unsubscribe('r2r/replica_stream/' + self.session_id + '/' + self._state_policy['token'] + '/control/' + self.service_id)
            if self._replica_stream is not None:
                self._replica_stream.close()
                self._replica_stream = None
            if self._state_subscribed:
                self._state_subscribed = False
                self.primitive.unsubscribe(self.state_command_topic)
            if self._control_subscribed:
                self._control_subscribed = False
                self.primitive.unsubscribe(self.control_topic)
        finally:
            super().close()
