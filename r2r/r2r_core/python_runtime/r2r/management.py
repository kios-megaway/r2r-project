"""Developer management clients. All mutations are single attempt, never replayed."""
import json
import socket
import struct
import time
import uuid
from ._local_auth import load_local_token


class DaemonError(RuntimeError):
    def __init__(self, response):
        error = response.get('error') or {}
        details = response.get('data')
        self.response = dict(details if isinstance(details, dict) else {}, **response) if 'success' in response else dict(response)
        self.response.setdefault('code', error.get('code', 'COMMAND_FAILED'))
        self.code = self.response['code']
        self.details = error.get('details', details)
        self.retryable = bool(error.get('retryable', False))
        super().__init__(error.get('message') or response.get('message') or self.code)


# Compatibility: existing handlers catch the same exception type.
StepManagementError = DaemonError


class DaemonClient:
    def __init__(self, *, socket_path='/tmp/r2r_daemon.sock', url=None, token=None, timeout=3):
        if timeout <= 0:
            raise ValueError('timeout must be positive')
        if url is not None:
            from urllib.parse import urlsplit
            parsed = urlsplit(url)
            if parsed.scheme not in ('ws', 'wss') or not parsed.hostname or parsed.username or parsed.password or parsed.fragment:
                raise ValueError('url must be a ws:// or wss:// endpoint without embedded credentials or fragment')
        self.socket_path, self.url, self.token, self.timeout = socket_path, url, token, timeout

    def scheduler_migrate(self, *, session_id, service_id, affinity_key, target_replica):
        """Move one idle state partition after target import acknowledgement."""
        return self.call("scheduler_migrate", dict(session_id=session_id, service_id=service_id,
            affinity_key=affinity_key, target_replica=target_replica))

    def scheduler_route_stream(self, *, session_id, service_id, target_replica=None):
        """Route new frames to a READY replica, or restore pool routing with None."""
        return self.call("scheduler_migrate", dict(scope="stream", session_id=session_id,
            service_id=service_id, target_replica=target_replica))

    def scheduler_status(self, *, offset=0, limit=64):
        """Return versioned Worker execution profiles and scheduler activation state."""
        return self.call("scheduler_status", dict(offset=offset, limit=limit))

    def network_status(self):
        """Cached network diagnostics; never starts foreground probes.

        Unknown/stale metrics are null. probe_loss_rate is the recent RPC probe
        failure ratio; throughput_mbps is observed transfer/RPC goodput, not link capacity.
        """
        return self.call("network_status")

    def resource_snapshot(self, *, session_id="", step_id="", node_uid="", offset=0, limit=256):
        """Sample live processes on demand; shared cache is at least one second.

        CPU is percent per core. Step RSS includes worker caches; null means
        unavailable or unattributed. This does not enable session debugging.
        """
        return self.call("resource_snapshot", dict(session_id=session_id, step_id=step_id, node_uid=node_uid, offset=offset, limit=limit))

    def call(self, command, params=None, *, request_id=None):
        """One attempt; no hidden mutation retries. request_id correlates transport."""
        params = dict(params or {})
        token = self.token if self.token is not None else load_local_token(self.url or self.socket_path)
        if token:
            params['__token'] = token
        correlation = request_id or uuid.uuid4().hex
        body = json.dumps(dict(schema_version='r2r.api.request.v1', command=command, params=params, request_id=correlation)).encode()
        if self.url is not None:
            return self._call_websocket(body, correlation)
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(self.timeout)
            sock.connect(self.socket_path)
            sock.sendall(struct.pack('!I', len(body)) + body)
            def read(size):
                out = b''
                while len(out) < size:
                    chunk = sock.recv(size - len(out))
                    if not chunk:
                        raise ConnectionError('daemon closed step management response')
                    out += chunk
                return out
            while True:
                size = struct.unpack('!I', read(4))[0]
                if size > 4 * 1048576:
                    raise ValueError('oversized daemon response')
                response = json.loads(read(size))
                if not isinstance(response, dict):
                    raise ValueError('daemon response must be an object')
                if response.get('request_id') not in (None, '', correlation):
                    raise ValueError('daemon response correlation mismatch')
                if not response.get('success'):
                    raise DaemonError(response)
                data = response['data']
                if isinstance(data, dict):
                    if data.get('accepted') is False:
                        raise StepManagementError(data)
                    if data.get('is_final') is False:
                        continue
                return data

    def _call_websocket(self, body, correlation):
        # A fresh connection bounds each operation and never replays mutations.
        try:
            from websockets.sync.client import connect
        except ImportError as error:
            raise ImportError('WebSocket management requires r2r-sdk[websocket] (websockets>=12)') from error
        deadline = time.monotonic() + self.timeout
        with connect(self.url, subprotocols=['r2r-protocol'], open_timeout=self.timeout,
                     close_timeout=min(self.timeout, 1), max_size=4 * 1048576) as peer:
            peer.send(body.decode('utf-8'))
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError('daemon WebSocket response timed out')
                response = json.loads(peer.recv(timeout=remaining))
                if not isinstance(response, dict):
                    raise ValueError('daemon response must be an object')
                # Notifications and responses to other IDs are not this command's result.
                if response.get('request_id') != correlation:
                    continue
                if not response.get('success'):
                    raise DaemonError(response)
                data = response['data']
                if isinstance(data, dict):
                    if data.get('accepted') is False:
                        raise StepManagementError(data)
                    if data.get('is_final') is False:
                        continue
                return data

