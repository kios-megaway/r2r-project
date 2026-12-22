"""One invocation context for finite steps and shared resident requests."""
from .operations import clone


def validate_invocation(value, session_id, request_id):
    """An invocation belongs to exactly one session and one admitted request."""
    if (not isinstance(value, dict) or set(value) != {'invocation_id', 'parent_id', 'batch_id'}
            or any(not isinstance(v, str) or len(v) > 512 for v in value.values())
            or value['invocation_id'] != session_id + '/' + request_id
            or any(not value[key].startswith(session_id + '/')
                   for key in ('parent_id', 'batch_id') if value[key])
            or not value['batch_id'] or value['parent_id'] == value['invocation_id']):
        raise ValueError('invalid invocation identity')
    return clone(value)


class InvocationContext:
    """Identity, cancellation, result construction and grants for ONE call.

    A stop receipt formats trusted controller evidence; it never stops hardware.
    Copies keep a handler from accidentally changing the receipt identity.
    """
    def __init__(self, *, activation=None, device_grants=None, cancelled=None,
                 session_id='', request_id='', operation_id='', invocation=None):
        self._activation = clone(activation or {})
        self.session_id = session_id
        self.request_id = request_id
        self.operation_id = operation_id or request_id
        self._invocation = (validate_invocation(invocation, session_id, request_id)
                            if invocation is not None else dict(
                                invocation_id=session_id + '/' + request_id,
                                parent_id='', batch_id=session_id + '/' + (
                                    self._activation['scope_id'] + '/' + str(self._activation.get('round', 1))
                                    if self._activation.get('scope_id', 'task') != 'task' else 'task')))
        self._cancelled = cancelled or (lambda: False)
        self._device_grants = []
        if device_grants is not None:
            from .cancellation import validate_device_grants
            self._device_grants = validate_device_grants(
                device_grants, self._activation.get('activation_id'))

    @property
    def invocation(self):
        return clone(self._invocation)

    @property
    def invocation_id(self):
        return self._invocation['invocation_id']

    @property
    def parent_id(self):
        return self._invocation['parent_id']

    @property
    def batch_id(self):
        return self._invocation['batch_id']

    @property
    def activation(self):
        return clone(self._activation)

    @property
    def device_grants(self):
        return clone(self._device_grants)

    def cancelled(self):
        return self._cancelled()

    def result(self, data=None, *, success=True, message='OK', checkpoint=None):
        """Explicit outcome; plain handler dictionaries are always business data."""
        from .base import PrimitiveResult
        if type(success) is not bool or not isinstance(message, str):
            raise ValueError('result needs a boolean success and a string message')
        result = PrimitiveResult(success, message)
        result._content['data'] = clone({} if data is None else data)
        if checkpoint is not None:
            if not isinstance(checkpoint, dict):
                raise ValueError('checkpoint must be an object')
            result._content['checkpoint'] = clone(checkpoint)
        return result

    def stopped(self, *, evidence=None):
        """Return only after this call's controller confirms the action stopped."""
        from .cancellation import stop_receipt
        return {'stop_receipt': stop_receipt(self._activation, evidence=evidence,
                                             grants=self._device_grants or None)}


def handler_result(value):
    """Normalize without mistaking business fields named success/data for status."""
    from .base import PrimitiveResult
    from .operations import OperationEndpoint
    if isinstance(value, PrimitiveResult):
        return OperationEndpoint._result(value.to_dict())
    if not isinstance(value, dict):
        raise ValueError('serve()/handle() must return a data dictionary or context.result()')
    return dict(success=True, message='OK', data=clone(value))


def validate_result_channels(primitive, data):
    """Enforce an explicitly declared synchronous result contract."""
    spec = getattr(type(primitive), '__r2r_spec__', {})
    channels = spec.get('result_channels') if isinstance(spec, dict) else None
    if channels is None:
        return
    if not isinstance(data, dict):
        raise ValueError('primitive result with result_channels must be a dictionary')
    if any(not isinstance(name, str) for name in data):
        raise ValueError('primitive result channel names must be strings')
    declared = {item['name']: item for item in channels}
    extra = set(data) - set(declared)
    missing = {name for name, item in declared.items()
               if item.get('required', True) and name not in data}
    if extra or missing:
        raise ValueError(f'result channel mismatch; missing={sorted(missing)}, extra={sorted(extra)}')
    validators = {
        'any': lambda value: True,
        'string': lambda value: isinstance(value, str),
        'int': lambda value: type(value) is int,
        'integer': lambda value: type(value) is int,
        'float': lambda value: type(value) in (int, float),
        'number': lambda value: type(value) in (int, float),
        'bool': lambda value: type(value) is bool,
        'boolean': lambda value: type(value) is bool,
        'array': lambda value: isinstance(value, list),
        'list': lambda value: isinstance(value, list),
        'object': lambda value: isinstance(value, dict),
        'dict': lambda value: isinstance(value, dict),
        'null': lambda value: value is None,
    }
    for name, value in data.items():
        typ = declared[name].get('type', 'any')
        if not validators[typ](value):
            raise ValueError(f'result channel {name!r} does not match type {typ!r}')
        if 'schema' in declared[name]:
            from .request_contract import normalize_value
            normalize_value(value, declared[name]['schema'], 'result.' + name, defaults=False)


