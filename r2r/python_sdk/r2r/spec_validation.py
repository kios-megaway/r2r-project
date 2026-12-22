"""Public primitive declaration contract, mirrored by core/primitive_spec.cpp.

Cross-language tests feed both validators the same corpus. Parsing legacy/stub
catalog entries remains separate from validating a public SDK declaration.
"""
import math
import re
from functools import lru_cache

_ID = re.compile(r"R2R(?:\.[A-Za-z][A-Za-z0-9]*)+(?:__[A-Za-z0-9]+)?", re.ASCII)
_ARG_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*", re.ASCII)
_PORT_NAME = re.compile(r"[A-Za-z0-9_]+", re.ASCII)
_TYPES = {
    "any": lambda v: True,
    "string": lambda v: isinstance(v, str),
    "int": lambda v: isinstance(v, int) and not isinstance(v, bool),
    "float": lambda v: isinstance(v, (int, float)) and not isinstance(v, bool),
    "bool": lambda v: isinstance(v, bool),
    "array": lambda v: isinstance(v, list),
    "object": lambda v: isinstance(v, dict),
}
_ALIASES = {"integer": "int", "number": "float", "boolean": "bool", "list": "array", "dict": "object"}


_SPEC_FIELDS = set('id version author summary lang cost resident spec_declared supports_service supports_arbitration environment operation_protocol arbitration_protocol arbitration resumption scheduling node_requirements compatible args inputs outputs waits emits request_schema config_schema result_channels extensions execution entry assets dependencies stream_inputs stream_outputs'.split())
_SEMANTIC_FIELDS = {'unit', 'frame', 'clock', 'encoding', 'shape', 'max_age_ms', 'rate_hz'}
_EXECUTION_FIELDS = {'side_effects', 'idempotent', 'retry', 'cancellation'}


def _extensions(value, path, fail):
    if not isinstance(value, dict) or any(not isinstance(k, str) or '.' not in k or not k.strip() for k in value):
        fail(path, 'must be an object with namespaced keys, e.g. com.acme.label; descriptive only')


def _semantic(value, path, fail):
    if not isinstance(value, dict):
        fail(path, 'must be an object')
        return
    for key, item in value.items():
        if key not in _SEMANTIC_FIELDS:
            fail(path + '.' + key, 'unknown semantic field')
        elif key in ('unit', 'frame', 'clock', 'encoding'):
            if not isinstance(item, str) or not item.strip():
                fail(path + '.' + key, 'must be a nonempty string')
        elif key == 'shape':
            if not isinstance(item, list) or not item or any(type(v) is not int or not 1 <= v <= 2147483647 for v in item):
                fail(path + '.shape', 'must be a nonempty array of positive 32-bit dimensions')
        elif type(item) not in (int, float) or not math.isfinite(item) or item <= 0:
            fail(path + '.' + key, 'must be a positive finite number')


@lru_cache(maxsize=512)
def _matches_id(ident):
    return _ID.fullmatch(ident) is not None


def validate_id(ident):
    """Return an empty string for a valid ID, otherwise a diagnostic."""
    if not isinstance(ident, str) or not _matches_id(ident):
        return (f"invalid primitive id '{ident}': expected R2R.<Name>[.<Name>...][__author]; "
                "segments start with a letter and contain only ASCII letters/digits; author is alphanumeric")
    return ""


def normalize_robot_models(value):
    """Parse declared models without dropping malformed entries."""
    def entry(model):
        if isinstance(model, dict):
            for key in sorted(model):
                if key not in ("vendor", "product"):
                    raise ValueError("robot model: unknown field " + key)
            if "vendor" not in model or not isinstance(model["vendor"], str):
                raise ValueError("robot model: vendor is required and must be a string")
            if "product" in model and not isinstance(model["product"], str):
                raise ValueError("robot model: product must be a string")
            vendor, product = model["vendor"], model.get("product", "")
        elif isinstance(model, str):
            vendor, slash, product = model.partition("/")
            if slash and not product:
                raise ValueError("robot model: product after '/' must be non-empty")
        else:
            raise ValueError("robot model: must be a string or object")
        def valid(text):
            return bool(text) and text == text.strip(" \t\n\r\v\f") and not any(ord(c) < 32 or ord(c) == 127 or c == "/" for c in text)
        if not valid(vendor):
            raise ValueError("robot model: vendor must be non-empty without surrounding whitespace, controls or '/'")
        if product and not valid(product):
            raise ValueError("robot model: invalid product")
        return {"vendor": vendor, **({"product": product} if product else {})}
    if not isinstance(value, list):
        return [entry(value)]
    models = []
    for i, model in enumerate(value):
        try:
            models.append(entry(model))
        except ValueError as error:
            raise ValueError(f"[{i}]: {error}") from error
    return models