class TaskClient(DaemonClient):
    """Manage many task definitions without reloading workers or the SDK.

    Runtime edits affect future sessions only. No mutation is automatically retried.
    File reload replaces definitions from remembered sources; inline edits are local.
    """
    def __init__(self, *, timeout=60, **options):
        super().__init__(timeout=timeout, **options)

    def validate(self, plan):
        """Static checks only. Inspect returned valid/issues even on command success."""
        return self.call('validate_plan', dict(plan=plan))

    def list(self):
        return self.call('task_list')

    def get(self, task_id):
        return self.call('task_get', dict(task_id=task_id))

    def _revision(self, expected):
        return (self.list() if expected is None else expected)['revision']

    def load(self, source, *, expected=None):
        return self.call('task_load', dict(source=str(source), expected_revision=self._revision(expected)))

    def reload(self, *, expected=None):
        return self.call('task_reload', dict(expected_revision=self._revision(expected)))

    def register(self, plan, *, expected=None):
        """Insert/update by plan.id; generate a UUID before submission when omitted."""
        import copy
        value = copy.deepcopy(plan)
        value.setdefault('id', str(uuid.uuid4()))
        return self.call('task_register', dict(plan=value, expected_revision=self._revision(expected)))

    def remove(self, task_id, *, expected=None):
        return self.call('task_remove', dict(task_id=task_id, expected_revision=self._revision(expected)))

    def run(self, task_id, params=None, *, expected=None, debug=None, run_request_id=None):
        """Start a captured definition and return its session_id; never retries."""
        options = dict(task_id=task_id, params={} if params is None else params,
            expected_revision=self._revision(expected))
        if debug is not None:
            options['debug'] = debug
        if run_request_id is not None:
            options['run_request_id'] = run_request_id
        return self.call('task_run', options)

    def lookup_run(self, run_request_id):
        """Recover the original receipt after response loss; never replays actions."""
        return self.call('task_run_lookup', dict(run_request_id=run_request_id))


class CapabilityClient(DaemonClient):
    """Discover real primitive contracts; list is lazy unless warm=True."""
    def __init__(self, *, timeout=60, **options):
        super().__init__(timeout=timeout, **options)

    def primitives(self, *, warm=False):
        return self.call('list_primitives', dict(warm=warm))

    def describe(self, primitive_id):
        value = self.call('describe_primitive', dict(primitive_id=primitive_id))
        return {key: item for key, item in value.items() if key != 'is_final'}

    def catalog(self, *, node_uid=None, session_id=None, scope_path='/task', after='', limit=64, primitive_id=None):
        params = dict(after=after, limit=limit)
        if node_uid is not None:
            params['node_uid'] = node_uid
        if session_id is not None:
            params.update(session_id=session_id, scope_path=scope_path)
        if primitive_id is not None:
            params['primitive_id'] = primitive_id
        return self.call('capability_catalog', params)

    def export(self):
        """Capture complete contracts for offline coding and deployment review."""
        from .contracts import export_contracts
        catalog = self.call('list_primitives', dict(warm=True, include_types=True))
        return export_contracts(catalog['primitives'], message_types=catalog.get('message_types'))

    def lock(self, plan):
        """Generate a locked plan from a dictionary or an existing task ID."""
        from .contracts import lock_plan, referenced_primitives
        if isinstance(plan, str):
            plan = self.call('task_get', dict(task_id=plan))['task']['plan']
        contracts = {}
        defaults = {}
        for ident in referenced_primitives(plan):
            spec = self.describe(ident)
            key = (spec['id'], spec['version'])
            if '@' not in ident:
                defaults[spec['id']] = spec['version']
            if key in contracts and contracts[key] != spec:
                raise ValueError('primitive declaration changed while locking: ' + ident)
            contracts[key] = spec
        return lock_plan(plan, list(contracts.values()), default_versions=defaults)

    def nodes(self):
        return self.call('list_nodes')

    def status(self):
        return self.call('status')