def supports_service(primitive):
    """Capability requires an actual override, never just a flag in a spec."""
    from .base import R2RPrimitiveBase
    cls = primitive if isinstance(primitive, type) else type(primitive)
    return (issubclass(cls, R2RPrimitiveBase)
            and callable(getattr(cls, 'serve', None))
            and cls.serve is not R2RPrimitiveBase.serve)


def supports_arbitration(primitive):
    from .base import R2RPrimitiveBase
    cls = primitive if isinstance(primitive, type) else type(primitive)
    return (issubclass(cls, R2RPrimitiveBase)
            and callable(getattr(cls, 'arbitrate', None))
            and cls.arbitrate is not R2RPrimitiveBase.arbitrate)


def validate_arbitration_decision(decision):
    """Validate decisions independently of ordinary result_channels."""
    decision = clone(decision)
    if not isinstance(decision, dict):
        raise ValueError('arbitrate() must return a decision object')
    kind = decision.get('kind')
    fields = {
        'intent': {'kind', 'intent', 'slots', 'new_instance'},
        'update': {'kind', 'target', 'slots'},
        'cancel': {'kind', 'target', 'reason'},
        'unhandled': {'kind', 'reason'},
    }
    if kind not in fields or set(decision) - fields[kind]:
        raise ValueError('invalid arbitration decision kind/fields')
    from .operations import identifier
    if kind == 'intent':
        identifier(decision.get('intent'))
        if len(decision['intent']) > 80:
            raise ValueError('Intent exceeds 80 characters')
    if kind == 'update' and 'slots' not in decision:
        raise ValueError('update requires slots')
    if 'slots' in decision and not isinstance(decision['slots'], dict):
        raise ValueError('decision slots must be an object')
    if 'target' in decision:
        identifier(decision['target'])
        if len(decision['target']) > 80:
            raise ValueError('activity target exceeds 80 characters')
    if 'new_instance' in decision and type(decision['new_instance']) is not bool:
        raise ValueError('new_instance must be boolean')
    if 'reason' in decision and not isinstance(decision['reason'], str):
        raise ValueError('reason must be a string')
    return decision


