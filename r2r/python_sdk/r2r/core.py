from .spec_validation import validate_id, require_valid_spec, normalize_robot_models
import json
import threading
import time
import sys
import inspect

_current_context = threading.local()

class PrimitiveContext:
    def __init__(self, params_json, user_instance=None):
        self.raw_params = json.loads(params_json)
        self.tunnels = self.raw_params.get("__tunnels", {})
        self.active_tunnels = []
        self.cpp_ctx = getattr(user_instance, "_cpp_context", None)

    def register_tunnel(self, tunnel):
        self.active_tunnels.append(tunnel)

    def close_all(self):
        for t in self.active_tunnels:
            try: t.close()
            except: pass

def _normalize_robots(robots):
    """Normalize optional decorator metadata using the shared model validator."""
    return [] if robots is None else normalize_robot_models(robots)

def _normalize_spec(spec, name, cost, stream_inputs=None, stream_outputs=None,
                    version=None, author=None, compatible=None):
    """Fill decorator metadata into the capability catalog representation.

    Validation runs during discovery, initialization, and execution through the
    shared spec contract. The decorator supplies the ID and cost, while explicit
    version, author, and compatibility arguments take precedence over spec values.
    Stream input and output lists are normalized here as well."""
    if spec is None:
        spec_out = {}
    else:
        spec_out = dict(spec)

    # Decorator arguments supply identity; keep one authoritative value.
    spec_out["id"] = name
    spec_out.setdefault("cost", cost)
    spec_out.setdefault("lang", "python")

    # Explicit metadata takes precedence; validation handles missing values.
    if version is not None:
        spec_out["version"] = version
    if author is not None:
        spec_out["author"] = author

    if compatible is None and "compatible" in spec_out and spec_out["compatible"] is None:
        raise ValueError("compatible: null is invalid; use [] for any model")
    robots = _normalize_robots(compatible if compatible is not None
                               else spec_out.get("compatible"))
    if robots:
        spec_out["compatible"] = robots
    else:
        spec_out.pop("compatible", None)

    if stream_inputs is not None:
        spec_out["stream_inputs"] = stream_inputs if isinstance(stream_inputs, list) else []
    else:
        spec_out["stream_inputs"] = []

    if stream_outputs is not None:
        spec_out["stream_outputs"] = stream_outputs if isinstance(stream_outputs, list) else []
    else:
        spec_out["stream_outputs"] = []

    # Distinguish declared contracts from legacy entries with unknown arguments.
    spec_out["spec_declared"] = True
    return spec_out

class _BoundReplicaStage:
    __slots__ = ("instance", "descriptor")

    def __init__(self, instance, descriptor):
        self.instance, self.descriptor = instance, descriptor

    def __call__(self, *args, **kwargs):
        return self.descriptor.function(self.instance, *args, **kwargs)

    def map(self, **streams):
        """Map named frame streams through this stage and return completions."""
        mapper = getattr(self.instance, "_map_replica_stage", None)
        if mapper is None:
            raise RuntimeError("replica stages require an R2R primitive instance")
        return mapper(self.descriptor.name, streams)


class _ReplicaStageDescriptor:
    def __init__(self, function, declaration):
        self.function = function
        self.__r2r_replica_stage__ = declaration
        self.name = function.__name__
        self._cache_name = "__r2r_stage_bound_" + self.name

    def __set_name__(self, owner, name):
        if self.name != name:
            raise ValueError("replica-stage method cannot be renamed")

    def __get__(self, instance, owner=None):
        if instance is None:
            return self
        cache = getattr(instance, "__dict__", None)
        if cache is not None:
            bound = cache.get(self._cache_name)
            if bound is None:
                bound = cache[self._cache_name] = _BoundReplicaStage(instance, self)
            return bound
        return _BoundReplicaStage(instance, self)


def replica_stage(_method=None, *, setup=None, teardown=None, inputs=None,
                  outputs=None, correlation_key="frame_id", cardinality="one_to_one",
                  input_policy="fifo"):
    """Declare a compute method that may run on remote stage replicas.

    Direct calls remain local. ``method.map(...)`` opts into frame dispatch;
    input and output names refer to declared R2R Stream ports. Stage setup and
    teardown are separate from the primitive's full lifecycle. For one live
    input, input_policy='latest' discards stale frames before dispatch.
    """
    if setup is not None and (not isinstance(setup, str) or not setup.isidentifier()):
        raise ValueError("replica-stage setup must be a method name")
    if teardown is not None and (not isinstance(teardown, str) or not teardown.isidentifier()):
        raise ValueError("replica-stage teardown must be a method name")
    if inputs is not None and (not isinstance(inputs, (list, tuple)) or
            not inputs or any(not isinstance(name, str) or not name for name in inputs) or len(set(inputs)) != len(inputs)):
        raise ValueError("replica-stage inputs must be unique port names")
    if outputs is not None and (not isinstance(outputs, (list, tuple)) or
            not outputs or any(not isinstance(name, str) or not name for name in outputs) or len(set(outputs)) != len(outputs)):
        raise ValueError("replica-stage outputs must be unique port names")
    if not isinstance(correlation_key, str) or not correlation_key:
        raise ValueError("replica-stage correlation_key must be a nonempty field path")
    if input_policy not in ("fifo", "latest"):
        raise ValueError("replica-stage input_policy must be fifo or latest")
    if input_policy == "latest" and (not inputs or len(inputs) != 1):
        raise ValueError("latest input requires exactly one declared stage input")
    if cardinality not in ("one_to_one", "zero_or_one", "one_to_many"):
        raise ValueError("invalid replica-stage output cardinality")

    def decorate(method):
        if (not inspect.isfunction(method) or inspect.iscoroutinefunction(method)
                or inspect.isgeneratorfunction(method) or inspect.isasyncgenfunction(method)):
            raise TypeError("replica_stage can decorate only synchronous instance methods")
        declaration = {"name": method.__name__, "setup": setup, "teardown": teardown,
            "inputs": list(inputs) if inputs is not None else None,
            "outputs": list(outputs) if outputs is not None else None,
            "correlation_key": correlation_key, "cardinality": cardinality}
        if input_policy != "fifo":
            declaration["input_policy"] = input_policy
        return _ReplicaStageDescriptor(method, declaration)

    return decorate if _method is None else decorate(_method)