class SessionClient(DaemonClient):
    """Manage executions without implicit cancellation, retries or hardware replay."""
    TERMINAL = frozenset(('COMPLETED', 'FAILED', 'CANCELLED', 'INTERRUPTED'))

    def list(self, *, limit=20):
        return self.call('list_sessions', dict(limit=limit))

    def get(self, session_id, *, include_events=False):
        return self.call('session_report', dict(session_id=session_id, include_events=include_events))

    def trace(self, session_id, *, after=0, limit=100, include_data=False, through=None):
        params = dict(session_id=session_id, after=after, limit=limit, include_data=include_data)
        if through is not None:
            params['through'] = through
        return self.call('session_trace', params)

    def inspect(self, session_id, *, include_data=False):
        """Read live queues/services; include_data adds bounded latest source samples."""
        params = dict(session_id=session_id)
        if include_data:
            params['include_data'] = True
        return self.call('session_inspect', params)

    def conversation_status(self, session_id, *, scope_path='/task'):
        return self.call('conversation_status', dict(session_id=session_id, scope_path=scope_path))

    def conversation_snapshot(self, session_id, *, scope_path='/task'):
        return self.call('conversation_snapshot', dict(session_id=session_id, scope_path=scope_path))

    def conversation_events(self, session_id, *, after=0, limit=100):
        return self.call('conversation_events', dict(session_id=session_id, after=after, limit=limit))

    def conversation_reply(self, session_id, source, text, *, event_id, clarification_id=None):
        """Submit text to a configured source; event_id deduplicates retries."""
        params = dict(session_id=session_id, source=source, text=text, event_id=event_id)
        if clarification_id is not None:
            params['clarification_id'] = clarification_id
        return self.call('conversation_reply', params)

    def conversation_reset(self, session_id, *, request_id, expected_input_revision):
        return self.call('conversation_reset', dict(session_id=session_id, request_id=request_id,
                         expected_input_revision=expected_input_revision))

    def conversation_output_receipt(self, session_id, output_id, status):
        return self.call('conversation_output_receipt', dict(session_id=session_id, output_id=output_id, status=status))

    def arbitration_describe(self, session_id, *, scope_path='/task', after='', limit=64, details=True):
        """Page the complete, cached Intent contract; contract_sha256 identifies all pages."""
        value = self.call('arbitration_describe', dict(session_id=session_id, scope_path=scope_path,
                          after=after, limit=limit, details=details))
        return {key: item for key, item in value.items() if key != 'is_final'}

    def steps(self, session_id):
        return self.call('step_list', dict(session_id=session_id))

    def events(self, session_id, *, after=0, limit=100):
        """Read one bounded journal page. after is a cursor, not event_id/sequence."""
        return self.call('session_events', dict(session_id=session_id, after=after, limit=limit))

    def snapshot(self, session_id, *, offset=0, limit=100, expected_cursor=None, include_runtime=False):
        """Atomic state collections plus cursor; page all with the same offset."""
        params = dict(session_id=session_id, offset=offset, limit=limit, include_runtime=include_runtime)
        if expected_cursor is not None:
            params['expected_cursor'] = expected_cursor
        return self.call('session_snapshot', params)

    def capture_channels(self, session_id):
        """Enumerate active session output channels without enabling capture."""
        return self.call('channel_capture', dict(action='channels', session_id=session_id))

    def capture_start(self, session_id, channels, *, duration_ms=10000, max_hz=30,
                      max_sample_bytes=65536, max_storage_bytes=67108864,
                      max_frames=100000, queue_bytes=4194304, capture_blobs=True):
        """Start bounded, receive-time aligned capture of selected output channels."""
        return self.call('channel_capture', dict(action='start', session_id=session_id,
            channels=channels, duration_ms=duration_ms, max_hz=max_hz,
            max_sample_bytes=max_sample_bytes, max_storage_bytes=max_storage_bytes,
            max_frames=max_frames, queue_bytes=queue_bytes, capture_blobs=capture_blobs))

    def capture_list(self, *, session_id=None, offset=0, limit=50):
        params = dict(action='list', offset=offset, limit=limit)
        if session_id is not None:
            params['session_id'] = session_id
        return self.call('channel_capture', params)

    def capture_status(self, capture_id):
        return self.call('channel_capture', dict(action='status', capture_id=capture_id))

    def capture_stop(self, capture_id):
        """Stop accepting, drain queued frames, finalize files; safe to repeat."""
        return self.call('channel_capture', dict(action='stop', capture_id=capture_id))

    def capture_read(self, capture_id, *, after=0, limit=100):
        return self.call('channel_capture', dict(action='read', capture_id=capture_id, after=after, limit=limit))

    def capture_data(self, capture_id, *, offset=0, limit=65536):
        return self.call('channel_capture', dict(action='data', capture_id=capture_id, offset=offset, limit=limit))

    def capture_delete(self, capture_id):
        return self.call('channel_capture', dict(action='delete', capture_id=capture_id))

    def capture_export(self, capture_id, destination=None):
        """Export finalized manifest/index/data as TAR, with bounded chunk reads.

        A path is created exclusively and installed only after size and SHA-256
        verification. Passing a binary writer streams to it without owning it.
        """
        result = self.call('channel_capture', dict(action='export', capture_id=capture_id))
        if destination is None:
            return result
        from .capture import download_capture
        return download_capture(self.call, capture_id, result, destination)

    def io(self, session_id, *, action='describe', **params):
        return self.call('session_io', dict(session_id=session_id, action=action, **params))

    def stream_sample(self, session_id, step_id, port, *, timeout_ms=1000, max_bytes=65536):
        """Tap one new Zenoh output sample; preserves business consumers' queues."""
        return self.call('session_stream', dict(session_id=session_id, step_id=step_id, port=port,
            timeout_ms=timeout_ms, max_bytes=max_bytes))

    def payload(self, session_id, cursor, *, offset=0, limit=65536):
        """Bounded hex bytes of an event's UTF-8 JSON; follow next_offset."""
        return self.call('session_payload', dict(session_id=session_id, cursor=cursor, offset=offset, limit=limit))

    def artifact(self, artifact_id, *, offset=0, limit=65536):
        """Bounded hex bytes of a captured Blob on this node."""
        return self.call('session_artifact', dict(artifact_id=artifact_id, offset=offset, limit=limit))

    def debug(self, session_id):
        return self.call('session_debug', dict(session_id=session_id))

    def _debug_control(self, session_id, action, expected=None, request_id=None, **params):
        params['request_id'] = request_id or str(uuid.uuid4())
        if expected is not None:
            params['expected_revision'] = expected['revision'] if isinstance(expected, dict) else expected
        return self.call('session_debug', dict(session_id=session_id, action=action, **params))

    def pause(self, session_id, *, expected=None, request_id=None):
        """Stop admission; in-flight calls drain before state becomes PAUSED."""
        return self._debug_control(session_id, 'pause', expected, request_id)

    def resume(self, session_id, *, expected=None, request_id=None):
        return self._debug_control(session_id, 'continue', expected, request_id)

    def step(self, session_id, *, step_id=None, expected=None, request_id=None):
        """Admit exactly one ready executable node; structural groups expand."""
        return self._debug_control(session_id, 'step', expected, request_id, **({} if step_id is None else dict(step_id=step_id)))

    def breakpoints(self, session_id, step_ids, *, expected=None, request_id=None):
        return self._debug_control(session_id, 'breakpoints', expected, request_id, breakpoints=list(step_ids))

    def logs(self, session_id, *, after=0, limit=100):
        return self.call('session_logs', dict(session_id=session_id, after=after, limit=limit))

    def send_event(self, session_id, source, data, *, event_id=None,
                   event_type=None, timestamp_ms=None, correlation=None):
        """Admit a small JSON event. Preserve event_id and envelope to retry manually."""
        event = dict(event_id=event_id or str(uuid.uuid4()), data=data)
        for key, value in (('type', event_type), ('timestamp_ms', timestamp_ms), ('correlation', correlation)):
            if value is not None:
                event[key] = value
        return self.call('task_event', dict(session_id=session_id, source=source, event=event))

    def cancel(self, session_id, *, force=False):
        """Request cooperative cancellation; check summary.stop_confirmation for a distributed session."""
        return self.call('cancel', dict(session_id=session_id, force=force))

    def device_actions(self, *, activation_id=None):
        params = {} if activation_id is None else dict(activation_id=activation_id)
        return self.call('task_devices', params)

    def query_device(self, activation_id):
        return self.call('query_task_device', dict(activation_id=activation_id))

    def reconcile_device(self, activation_id, receipt):
        """Submit a verified controller receipt. Never assumes timeout means stopped."""
        return self.call('reconcile_task_device', dict(activation_id=activation_id, receipt=receipt))

    def watch(self, session_id, *, after=0, timeout=None, interval=.25, limit=100):
        """Yield event pages until terminal/drained. Includes gap/next_cursor metadata.

        Reconnect by passing the last page's next_cursor; no separate event broker.
        A gap requires a fresh snapshot. Timeout never cancels the session.
        """
        if interval <= 0 or (timeout is not None and timeout < 0):
            raise ValueError('interval must be positive and timeout nonnegative')
        deadline = None if timeout is None else time.monotonic() + timeout
        cursor = after
        while True:
            if deadline is not None and time.monotonic() >= deadline:
                raise TimeoutError('session observation timed out; execution is unchanged')
            page = self.events(session_id, after=cursor, limit=limit)
            yield page
            cursor = page['next_cursor']
            if page['has_more']:
                continue
            report = self.get(session_id)
            if report['summary']['status'] in self.TERMINAL and report['summary'].get('stop_confirmation') != 'PENDING':
                # Terminal may have arrived after the preceding page was captured.
                tail = self.events(session_id, after=cursor, limit=limit)
                if tail['events'] or tail['gap']:
                    yield tail
                    cursor = tail['next_cursor']
                    if tail['has_more']:
                        continue
                return
            delay = interval if deadline is None else min(interval, max(0, deadline - time.monotonic()))
            time.sleep(delay)

    def wait(self, session_id, *, timeout=30, interval=.1):
        """Return report at any terminal status; inspect summary.status for success."""
        if timeout < 0 or interval <= 0:
            raise ValueError('timeout must be nonnegative and interval positive')
        deadline = time.monotonic() + timeout
        while True:
            report = self.get(session_id)
            if report['summary']['status'] in self.TERMINAL:
                return report
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError('session still running; query it before any new action')
            time.sleep(min(interval, remaining))