def declare_service(spec, cls):
    """Describe capability without constructing the primitive or loading resources."""
    arbitration = supports_arbitration(cls)
    if 'supports_arbitration' in spec and (type(spec['supports_arbitration']) is not bool
                                            or spec['supports_arbitration'] != arbitration):
        raise ValueError('supports_arbitration must match arbitrate(event, context)')
    if arbitration:
        spec['supports_arbitration'] = True
        spec.setdefault('arbitration_protocol', 'r2r.arbitration.v2' if callable(getattr(cls, 'monitor', None)) else 'r2r.arbitration.v1')
        if spec['arbitration_protocol'] not in ('r2r.arbitration.v1', 'r2r.arbitration.v2'):
            raise ValueError('arbitrate() requires a supported arbitration_protocol')
    elif 'arbitration_protocol' in spec:
        raise ValueError('arbitration_protocol requires arbitrate(event, context)')
    monitor = getattr(cls, 'monitor', None)
    if callable(monitor):
        from .arbiter import Arbitrator
        if issubclass(cls, Arbitrator):
            capabilities = dict(spec.get('arbitration') or {})
            capabilities['model_config'] = True
            spec['arbitration'] = capabilities
        if monitor is not Arbitrator.monitor:
            if not arbitration or spec.get('arbitration_protocol') != 'r2r.arbitration.v2':
                raise ValueError('monitor() requires v2 arbitrate(event, context)')
            capabilities = dict(spec.get('arbitration') or {})
            capabilities['monitor_protocol'] = 'r2r.arbitration.monitor.v1'
            spec['arbitration'] = capabilities
    scheduling = spec.get('scheduling') or {}
    if scheduling.get('stream') and scheduling.get('replica_safe'):
        import inspect
        stream = scheduling['stream']
        from .base import R2RPrimitiveBase
        handlers = []
        stages = getattr(cls, '__r2r_replica_stages__', {})
        if stages and 'processing' not in stream:
            if cls.execute is not R2RPrimitiveBase.execute:
                handlers.append((cls.execute, 1))
            if supports_service(cls):
                handlers.append((cls.serve, 3))
            if not handlers:
                raise ValueError('replica stages require execute() or serve(request, context)')
        elif 'processing' in stream:
            for direction in ('inputs', 'outputs'):
                ports = spec.get(direction, [])
                if len(ports) != 1 or ports[0].get('method', 'stream') != 'stream':
                    raise ValueError('scheduled Stream requires one input and one output Stream port')
            if cls.execute is not R2RPrimitiveBase.execute:
                handlers.append((cls.execute, 1))
            if supports_service(cls):
                handlers.append((cls.serve, 3))
            if not handlers:
                raise ValueError('scheduled Stream requires execute() or serve(request, context)')
        else:
            handlers.append((getattr(cls, 'process_stream', None), 4))
        for handler, arity in handlers:
            if (not callable(handler) or inspect.iscoroutinefunction(handler) or
                    inspect.isgeneratorfunction(handler) or inspect.isasyncgenfunction(handler)):
                raise ValueError('scheduled Stream requires a synchronous handler')
            try:
                inspect.signature(handler).bind(*([None] * arity))
            except TypeError as error:
                raise ValueError('invalid Stream handler signature') from error
        if scheduling['stream'].get('input_mode') == 'broadcast':
            aggregate = getattr(cls, 'aggregate_stream_results', None)
            if not callable(aggregate) or inspect.iscoroutinefunction(aggregate) or inspect.isgeneratorfunction(aggregate):
                raise ValueError('broadcast streams require synchronous aggregate_stream_results(results, context)')
            try:
                inspect.signature(aggregate).bind(None, None, None)
            except TypeError as error:
                raise ValueError('invalid aggregate_stream_results signature') from error
    if scheduling.get('replica_safe'):
        if (not supports_service(cls) and 'processing' not in scheduling.get('stream', {})
                and not getattr(cls, '__r2r_replica_stages__', {})):
            raise ValueError('replica_safe requires serve(request, context)')
        if spec.get('execution', {}).get('side_effects') != []:
            raise ValueError('replica_safe requires execution.side_effects=[]')
        if scheduling.get('stateful_handoff'):
            import inspect
            hooks = [('export_state', 2), ('import_state', 3)]
            if scheduling.get('state_model') == 'mergeable':
                hooks += [('export_delta', 2), ('merge_state', 3)]
            for name, arity in hooks:
                hook = getattr(cls, name, None)
                if (not callable(hook) or inspect.iscoroutinefunction(hook)
                        or inspect.isgeneratorfunction(hook) or inspect.isasyncgenfunction(hook)):
                    raise ValueError('stateful replicas require synchronous ' + name + '()')
                signature = inspect.signature(hook)
                try:
                    signature.bind(*([None] * arity))
                except TypeError as error:
                    raise ValueError('invalid state hook signature: ' + name) from error
    available = supports_service(cls)
    if 'supports_service' in spec and (type(spec['supports_service']) is not bool
                                      or spec['supports_service'] != available):
        raise ValueError('supports_service must match the optional serve(request, context) interface')
    if available:
        spec['supports_service'] = True
        spec.setdefault('operation_protocol', 'r2r.operation.v1')
        if spec['operation_protocol'] != 'r2r.operation.v1':
            raise ValueError('serve() requires operation_protocol r2r.operation.v1')


