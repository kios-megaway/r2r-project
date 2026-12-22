"""Invocation-scoped structured logging, allocated only by debug handlers."""
from contextvars import ContextVar
from contextlib import contextmanager

_current = ContextVar('r2r_debug_trace', default=None)


def current_trace():
    return _current.get() or {}


@contextmanager
def invocation_trace(context):
    value = dict(context.invocation)
    for key in ('instance_id', 'generation', 'service_id'):
        if hasattr(context, key):
            value[key] = getattr(context, key)
    token = _current.set(value)
    try:
        yield
    finally:
        _current.reset(token)