def _collect_replica_stages(cls):
    stages = {}
    for base in reversed(cls.__mro__):
        for name, member in vars(base).items():
            declaration = getattr(member, "__r2r_replica_stage__", None)
            if declaration is None:
                stages.pop(name, None)
                continue
            if name != declaration["name"]:
                raise ValueError("replica-stage method name changed during class construction")
            for hook in (declaration["setup"], declaration["teardown"]):
                if hook is not None and not callable(getattr(cls, hook, None)):
                    raise ValueError("replica-stage lifecycle hook is missing or not callable: " + hook)
            if declaration['inputs']:
                try:
                    inspect.signature(member.function).bind(None, **dict.fromkeys(declaration['inputs']))
                except TypeError as error:
                    raise ValueError('replica-stage input names must match method parameters: ' + name) from error
            for hook in (declaration['setup'], declaration['teardown']):
                if hook is not None:
                    handler = getattr(cls, hook)
                    if (inspect.iscoroutinefunction(handler) or inspect.isgeneratorfunction(handler)
                            or inspect.isasyncgenfunction(handler)):
                        raise ValueError('replica-stage lifecycle hooks must be synchronous: ' + hook)
                    try:
                        inspect.signature(handler).bind(None, {})
                    except TypeError as error:
                        raise ValueError('replica-stage hook must accept context: ' + hook) from error
            stages[name] = dict(declaration)
    return stages
def primitive(name, cost=0.5, spec=None, stream_inputs=None, stream_outputs=None,
              version=None, author=None, compatible=None, request_handler=False):
    """Register a class or function as an R2R primitive.

    Args:
        name: Primitive ID, such as "R2R.Vision.Camera__acme".
        cost: Estimated execution cost between 0.0 and 1.0.
        spec: Capability declaration containing summary, args, inputs, outputs,
            waits, and emits. The declaration is checked during discovery and use.
        version: Implementation version, required by the current SDK contract.
        author: Implementation author, required by the current SDK contract.
        compatible: Vendor/product constraints, for example ["Unitree/G1"] or
            [{"vendor": "AgileX"}]. A vendor alone matches all its products;
            omitting this option allows all robot models.
        request_handler: Adapt a function into a serve() request handler. Requires
            an explicit request_schema. Class-based primitives implement serve()
            directly. Function signatures are inspected once at declaration time.
        stream_inputs: Names of stream input ports.
        stream_outputs: Names of stream output ports.

    Class-based primitives retain their execute() and lifecycle methods. The
    framework publishes UserPrimitive for native discovery without instantiating
    hardware-facing classes during capability scanning."""
    if type(request_handler) is not bool:
        raise ValueError("request_handler must be boolean")
    error = validate_id(name)
    if error:
        raise ValueError(error)

    def decorator(target):

        if inspect.isclass(target):
            if request_handler:
                raise ValueError("request_handler=True is for functions; classes implement serve()")

            # Direct method calls stay local; enabled service scheduling uses
            # the primitive's declared stage without a Task method selector.
            target.__r2r_replica_stages__ = _collect_replica_stages(target)
            class UserPrimitive(target):
                def __init__(self):

                    super().__init__()

                def name(self): return name
                def estimate_cost(self): return cost

            # Discovery reads class metadata without opening devices in __init__.
            # Publish on both classes because modules can export the decorated target.
            _spec = _normalize_spec(spec, name, cost, stream_inputs, stream_outputs,
                                    version=version, author=author,
                                    compatible=compatible)
            if target.__r2r_replica_stages__:
                extensions = dict(_spec.get("extensions", {}))
                extensions["r2r.replica_stages"] = target.__r2r_replica_stages__
                _spec["extensions"] = extensions
            from .invocation import declare_service
            declare_service(_spec, target)
            UserPrimitive.__r2r_spec__ = _spec
            try:
                target.__r2r_spec__ = _spec
            except (AttributeError, TypeError):

                pass

            # Native discovery imports this conventional module-level class name.
            sys._getframe(1).f_globals['UserPrimitive'] = UserPrimitive
            return target

        # Parse function bindings once, outside the execution path.
        signature = inspect.signature(target)
        parameters = tuple(signature.parameters.values())
        declaration = _normalize_spec(spec, name, cost, version=version,
                                      author=author, compatible=compatible)
        if request_handler:
            if 'request_schema' not in declaration:
                raise ValueError('request_handler=True requires an explicit request_schema')
            from .function_adapter import function_primitive
            UserPrimitive = function_primitive(target, parameters, declaration, name, cost)
        else:

            from .request_contract import request_payload
            converters = {int: int, float: float, bool: bool, str: str}
            bindings = tuple((p.name, converters.get(p.annotation)) for p in parameters)

            class UserPrimitive:
                def name(self): return name
                def estimate_cost(self): return cost

                def execute(self, params_json):
                    require_valid_spec(self.__class__.__r2r_spec__, name)
                    ctx = PrimitiveContext(params_json, self)
                    previous = getattr(_current_context, 'ctx', None)
                    _current_context.ctx = ctx
                    try:
                        ctx.raw_params.update(request_payload(self.__class__.__r2r_spec__, ctx.raw_params, finite=True))
                        kwargs = {key: convert(ctx.raw_params[key]) if convert else ctx.raw_params[key]
                                  for key, convert in bindings if key in ctx.raw_params}
                        result = target(**kwargs)
                        from .primitive_result import PrimitiveResult
                        if isinstance(result, PrimitiveResult):
                            return result.to_dict()
                        if isinstance(result, dict) and "success" in result:
                            return result
                        return {"success": True, "message": "OK", "data": result}
                    except Exception as e:
                        import traceback
                        traceback.print_exc()
                        return {"success": False, "message": str(e), "data": None}
                    finally:
                        ctx.close_all()
                        if previous is None:
                            if hasattr(_current_context, 'ctx'):
                                del _current_context.ctx
                        else:
                            _current_context.ctx = previous

            UserPrimitive.__r2r_spec__ = declaration

        target.__r2r_spec__ = UserPrimitive.__r2r_spec__
        target.__r2r_primitive_class__ = UserPrimitive
        sys._getframe(1).f_globals['UserPrimitive'] = UserPrimitive
        return target

    return decorator