def validate_scheduling_contract(value):
    """Validate scheduling metadata with the same defaults as the native runtime."""
    errors = []
    def fail(field, message):
        errors.append("scheduling" + ("." + field if field else "") + ": " + message)
    if not isinstance(value, dict):
        fail("", "must be an object")
        return errors
    choices = {"routing_mode": ("affinity", "pool"),
               "priority_class": ("critical", "high", "normal", "low"),
               "handoff_fallback": ("none", "pause_resume"),
               "state_model": ("partitioned", "mergeable")}
    fields = set(choices) | {"preemptible", "stateful_handoff", "min_replicas", "max_replicas", "deadline_ms", "target_miss_rate", "replica_safe", "state_format", "ram_mb", "vram_mb", "idle_timeout_ms", "stream"}
    for key in value:
        if key not in fields:
            fail(str(key), "unknown scheduling field")
    for key, allowed in choices.items():
        if key in value and value[key] not in allowed:
            fail(key, "invalid scheduling value")
    for key in ("preemptible", "stateful_handoff", "replica_safe"):
        if key in value and type(value[key]) is not bool:
            fail(key, "must be a boolean")
    if "stream" in value:
        stream = value["stream"]
        if not isinstance(stream, dict):
            fail("stream", "must be an object")
        else:
            allowed = {"input_mode", "output_mode", "partition_key", "queue_capacity", "frame_timeout_ms", "processing", "retry_safe", "output_pacing"}
            for key in stream:
                if key not in allowed:
                    fail("stream." + key, "unknown stream field")
            for key, choices in (("input_mode", ("partitioned", "broadcast")), ("output_mode", ("latest", "ordered"))):
                if stream.get(key) not in choices:
                    fail("stream." + key, "invalid stream policy")
            if "output_pacing" in stream:
                if stream["output_pacing"] not in ("none", "adaptive"):
                    fail("stream.output_pacing", "must be none or adaptive")
                if stream["output_pacing"] == "adaptive" and stream.get("output_mode") != "ordered":
                    fail("stream.output_pacing", "adaptive pacing requires ordered output")
                if stream["output_pacing"] == "adaptive" and stream.get("input_mode") != "partitioned":
                    fail("stream.output_pacing", "adaptive pacing requires partitioned input")
            if "processing" in stream:
                if stream["processing"] not in ("one_to_one", "zero_or_one", "one_to_many"):
                    fail("stream.processing", "invalid processing contract")
                if stream.get("input_mode") != "partitioned":
                    fail("stream.input_mode", "port processing requires partitioned input")
            if "retry_safe" in stream and type(stream["retry_safe"]) is not bool:
                fail("stream.retry_safe", "must be a boolean")
            if "partition_key" in stream and (not isinstance(stream["partition_key"], str) or not stream["partition_key"]):
                fail("stream.partition_key", "must be a nonempty JSON field path")
            if stream.get("input_mode") == "partitioned" and "partition_key" not in stream:
                fail("stream.partition_key", "is required for partitioned streams")
            for key, maximum in (("queue_capacity", 4096), ("frame_timeout_ms", 3600000)):
                if key in stream and (type(stream[key]) is not int or not 1 <= stream[key] <= maximum):
                    fail("stream." + key, "must be an integer in range")
        if value.get("replica_safe") is not True:
            fail("stream", "requires replica_safe=true")
    counts = [value.get("min_replicas", 1), value.get("max_replicas", 3)]
    for key, count in zip(("min_replicas", "max_replicas"), counts):
        if type(count) is not int or not 1 <= count <= 1000000:
            fail(key, "must be an integer between 1 and 1000000")
    if all(type(n) is int and 1 <= n <= 1000000 for n in counts) and counts[0] > counts[1]:
        fail("max_replicas", "must be at least min_replicas")
    for key in ("deadline_ms", "target_miss_rate"):
        if key not in value:
            continue
        number = value[key]
        try:
            finite = type(number) in (int, float) and math.isfinite(number)
        except OverflowError:
            finite = False
        if not finite:
            fail(key, "must be a finite number")
        elif (number <= 0 if key == "deadline_ms" else not 0 <= number <= 1):
            fail(key, "must be positive" if key == "deadline_ms" else "must be between 0 and 1")
    for key in ("ram_mb", "vram_mb"):
        if key in value:
            n = value[key]
            if type(n) not in (int, float) or not 0 <= n <= 1e9:
                fail(key, "must be a finite number between 0 and 1000000000")
    if "state_format" in value and (not isinstance(value["state_format"], str)
            or not 1 <= len(value["state_format"]) <= 128):
        fail("state_format", "must be a nonempty string of at most 128 characters")
    if "idle_timeout_ms" in value and (type(value["idle_timeout_ms"]) is not int
            or not 100 <= value["idle_timeout_ms"] <= 3600000):
        fail("idle_timeout_ms", "must be an integer between 100 and 3600000")
    if value.get("replica_safe") is True and value.get("stateful_handoff") is True and "state_format" not in value:
        fail("state_format", "is required for stateful replicas")
    if (value.get("routing_mode", "pool") == "pool" and value.get("stateful_handoff") is True
            and value.get("state_model", "partitioned") != "mergeable"):
        fail("stateful_handoff", "requires affinity routing")
    return errors


