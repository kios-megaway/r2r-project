"""Owner-thread configuration and restart, with a read-only transport snapshot.

Management never invokes application hooks from the transport callback. A restart
waits for the current request to settle and never replays a physical action.
"""
from collections import OrderedDict
import copy
import json
import threading
import time
import uuid

from .request_contract import normalize_value, validate_schema


def configuration(spec, value):
    schema = spec.get('config_schema')
    if schema is None:
        raise ValueError('primitive has no config_schema')
    validate_schema(schema, 'config_schema')
    if schema.get('type') != 'object':
        raise ValueError('config_schema.type must be object')
    result = normalize_value(value, schema, 'config')
    if len(json.dumps(result, allow_nan=False).encode()) > 16384:
        raise ValueError('config exceeds 16 KiB')
    return result


class StepLifecycle:
    """One runtime owner; revisions and queued operations survive resource restart."""
    def __init__(self, primitive, *, resident=False):
        self.primitive = primitive
        self.resident = resident
        self.session_id = getattr(primitive, '_session_id', '')
        self.step_id = getattr(primitive, '_step_id', '')
        self.instance_id = uuid.uuid4().hex
        self.root = 'step_management/' + self.session_id + '/' + self.step_id
        self.spec = getattr(type(primitive), '__r2r_spec__', {})
        self.lock = threading.RLock()
        self.state = 'INITIALIZING'
        self.generation = 0
        self.desired_revision = 1
        self.applied_revision = 0
        self.desired = configuration(self.spec, primitive.params.get('config', {})) if 'config_schema' in self.spec else {}
        self.applied = {}
        self.error = None
        self.health = dict(healthy=True, details={})
        self.operation = None
        self.history = OrderedDict()
        self.closed = False
        self.subscribed = False
        self.initialized = False
        self.cleanup_failed = getattr(primitive, '_lifecycle_cleanup_failed', False)
        self.stage_only = primitive.params.get('__replica_stage_only') is True
        self.stage_context = None
        self.updated_at_ms = int(time.time() * 1000)

    def transition(self, state, error=None):
        with self.lock:
            self.state = state
            self.error = error
            self.updated_at_ms = int(time.time() * 1000)

    def snapshot(self):
        with self.lock:
            health = copy.deepcopy(self.health)
            monitor = getattr(self.primitive, '_arbitration_monitor', None)
            if monitor is not None:
                health['details']['monitor'] = monitor.snapshot()
            return copy.deepcopy(dict(
                schema_version='r2r.step.state.v1', session_id=self.session_id,
                step_id=self.step_id, instance_id=self.instance_id, state=self.state,
                mode='service' if self.resident else 'step', generation=self.generation,
                desired_revision=self.desired_revision, applied_revision=self.applied_revision,
                restart_required=self.desired_revision != self.applied_revision,
                config=self.desired, applied_config=self.applied,
                config_schema=self.spec.get('config_schema'), error=self.error, health=health,
                resource_bindings={k: v for k, v in self.desired.items() if isinstance(v, str) and v.startswith('resource://')},
                applied_resource_bindings={k: v for k, v in self.applied.items() if isinstance(v, str) and v.startswith('resource://')},
                operation=self.operation, updated_at_ms=self.updated_at_ms, observed_at_ms=int(time.time() * 1000),
                kind='primitive', interface=dict(request_schema=self.spec.get('request_schema'), result_channels=self.spec.get('result_channels')),
                children=[], parent_step_id=self.primitive.params.get('__parent_step_id', ''),
                capabilities=dict(query=True, children=False, bind_resource=self.resident and 'config_schema' in self.spec and not self.closed, configure=self.resident and 'config_schema' in self.spec and not self.closed,
                                  restart=self.resident and not self.cleanup_failed)))

    def start(self):
        # Unit/local executions without a runtime identity still use the hooks.
        method = getattr(self.primitive.subscribe, '__func__', self.primitive.subscribe)
        has_transport = getattr(method, '__module__', '') != 'r2r.base'
        if self.session_id and self.step_id and has_transport:
            self.subscribed = True
            try:
                if self.primitive.subscribe(self.root + '/command', self.receive) is False:
                    raise RuntimeError('step management subscription failed')
            except BaseException:
                try:
                    self.close()
                except Exception:
                    pass
                raise
        self.primitive._step_lifecycle = self
        return self

    def close(self):
        self.closed = True
        if self.subscribed:
            self.subscribed = False
            self.primitive.unsubscribe(self.root + '/command')

    def _reply(self, request_id, value, reply_id=None):
        self.primitive.publish(self.root + '/reply',
                               dict(request_id=request_id, reply_id=reply_id or request_id, **copy.deepcopy(value)))

    def receive(self, message):
        """Transport thread: validate, stage one mutation, or copy state. No hooks."""
        if isinstance(message, (bytes, str)):
            try:
                message = json.loads(message)
            except (ValueError, TypeError):
                return
        if not isinstance(message, dict):
            return
        request_id = message.get('request_id')
        if (not isinstance(request_id, str) or not 1 <= len(request_id) <= 128
                or any(c not in 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-' for c in request_id)
                or message.get('schema_version') != 'r2r.step.command.v1'
                or message.get('session_id') != self.session_id or message.get('step_id') != self.step_id):
            return
        reply_id = message.get('reply_id', request_id)
        if (not isinstance(reply_id, str) or not 1 <= len(reply_id) <= 128
                or any(c not in 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-' for c in reply_id)):
            return
        body = {key: value for key, value in message.items() if key not in ('request_id', 'reply_id')}
        with self.lock:
            if message.get('command') == 'get':
                reply = dict(accepted=True, state=self.snapshot())
            elif request_id in self.history:
                old_body, result = self.history[request_id]
                reply = result if old_body == body else dict(accepted=False, code='REQUEST_ID_CONFLICT')
            else:
                try:
                    reply = self._admit(message)
                except (ValueError, TypeError, KeyError) as error:
                    reply = dict(accepted=False, code='INVALID_CONFIGURATION', message=str(error))
                # Bound the ledger without evicting identities and allowing replays.
                if len(self.history) < 256:
                    self.history[request_id] = (copy.deepcopy(body), copy.deepcopy(reply))
            self._reply(request_id, reply, reply_id)

    def _admit(self, message):
        command = message.get('command')
        if command not in ('configure', 'bind_resource', 'restart'):
            return dict(accepted=False, code='UNKNOWN_COMMAND')
        if len(self.history) >= 256:
            return dict(accepted=False, code='HISTORY_FULL')
        if self.closed or self.state in ('STOPPING', 'STOPPED', 'COMPLETED', 'CANCELLED'):
            return dict(accepted=False, code='NOT_RUNNING')
        if message.get('instance_id') != self.instance_id:
            return dict(accepted=False, code='STALE_INSTANCE')
        revision = message.get('expected_revision')
        if type(revision) is not int or revision != self.desired_revision:
            return dict(accepted=False, code='REVISION_CONFLICT', state=self.snapshot())
        if self.operation and self.operation['status'] in ('PENDING', 'RUNNING'):
            return dict(accepted=False, code='OPERATION_PENDING')
        if command in ('configure', 'bind_resource'):
            if not self.resident:
                return dict(accepted=False, code='FINITE_STEP_RUNNING')
            if command == 'bind_resource':
                import re
                field, reference = message['field'], message['reference']
                schema = self.spec.get('config_schema', {}).get('properties', {}).get(field, {})
                if schema.get('type') != 'string':
                    raise ValueError('resource field must be a declared string in config_schema.properties')
                if not isinstance(reference, str) or not re.fullmatch(r'resource://[0-9a-f]{64}', reference):
                    raise ValueError('invalid installed resource reference')
                proposed = dict(self.desired, **{field: reference})
            else:
                proposed = message['config']
            value = configuration(self.spec, proposed)
            self.desired = value
            self.desired_revision += 1
            self.updated_at_ms = int(time.time() * 1000)
            return dict(accepted=True, status='STAGED', revision=self.desired_revision, state=self.snapshot())
        if not self.resident:
            return dict(accepted=False, code='FINITE_STEP_REPLAY_FORBIDDEN')
        if self.cleanup_failed:
            return dict(accepted=False, code='CLEANUP_FAILED')
        if type(message.get('expected_generation')) is not int or message['expected_generation'] != self.generation:
            return dict(accepted=False, code='GENERATION_CONFLICT', state=self.snapshot())
        self.operation = dict(request_id=message['request_id'], operation_id=message['request_id'], command='restart', status='PENDING',
                              revision=self.desired_revision)
        return dict(accepted=True, status='PENDING', operation=copy.deepcopy(self.operation))

    def initialize(self):
        """Owner thread only. configure() always precedes setup()."""
        if self.cleanup_failed:
            raise RuntimeError('previous hardware cleanup failed; recycle the Worker before reopening')
        self.transition('INITIALIZING')
        if self.stage_only:
            stage_name = self.primitive.params.get('__replica_stage')
            if not isinstance(stage_name, str) or not stage_name:
                raise ValueError('stage-only replica requires __replica_stage')
            service = getattr(self.primitive, '_resident_service', None)
            self.stage_context = dict(stage_name=stage_name, session_id=self.session_id,
                step_id=self.step_id, replica_id=getattr(service, 'service_id', self.step_id),
                instance_id=getattr(service, 'epoch', self.instance_id))
            with self.lock:
                config, revision = copy.deepcopy(self.desired), self.desired_revision
            self.initialized = True
            self.primitive.config = copy.deepcopy(config)
            try:
                self.primitive.initialize_replica_stage(stage_name, self.stage_context)
            except BaseException:
                self.initialized = False
                self.transition('FAILED', dict(code='STAGE_INITIALIZATION_FAILED'))
                raise
            with self.lock:
                self.applied = config
                self.applied_revision = revision
                self.generation += 1
            self.transition('READY' if self.resident else 'RUNNING')
            return
        with self.lock:
            config, revision = copy.deepcopy(self.desired), self.desired_revision
        self.initialized = True  # teardown also handles partially initialized setup
        if 'config_schema' in self.spec:
            self.primitive.config = copy.deepcopy(config)
            self.primitive.configure(copy.deepcopy(config))
        with self.lock:
            self.health = dict(healthy=True, details={})
        self.primitive.setup()
        monitor = self.primitive.params.get('__arbitration_monitor')
        if monitor is not None:
            from .monitoring import MonitorRunner
            self.primitive._arbitration_monitor = MonitorRunner(self.primitive, monitor)
            self.primitive._arbitration_monitor.start()
        with self.lock:
            self.applied, self.applied_revision = config, revision
            self.generation += 1
        self.transition('READY' if self.resident else 'RUNNING')

    def release(self):
        if not self.initialized:
            return
        self.initialized = False
        if self.stage_only:
            try:
                self.primitive.release_replica_stage(
                    self.primitive.params['__replica_stage'], self.stage_context or {})
            except BaseException as error:
                self.cleanup_failed = True
                self.primitive._lifecycle_cleanup_failed = True
                self.transition('FAILED', dict(code='CLEANUP_FAILED', type=type(error).__name__))
                raise
            return
        try:
            monitor = getattr(self.primitive, '_arbitration_monitor', None)
            if monitor is not None:
                monitor.close()
                self.primitive._arbitration_monitor = None
            self.primitive.teardown()
            self.primitive.close_resources()
            self.primitive._release_exclusive_devices()
        except BaseException as error:
            # Keep device leases if cleanup cannot attest that the old owner stopped.
            self.cleanup_failed = True
            self.primitive._lifecycle_cleanup_failed = True
            self.transition('FAILED', dict(code='CLEANUP_FAILED', type=type(error).__name__))
            raise

    def maintain(self, service):
        """Safe point between settled service requests; return readiness."""
        with self.lock:
            if not self.operation or self.operation['status'] != 'PENDING':
                return self.state != 'FAILED'
            if service._active is not None:
                return True
            self.operation['status'] = 'RUNNING'
        self.transition('RESTARTING')
        # Ingress is disabled until teardown + setup finish. Keep the endpoint
        # epoch/history: a resource restart must not permit an old action replay.
        service._maintenance_paused = True
        service.state = 'INITIALIZING'
        service.emit('INITIALIZING')
        try:
            self.release()
            if service.service_cancelled():
                with self.lock:
                    self.operation['status'] = 'CANCELLED'
                return False
            self.initialize()
            with self.lock:
                self.operation['status'] = 'SUCCEEDED'
            service._maintenance_paused = False
            service.ready()
            return True
        except Exception as error:
            try:
                self.release()
            except Exception:
                pass
            self.transition('FAILED', dict(code='RESTART_FAILED', type=type(error).__name__))
            with self.lock:
                self.operation['status'] = 'FAILED'
            return False
