"""Synchronous invocation contracts; mirrored by core/request_contract.hpp.

Stream/Blob ports and initialization arguments keep their separate contracts.
Only explicitly declared request_schema opts a primitive into these rules.
"""
import copy
import math
import re
from functools import lru_cache

_TYPES = {
    'any': lambda v: True,
    'object': lambda v: isinstance(v, dict),
    'array': lambda v: isinstance(v, list),
    'string': lambda v: isinstance(v, str),
    'integer': lambda v: type(v) is int,
    'number': lambda v: type(v) in (int, float) and math.isfinite(v),
    'boolean': lambda v: type(v) is bool,
    'null': lambda v: v is None,
}
_KEYWORDS = {'type', 'properties', 'required', 'items', 'enum',
             'additionalProperties', 'title', 'description', 'default',
             'minimum', 'maximum', 'exclusiveMinimum', 'exclusiveMaximum',
             'minLength', 'maxLength', 'minItems', 'maxItems', 'pattern'}

_NUMERIC_BOUNDS = frozenset(('minimum', 'maximum', 'exclusiveMinimum', 'exclusiveMaximum'))
_LENGTH_BOUNDS = frozenset(('minLength', 'maxLength', 'minItems', 'maxItems'))
_CONSTRAINTS = _NUMERIC_BOUNDS | _LENGTH_BOUNDS | {'pattern'}


@lru_cache(maxsize=256)
def _pattern(pattern):
    """Compile one anchored ASCII character class without backtracking."""
    if not isinstance(pattern, str) or len(pattern) > 256:
        raise ValueError('pattern must be an anchored ASCII character class')
    match = re.fullmatch(r'\^\[([^\]\\]+)\](\+|\*|\?|\{[0-9]+(?:,[0-9]*)?\})\$', pattern)
    if not match:
        raise ValueError('pattern supports ^[ASCII-character-class]+$, *, ?, or {min,max} only')
    body, repeat = match.groups()
    chars, i = set(), 0
    while i < len(body):
        start = ord(body[i])
        if not 32 <= start < 127 or body[i] in '^[]':
            raise ValueError('invalid ASCII pattern class')
        if i + 2 < len(body) and body[i + 1] == '-':
            end = ord(body[i + 2])
            if not start <= end < 127 or body[i + 2] in '^[]':
                raise ValueError('invalid ASCII pattern range')
            chars.update(range(start, end + 1))
            i += 3
        else:
            chars.add(start)
            i += 1
    low, high = {'+': (1, None), '*': (0, None), '?': (0, 1)}.get(repeat, (0, None))
    if repeat.startswith('{'):
        bounds = repeat[1:-1].split(',')
        if any(len(v) > 9 for v in bounds):
            raise ValueError('pattern repetition exceeds supported bound')
        low = int(bounds[0])
        high = int(bounds[-1]) if bounds[-1] else None
        if len(bounds) == 1:
            high = low
        if high is not None and high < low:
            raise ValueError('pattern repetition bounds are reversed')
    return frozenset(chars), low, high


def _equal(left, right):
    # JSON boolean true is not the number 1, including inside arrays/objects.
    if isinstance(left, bool) or isinstance(right, bool):
        return type(left) is type(right) and left == right
    if isinstance(left, dict) and isinstance(right, dict):
        return left.keys() == right.keys() and all(_equal(left[k], right[k]) for k in left)
    if isinstance(left, list) and isinstance(right, list):
        return len(left) == len(right) and all(_equal(a, b) for a, b in zip(left, right))
    return left == right


def validate_schema(schema, path='request_schema', depth=0):
    """Validate the supported JSON Schema subset; unknown constraints fail closed."""
    def need(ok, message):
        if not ok:
            raise ValueError(f'{path}: {message}')
    need(depth < 32 and isinstance(schema, dict), 'schema must be an object with depth < 32')
    for key in schema:
        if key not in _KEYWORDS:
            need(False, f'unsupported schema keyword {key}')
    if 'type' in schema:
        need(isinstance(schema['type'], str) and schema['type'] in _TYPES, 'unsupported schema type')
    for key in ('title', 'description'):
        if key in schema:
            need(isinstance(schema[key], str), f'{key} must be a string')
    properties = schema.get('properties', {})
    need(isinstance(properties, dict), 'properties must be an object')
    for name, child in properties.items():
        need(isinstance(name, str), 'property names must be strings')
        validate_schema(child, f'{path}.properties.{name}', depth + 1)
    required = schema.get('required', [])
    need(isinstance(required, list), 'required must be an array')
    seen = set()
    for name in required:
        need(isinstance(name, str), 'required entries must be strings')
        need(name not in seen, 'duplicate required field')
        seen.add(name)
        need(name in properties, f'required field {name} must be declared in properties')
    if 'enum' in schema:
        need(isinstance(schema['enum'], list) and len(schema['enum']) > 0, 'enum must be a nonempty array')
    if 'additionalProperties' in schema:
        need(type(schema['additionalProperties']) is bool, 'additionalProperties must be boolean')
    if 'items' in schema:
        validate_schema(schema['items'], path + '.items', depth + 1)
    if not _CONSTRAINTS.isdisjoint(schema):
        _validate_constraints(schema, path)
    if 'default' in schema:
        normalize_value(schema['default'], schema, path + '.default')