class ResourceClient(DaemonClient):
    """Installed package management on one node; import does not load a model."""
    def __init__(self, *, timeout=300, **options):
        super().__init__(timeout=timeout, **options)

    def import_package(self, source, *, request_id=None):
        return self.call('resource_import', dict(source=str(source), request_id=request_id or uuid.uuid4().hex))

    def list(self, *, offset=0, limit=100):
        return self.call('resource_list', dict(offset=offset, limit=limit))

    def get(self, package_id):
        return self.call('resource_get', dict(package_id=package_id))


class StepClient(DaemonClient):
    def __init__(self, session_id, step_id, **options):
        super().__init__(**options)
        self.session_id, self.step_id = session_id, step_id

    def _call(self, command, params):
        return self.call(command, dict(params, session_id=self.session_id, step_id=self.step_id))

    def bind_resource(self, field, package_id, *, expected, request_id=None):
        """Stage one resource field, preserving other config; restart applies it."""
        return self._call('step_bind_resource', dict(field=field, package_id=package_id,
            instance_id=expected['instance_id'], expected_revision=expected['desired_revision'],
            request_id=request_id or uuid.uuid4().hex))

    def get(self):
        """Return live state, or a journal snapshot with live=False after exit."""
        data = self._call('step_get', {})
        return dict(data['state'], live=data.get('live', False))

    def children(self):
        """Direct execution children; the same method works for leaves (empty)."""
        return [row for row in self.call('step_list', {'session_id': self.session_id})['steps']
                if row.get('parent_step_id') == self.step_id]

    def configure(self, config, *, expected, request_id=None):
        """Replace the desired configuration; no hardware is changed here."""
        return self._call('step_configure', dict(config=config,
            instance_id=expected['instance_id'], expected_revision=expected['desired_revision'],
            request_id=request_id or uuid.uuid4().hex))

    def restart(self, *, expected, request_id=None):
        """Queue a restart at the next idle point; never cancel/replay an action."""
        return self._call('step_restart', dict(instance_id=expected['instance_id'],
            expected_revision=expected['desired_revision'], expected_generation=expected['generation'],
            request_id=request_id or uuid.uuid4().hex))

    def wait(self, operation_id, *, timeout=30, interval=.1):
        """Poll an accepted restart; timeout never cancels it or means it failed."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            state = self.get()
            operation = state.get('operation') or {}
            if not state.get('live', True):
                raise StepManagementError(dict(code='STATE_UNAVAILABLE', state=state))
            if operation.get('request_id') == operation_id:
                if operation['status'] == 'SUCCEEDED':
                    return state
                if operation['status'] in ('FAILED', 'CANCELLED'):
                    raise StepManagementError(dict(code=operation['status'], state=state))
            time.sleep(min(interval, max(0, deadline - time.monotonic())))
        raise TimeoutError('restart outcome still pending; use step_get before retrying')