class OutputTunnel:
    """Write through the native C++ stream binding.

    Zenoh or shared memory carries runtime data. The execution context owns the
    underlying stream and closes it when primitive execution ends."""
    def __init__(self, port_idx="0"):
        ctx = getattr(_current_context, 'ctx', None)
        self.cpp_stream = None
        if not ctx:
            print("⚠️ OutputTunnel used outside execution context")
            return

        idx_str = str(port_idx)
        if ctx.cpp_ctx and hasattr(ctx.cpp_ctx, 'open_output'):
            self.cpp_stream = ctx.cpp_ctx.open_output(idx_str)

        if self.cpp_stream:
            ctx.register_tunnel(self)
        else:
            print(f"⚠️ [Tunnel] Output '{idx_str}' 无 C++ 数据流（数据由 C++ 侧承载）")

    def send(self, data):
        if not self.cpp_stream:
            return
        if isinstance(data, str): data = data.encode('utf-8')
        self.cpp_stream.write(data)

    def write(self, data): self.send(data)

    def close(self):
        if self.cpp_stream: self.cpp_stream.close()

class InputTunnel:
    """Read through the native C++ stream binding.

    Reads poll for cancellation and honor an optional timeout in seconds."""
    def __init__(self, port_idx="0"):
        ctx = getattr(_current_context, 'ctx', None)
        self.cpp_stream = None
        if not ctx:
            print("⚠️ InputTunnel used outside execution context")
            return

        idx_str = str(port_idx)
        if ctx.cpp_ctx and hasattr(ctx.cpp_ctx, 'open_input'):
            self.cpp_stream = ctx.cpp_ctx.open_input(idx_str)

        if self.cpp_stream:
            ctx.register_tunnel(self)
        else:
            print(f"⚠️ [Tunnel] Input '{idx_str}' 无 C++ 数据流（数据由 C++ 侧承载）")

    def recv(self, timeout=None) -> bytes:
        if not self.cpp_stream:
            return None
        start = time.time()
        while True:
            data = self.cpp_stream.read(100)
            if data: return data
            if is_cancelled(): return None
            if timeout is not None and (time.time() - start) > timeout: return None

    def read(self, timeout=None): return self.recv(timeout)

    def close(self):
        if self.cpp_stream: self.cpp_stream.close()

def open_output(port_idx="0"): return OutputTunnel(port_idx)
def open_input(port_idx="0"): return InputTunnel(port_idx)
def is_cancelled():
    ctx = getattr(_current_context, 'ctx', None)
    if ctx and ctx.cpp_ctx and hasattr(ctx.cpp_ctx, 'is_cancelled'):
        return ctx.cpp_ctx.is_cancelled()
    return False
