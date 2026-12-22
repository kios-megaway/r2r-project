"""Load-time binding for functions explicitly opting into request_handler=True."""
import inspect
import json

from .base import R2RPrimitiveBase
from .invocation import declare_service
from .request_contract import validate_schema


def function_primitive(target, parameters, spec, name, cost):
    validate_schema(spec['request_schema'])
    if spec['request_schema'].get('type') != 'object':
        raise ValueError('request_schema.type must be object')
    if inspect.iscoroutinefunction(target) or inspect.isgeneratorfunction(target) or inspect.isasyncgenfunction(target):
        raise ValueError('request functions must be synchronous and return a result directly')
    properties = spec['request_schema'].get('properties', {})
    context_name = 'context' if 'context' not in properties else None
    positional, keywords = [], []
    for parameter in parameters:
        if parameter.kind in (inspect.Parameter.VAR_POSITIONAL, inspect.Parameter.VAR_KEYWORD):
            raise ValueError('request functions require explicit parameters; *args/**kwargs are unsupported')
        if parameter.name != context_name and parameter.name not in properties:
            raise ValueError(f'function parameter {parameter.name!r} must be declared in request_schema.properties')
        binding = (parameter.name, parameter.default)
        (positional if parameter.kind == inspect.Parameter.POSITIONAL_ONLY else keywords).append(binding)
    accepted = {p.name for p in parameters if p.name != context_name}
    if set(properties) - accepted:
        raise ValueError('request_schema properties must match function parameters: ' +
                         ', '.join(sorted(set(properties) - accepted)))
    positional, keywords = tuple(positional), tuple(keywords)

    class UserPrimitive(R2RPrimitiveBase):
        def name(self): return name
        def estimate_cost(self): return cost

        def serve(self, request, context):
            args = [context if key == context_name else request[key] if key in request else default
                    for key, default in positional]
            kwargs = {key: context if key == context_name else request[key]
                      for key, _ in keywords if key == context_name or key in request}
            # Python supplies declared function defaults for omitted keywords.
            if any(value is inspect.Parameter.empty for value in args):
                raise ValueError('missing required positional request parameter')
            return target(*args, **kwargs)

        def execute(self, params_json=None):
            if params_json is None:
                return super().execute()
            # Retain direct execute(json) for callers of the older function API.
            try:
                return self.execute_wrapper(params_json if isinstance(params_json, str)
                                            else json.dumps(params_json))
            except Exception as error:
                return dict(success=False, message=str(error), data=None)

    UserPrimitive.__module__ = target.__module__
    UserPrimitive.__r2r_spec__ = spec
    declare_service(spec, UserPrimitive)
    return UserPrimitive
