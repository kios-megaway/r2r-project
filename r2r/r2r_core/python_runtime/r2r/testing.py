"""Local primitive tests using the SDK's real contracts and lifecycle hooks.

No Daemon or transport is started. Patch hardware/stream dependencies explicitly;
use Worker integration tests for routing, scheduling and physical stop receipts.
"""
import json
from types import SimpleNamespace

from .base import R2RPrimitiveBase, PrimitiveLogger
from .core import PrimitiveContext, _current_context
from .invocation import (InvocationContext, _invoke, handler_result,
                         supports_service, validate_result_channels)
from .lifecycle import StepLifecycle
from .operations import clone
from .request_contract import request_payload
from .spec_validation import require_valid_spec


def _instance(primitive):
    cls = getattr(primitive, '__r2r_primitive_class__', primitive)
    instance = cls() if isinstance(cls, type) else cls
    if not isinstance(instance, R2RPrimitiveBase):
        raise TypeError('expected a primitive class or a function with request_handler=True')
    require_valid_spec(getattr(type(instance), '__r2r_spec__', {}))
    return instance


def _params(value):
    value = clone({} if value is None else value)
    if not isinstance(value, dict):
        raise ValueError('initialization params must be an object')
    return value


def invoke(primitive, request=None, *, config=None, params=None):
    """Execute one finite call, including normal validation and cleanup.

    Returns the runtime success/message/data envelope. Exceptions propagate just
    as they do from execute_wrapper(), making pytest.raises usable directly.
    """
    instance = _instance(primitive)
    payload = _params(params)
    request = {} if request is None else clone(request)
    if not isinstance(request, dict):
        raise ValueError('request: must be an object')
    overlap = set(payload) & set(request)
    if overlap:
        raise ValueError('request and initialization params overlap: ' + ', '.join(sorted(overlap)))
    payload.update(request)
    if config is not None:
        payload['config'] = clone(config)
    previous = getattr(_current_context, 'ctx', None)
    try:
        return instance.execute_wrapper(json.dumps(payload))
    finally:
        if previous is not None:
            _current_context.ctx = previous


class PrimitiveTest:
    """Keep one local serve() instance across calls inside a with block.

    Initialization is lazy: invalid first requests cannot trigger setup().
    A context or a cancellation callback can be supplied without patching globals.
    """
    def __init__(self, primitive, *, config=None, params=None, cancelled=None):
        self.primitive = _instance(primitive)
        if not supports_service(self.primitive):
            raise TypeError('PrimitiveTest requires serve(request, context); use invoke() for execute()')
        self.primitive.params = _params(params)
        if config is not None:
            self.primitive.params['config'] = clone(config)
        self._cancelled = cancelled or (lambda: False)
        self._lifecycle = None
        self._active = False
        self._used = False

    def __enter__(self):
        if self._used:
            raise RuntimeError('create a new PrimitiveTest for each with block')
        self._used = self._active = True
        self._previous = getattr(_current_context, 'ctx', None)
        self._previous_cpp = self.primitive._cpp_context
        self.primitive._cpp_context = SimpleNamespace(is_cancelled=self._cancelled)
        self.primitive.logger = PrimitiveLogger(type(self.primitive).__r2r_spec__['id'])
        self._context = PrimitiveContext(json.dumps(self.primitive.params), self.primitive)
        _current_context.ctx = self._context
        return self

    def call(self, request=None, *, context=None):
        if not self._active:
            raise RuntimeError('use PrimitiveTest inside a with block')
        spec = type(self.primitive).__r2r_spec__
        payload = request_payload(spec, clone({} if request is None else request))
        if self._lifecycle is None:
            self._lifecycle = StepLifecycle(self.primitive, resident=True).start()
            try:
                self._lifecycle.initialize()
            except BaseException:
                self._close_lifecycle()
                raise
        context = context if context is not None else InvocationContext(cancelled=self._cancelled)
        result = handler_result(_invoke(self.primitive, payload, context))
        if result['success']:
            validate_result_channels(self.primitive, result['data'])
        if context.cancelled():
            result['success'] = False
        return result

    def _close_lifecycle(self):
        lifecycle, self._lifecycle = self._lifecycle, None
        if lifecycle is not None:
            try:
                lifecycle.release()
            finally:
                lifecycle.close()

    def __exit__(self, exc_type, exc, traceback):
        try:
            self._close_lifecycle()
        finally:
            self._active = False
            self._context.close_all()
            self.primitive.logger.close()
            self.primitive._cpp_context = self._previous_cpp
            if self._previous is None:
                if hasattr(_current_context, 'ctx'):
                    del _current_context.ctx
            else:
                _current_context.ctx = self._previous