def _validate_constraints(schema, path):
    def need(ok, message):
        if not ok:
            raise ValueError(f'{path}: {message}')
    for key, bound in schema.items():
        if key in _NUMERIC_BOUNDS:
            need(schema.get('type') in ('integer', 'number'), key + ' requires integer or number type')
            need(type(bound) in (int, float) and math.isfinite(bound), key + ' must be finite numeric')
        elif key in _LENGTH_BOUNDS:
            need(schema.get('type') == ('string' if key.endswith('Length') else 'array'), key + ' requires matching type')
            need(type(bound) is int and 0 <= bound <= 2147483647, key + ' must be a nonnegative 32-bit integer')
    if 'minimum' in schema and 'maximum' in schema:
        need(schema['minimum'] <= schema['maximum'], 'minimum exceeds maximum')
    if 'minLength' in schema and 'maxLength' in schema:
        need(schema['minLength'] <= schema['maxLength'], 'minLength exceeds maxLength')
    if 'minItems' in schema and 'maxItems' in schema:
        need(schema['minItems'] <= schema['maxItems'], 'minItems exceeds maxItems')
    if 'pattern' in schema:
        need(schema.get('type') == 'string', 'pattern requires string type')
        try:
            _pattern(schema['pattern'])
        except (ValueError, TypeError) as error:
            need(False, str(error))


def _validate_value_constraints(value, schema, path):
    if type(value) in (int, float):
        if 'minimum' in schema and value < schema['minimum']:
            raise ValueError(f'{path}: violates minimum')
        if 'maximum' in schema and value > schema['maximum']:
            raise ValueError(f'{path}: violates maximum')
        if 'exclusiveMinimum' in schema and value <= schema['exclusiveMinimum']:
            raise ValueError(f'{path}: violates exclusiveMinimum')
        if 'exclusiveMaximum' in schema and value >= schema['exclusiveMaximum']:
            raise ValueError(f'{path}: violates exclusiveMaximum')
    elif isinstance(value, str):
        if ('minLength' in schema and len(value) < schema['minLength']) or ('maxLength' in schema and len(value) > schema['maxLength']):
            raise ValueError(f'{path}: length outside declared bounds')
    elif isinstance(value, list):
        if ('minItems' in schema and len(value) < schema['minItems']) or ('maxItems' in schema and len(value) > schema['maxItems']):
            raise ValueError(f'{path}: length outside declared bounds')
    if isinstance(value, str) and 'pattern' in schema:
        chars, low, high = _pattern(schema['pattern'])
        if len(value) < low or (high is not None and len(value) > high) or any(ord(c) not in chars for c in value):
            raise ValueError(f'{path}: pattern mismatch')


def normalize_value(value, schema, path='request', *, bindings=False, defaults=True):
    """Copy, fill declared defaults, and validate; bindings defer value checks in lint."""
    if bindings and isinstance(value, dict) and any(isinstance(value.get(k), str) for k in ('from', '$ref')):
        if 'default' in value:
            normalize_value(value['default'], schema, path + '.default')
        return copy.deepcopy(value)
    typ = schema.get('type', 'any')
    if not _TYPES[typ](value):
        raise ValueError(f'{path}: type mismatch: {typ}')
    if 'enum' in schema and not any(_equal(value, item) for item in schema['enum']):
        raise ValueError(f'{path}: outside enum')
    if not _CONSTRAINTS.isdisjoint(schema):
        _validate_value_constraints(value, schema, path)
    if isinstance(value, dict):
        result = value.copy()
    elif type(value) in (str, int, float, bool, type(None)) or isinstance(value, list) and 'items' in schema:
        result = value
    else:
        result = copy.deepcopy(value)
    if isinstance(result, dict):
        properties = schema.get('properties', {})
        for name, child in properties.items():
            if defaults and name not in result and 'default' in child:
                result[name] = copy.deepcopy(child['default'])
        for name in schema.get('required', []):
            if name not in result:
                raise ValueError(f'{path}.{name}: missing required field')
        for name in result:
            if name in properties:
                result[name] = normalize_value(result[name], properties[name], path + '.' + name, bindings=bindings, defaults=defaults)
            elif not schema.get('additionalProperties', True):
                raise ValueError(f'{path}.{name}: unknown field')
            else:
                result[name] = copy.deepcopy(result[name])
    if isinstance(result, list) and 'items' in schema:
        result = [normalize_value(item, schema['items'], f'{path}[{i}]', bindings=bindings, defaults=defaults)
                  for i, item in enumerate(result)]
    return result


def request_payload(spec, payload, *, finite=False):
    """Split finite params into initialization and call input only for new contracts."""
    if 'request_schema' not in spec:
        result = copy.deepcopy(payload)
        if finite and 'config_schema' in spec and isinstance(result, dict):
            result.pop('config', None)
        return result
    if not isinstance(payload, dict):
        raise ValueError('request: must be an object')
    if finite:
        initialization = {arg['name'] for arg in spec.get('args', [])}
        if 'config_schema' in spec:
            initialization.add('config')
        payload = {key: value for key, value in payload.items()
                   if key not in initialization and not key.startswith('__')
                   and key not in ('channel', 'profile')}
    return normalize_value(payload, spec['request_schema'])