def run_handler(primitive, *, finite=False):
    """Framework-owned lifecycle. Explicit execute overrides remain finite APIs.

    Task services and automatic operations share the same resident endpoint;
    their coordinators and goal semantics remain separate.
    """
    params = primitive.params
    service_mode = not finite and (params.get('channel') == 'task_services' or
        (supports_service(primitive) and
         (params.get('channel') == 'task_goal' or params.get('__operation_service') is True)))
    if service_mode:
        if params.get('__requires_arbitrate') and not supports_arbitration(primitive):
            raise ValueError('arbitration requires arbitrate(event, context)')
        if params.get('__requires_serve') and not supports_service(primitive):
            raise ValueError('task services require serve(request, context)')
        from .services import ResidentService
        from .lifecycle import StepLifecycle
        lifecycle = StepLifecycle(primitive, resident=True).start()
        try:
            # READY follows configure + setup; transport callbacks never call hooks.
            with ResidentService(primitive) as service:
                primitive._resident_service = service
                try:
                    try:
                        lifecycle.initialize()
                    except Exception as error:
                        if 'config_schema' not in lifecycle.spec:
                            raise
                        # Configurable hardware may be absent at startup. Keep its
                        # management endpoint alive so an operator can repair it.
                        try:
                            lifecycle.release()
                        except Exception:
                            pass
                        lifecycle.transition('FAILED', dict(code='INITIALIZATION_FAILED', type=type(error).__name__))
                    service.serve(lambda payload, context: _handle(primitive, payload, context),
                                  lifecycle=lifecycle, initial_ready=lifecycle.state != 'FAILED')
                finally:
                    if lifecycle.state != 'FAILED':
                        lifecycle.transition('STOPPING')
                    lifecycle.release()
        except BaseException as error:
            lifecycle.transition('FAILED', dict(code='EXECUTION_FAILED', type=type(error).__name__))
            raise
        finally:
            if lifecycle.state != 'FAILED':
                lifecycle.transition('STOPPED')
            lifecycle.close()
        return dict(success=True, message='Service stopped', data={})
    import r2r
    activation = params.get('__activation')
    sid = getattr(primitive, '_session_id', '')
    step = getattr(primitive, '_step_id', '')
    if activation is None and sid and step:
        activation = dict(session_id=sid, step_id=step, scope_id=step,
                          round=1, activation_id=sid + '/' + step)
    context = InvocationContext(activation=activation,
        session_id=(activation or {}).get('session_id', sid),
        request_id=(activation or {}).get('activation_id', '').partition('/')[2] or step,
        device_grants=params.get('__device_grants'), cancelled=r2r.is_cancelled,
        invocation=params.get('__invocation'))
    payload = clone({key: value for key, value in params.items()
                     if not key.startswith('__') and key != 'channel'})
    from .request_contract import request_payload
    payload = request_payload(getattr(type(primitive), '__r2r_spec__', {}), payload, finite=True)
    from .lifecycle import StepLifecycle
    lifecycle = StepLifecycle(primitive).start()
    try:
        lifecycle.initialize()
        result = handler_result(_invoke(primitive, payload, context))
        if result['success']:
            validate_result_channels(primitive, result['data'])
        if context.cancelled():
            result['success'] = False
        lifecycle.transition('CANCELLED' if context.cancelled() else 'COMPLETED' if result['success'] else 'FAILED')
        return result
    except BaseException as error:
        lifecycle.transition('FAILED', dict(code='EXECUTION_FAILED', type=type(error).__name__))
        raise
    finally:
        try:
            lifecycle.release()
        finally:
            lifecycle.close()


class RequestValidationError(ValueError):
    """A rejected input, before any user handler has run."""


def _invoke(primitive, payload, context):
    from .request_contract import request_payload
    try:
        payload = request_payload(getattr(type(primitive), '__r2r_spec__', {}), payload)
    except ValueError as error:
        raise RequestValidationError(str(error)) from error
    if supports_service(primitive):
        return primitive.serve(payload, context)
    # Compatibility with the previous Python handler API.
    return primitive.handle(payload, context)


def _handle(primitive, payload, context):
    # Validate new handlers in both modes; ResidentService still accepts the
    # original handler API and gains explicit PrimitiveResult support.
    if getattr(context, 'interface', 'serve') == 'arbitrate':
        if not supports_arbitration(primitive):
            raise ValueError('primitive does not implement arbitrate(event, context)')
        if (not isinstance(payload, dict) or set(payload) != {'event', 'context'}
                or not isinstance(payload['event'], dict)
                or not isinstance(payload['context'], dict)):
            raise ValueError('invalid arbitration invocation')
        frozen = clone(payload['context'])
        native_arbitrate = getattr(primitive, '_arbitrate_with_context', None)
        if callable(native_arbitrate):
            draft = native_arbitrate(clone(payload['event']), clone(frozen), context)
        else:
            draft = primitive.arbitrate(clone(payload['event']), clone(frozen))
        protocol = getattr(type(primitive), '__r2r_spec__', {}).get('arbitration_protocol', 'r2r.arbitration.v1')
        if protocol == 'r2r.arbitration.v2':
            from .arbitration import response
            decision = response(draft, frozen)
        else:
            decision = validate_arbitration_decision(draft)
        return context.result(decision)
    normalized = handler_result(_invoke(primitive, payload, context))
    if normalized['success']:
        validate_result_channels(primitive, normalized['data'])
    return context.result(normalized['data'], success=normalized['success'],
                          message=normalized['message'], checkpoint=normalized.get('checkpoint'))