def validate_spec(spec):
    """Return all declaration errors, using the same rules as the native backend."""
    errors = []

    def fail(path, message):
        errors.append(f"{path}: {message}")

    if not isinstance(spec, dict):
        return ["spec: must be an object"]
    if not _SPEC_FIELDS.issuperset(spec):
        for key in spec:
            if key not in _SPEC_FIELDS:
                fail(str(key), 'unknown declaration field; namespaced descriptive metadata belongs in extensions')
    if 'extensions' in spec:
        _extensions(spec['extensions'], 'extensions', fail)
    if 'execution' in spec:
        execution = spec['execution']
        if not isinstance(execution, dict):
            fail('execution', 'must be an object')
        else:
            for key, value in execution.items():
                if key not in _EXECUTION_FIELDS:
                    fail('execution.' + key, 'unknown execution field')
                elif key == 'idempotent':
                    if type(value) is not bool:
                        fail('execution.idempotent', 'must be boolean')
                elif key == 'side_effects':
                    if not isinstance(value, list) or any(not isinstance(v, str) or not v.strip() for v in value):
                        fail('execution.side_effects', 'must be an array of nonempty strings')
                elif key == 'retry' and value not in ('never', 'safe'):
                    fail('execution.retry', 'must be never or safe')
                elif key == 'cancellation' and value not in ('unsupported', 'cooperative', 'controller_confirmed'):
                    fail('execution.cancellation', 'unsupported cancellation guarantee')
            if execution.get('retry') == 'safe' and execution.get('idempotent') is not True:
                fail('execution.retry', 'safe retry requires idempotent=true')
    if not isinstance(spec.get("id"), str):
        fail("id", "must be a string")
    elif validate_id(spec["id"]):
        fail("id", validate_id(spec["id"]))
    for field in ("version", "author"):
        if not isinstance(spec.get(field), str) or not spec[field].strip():
            fail(field, "is required and must be a non-empty string")
    if not isinstance(spec.get("summary"), str):
        fail("summary", "must be a string (may be empty)")
    if spec.get("lang") not in ("cpp", "python"):
        fail("lang", "must be cpp or python")
    if "cost" in spec:
        cost = spec["cost"]
        if (not isinstance(cost, (int, float)) or isinstance(cost, bool) or
                not 0 <= cost <= 1 or not math.isfinite(cost)):
            fail("cost", "must be a finite number between 0 and 1")
    for field in ("resident", "spec_declared", "supports_service", "supports_arbitration"):
        if field in spec and not isinstance(spec[field], bool):
            fail(field, "must be a boolean")
    for field in ("environment", "operation_protocol", "arbitration_protocol"):
        if field in spec and not isinstance(spec[field], str):
            fail(field, "must be a string")
    if "resumption" in spec:
        recovery = spec["resumption"]
        if not isinstance(recovery, dict):
            fail("resumption", "must be an object")
        else:
            for field in recovery:
                if field not in ("checkpoint_version", "restartable"):
                    fail("resumption." + field, "unknown field")
            if "checkpoint_version" in recovery and (not isinstance(recovery["checkpoint_version"], str) or not recovery["checkpoint_version"]):
                fail("resumption.checkpoint_version", "must be a nonempty string")
            if "restartable" in recovery and type(recovery["restartable"]) is not bool:
                fail("resumption.restartable", "must be boolean")
    if "arbitration" in spec and not isinstance(spec["arbitration"], dict):
        fail("arbitration", "must be an object")
    if "node_requirements" in spec and not isinstance(spec["node_requirements"], dict):
        fail("node_requirements", "must be an object")
    if "scheduling" in spec:
        errors.extend(validate_scheduling_contract(spec["scheduling"]))
    if "compatible" in spec:
        try:
            normalize_robot_models(spec["compatible"])
        except ValueError as error:
            fail("compatible", str(error))
    for field in ("args", "inputs", "outputs", "waits", "emits"):
        entries = spec.get(field)
        if not isinstance(entries, list):
            fail(field, "is required and must be an array")
            continue
        if not entries:
            continue
        names = set()
        for i, entry in enumerate(entries):
            path = f"{field}[{i}]"
            if not isinstance(entry, dict):
                fail(path, "must be an object")
                continue
            if field in ('args', 'inputs', 'outputs'):
                allowed = {'name', 'type', 'summary', 'required', 'extensions'}
                allowed |= {'default', 'enum'} if field == 'args' else {'method', 'semantic'}
                for key in entry:
                    if key not in allowed:
                        fail(path + '.' + str(key), 'unknown declaration field')
                if 'extensions' in entry:
                    _extensions(entry['extensions'], path + '.extensions', fail)
                if field != 'args' and 'semantic' in entry:
                    _semantic(entry['semantic'], path + '.semantic', fail)
            arg = field == "args"
            signal = field in ("waits", "emits")
            name = entry.get("name")
            if not isinstance(name, str) or not ((signal and name == "*") or
                                                (_ARG_NAME if arg else _PORT_NAME).fullmatch(name)):
                fail(path + ".name", "must be a non-empty ASCII identifier (ports/signals may start with a digit)")
            elif name in names:
                fail(path + ".name", "duplicate name")
            else:
                names.add(name)
            if "summary" in entry and not isinstance(entry["summary"], str):
                fail(path + ".summary", "must be a string")
            if "required" in entry and not isinstance(entry["required"], bool):
                fail(path + ".required", "must be a boolean")
            if arg:
                typ = entry.get("type", "any")
                if isinstance(typ, str):
                    typ = _ALIASES.get(typ, typ)
                if not isinstance(typ, str) or typ not in _TYPES:
                    fail(path + ".type", "unknown argument type")
                elif entry.get("default") is not None and not _TYPES[typ](entry["default"]):
                    fail(path + ".default", "argument default type mismatch")
                if "enum" in entry and not isinstance(entry["enum"], list):
                    fail(path + ".enum", "must be an array")
            elif field in ("inputs", "outputs"):
                if not isinstance(entry.get("type"), str) or not entry["type"].strip():
                    fail(path + ".type", "is required and must be a non-empty string")
                if entry.get("method", "stream") not in ("stream", "rpc"):
                    fail(path + ".method", "must be stream or rpc")
    if "config_schema" in spec:
        from r2r.request_contract import validate_schema
        try:
            validate_schema(spec["config_schema"], "config_schema")
            if spec["config_schema"].get("type") != "object":
                fail("config_schema.type", "must be object")
            if isinstance(spec.get("args"), list) and any(
                    isinstance(arg, dict) and arg.get("name") == "config" for arg in spec["args"]):
                fail("config_schema", "config is reserved; do not also declare it in args")
            request = spec.get("request_schema")
            properties = request.get("properties") if isinstance(request, dict) else None
            if isinstance(properties, dict) and "config" in properties:
                fail("config_schema", "config conflicts with request_schema")
        except (ValueError, AttributeError) as error:
            errors.append(str(error))
    if "request_schema" in spec:
        from r2r.request_contract import validate_schema
        schema = spec["request_schema"]
        try:
            validate_schema(schema)
            if schema.get("type") != "object":
                fail("request_schema.type", "must be object")
            arg_names = {arg.get("name") for arg in spec.get("args", [])
                         if isinstance(arg, dict) and isinstance(arg.get("name"), str)} if isinstance(spec.get("args"), list) else set()
            for name in schema.get("properties", {}):
                if not _ARG_NAME.fullmatch(name) or name.startswith("__") or name in ("channel", "profile"):
                    fail("request_schema.properties." + name, "must be a public ASCII identifier")
                if name in arg_names:
                    fail("request_schema.properties." + name, "conflicts with initialization argument")
        except ValueError as error:
            errors.append(str(error))
    if "result_channels" in spec:
        channels = spec["result_channels"]
        if not isinstance(channels, list):
            fail("result_channels", "must be an array")
        else:
            names = set()
            for i, channel in enumerate(channels):
                path = f"result_channels[{i}]"
                if not isinstance(channel, dict):
                    fail(path, "must be an object")
                    continue
                for key in channel:
                    if key not in {'name', 'type', 'summary', 'required', 'schema', 'extensions'}:
                        fail(path + '.' + str(key), 'unknown result field')
                if 'extensions' in channel:
                    _extensions(channel['extensions'], path + '.extensions', fail)
                if 'schema' in channel:
                    from r2r.request_contract import validate_schema
                    try:
                        validate_schema(channel['schema'], path + '.schema')
                        aliases = dict(integer='int', number='float', boolean='bool', list='array', dict='object')
                        declared_type = aliases.get(channel.get('type'), channel.get('type', 'any')) if isinstance(channel.get('type', 'any'), str) else None
                        schema_type = aliases.get(channel['schema'].get('type'), channel['schema'].get('type', 'any'))
                        if declared_type != 'any' and declared_type != schema_type:
                            fail(path + '.schema', 'schema type conflicts with channel type')
                    except (ValueError, AttributeError) as error:
                        errors.append(str(error))
                name = channel.get("name")
                if not isinstance(name, str) or not _ARG_NAME.fullmatch(name):
                    fail(path + ".name", "must be an ASCII identifier")
                elif name in names:
                    fail(path + ".name", "duplicate name")
                else:
                    names.add(name)
                typ = channel.get("type", "any")
                if isinstance(typ, str):
                    typ = _ALIASES.get(typ, typ)
                if not isinstance(typ, str) or (typ not in _TYPES and typ != "null"):
                    fail(path + ".type", "unknown result channel type")
                if "summary" in channel and not isinstance(channel["summary"], str):
                    fail(path + ".summary", "must be a string")
                if "required" in channel and not isinstance(channel["required"], bool):
                    fail(path + ".required", "must be a boolean")
    return errors


def require_valid_spec(spec, expected_id=None):
    errors = validate_spec(spec)
    if isinstance(spec, dict) and expected_id is not None:
        from .primitive_reference import split_reference
        identity, version = split_reference(expected_id)
        if spec.get("id") != identity:
            errors.append(f"id: declaration does not match requested primitive '{expected_id}'")
        if version is not None and spec.get("version") != version:
            errors.append(f"version: declaration does not match requested primitive '{expected_id}'")
    if errors:
        raise RuntimeError("Primitive spec validation failed\n  " + "\n  ".join(errors))
