"""Versioned, JSON-only workflow IR. No runtime expressions or source evaluation."""
import hashlib
import json
import math
import re
from dataclasses import dataclass

WORKFLOW_VERSION = 'r2r.workflow.v1'
CAPABILITY_VERSION = 'r2r.capabilities.v1'
BINDING_VERSION = 'r2r.workflow.bindings.v1'
IDENTIFIER = re.compile(r'^[A-Za-z][A-Za-z0-9_-]{0,63}$')
MAX_JSON_BYTES = 65536


class ValidationError(ValueError):
    def __init__(self, path, message):
        self.path = path
        super().__init__(path + ': ' + message)


def fail(path, message):
    raise ValidationError(path, message)


def canonical(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=False, allow_nan=False,
                      separators=(',', ':'))


def clone(value):
    def check(item, depth=0):
        if depth > 64:
            fail('document', 'JSON nesting exceeds 64 levels')
        if isinstance(item, dict):
            if any(not isinstance(k, str) for k in item):
                fail('document', 'JSON object keys must be strings')
            for child in item.values():
                check(child, depth + 1)
        elif isinstance(item, list):
            for child in item:
                check(child, depth + 1)
        elif type(item) not in (str, int, float, bool, type(None)):
            fail('document', 'JSON values required')
        elif type(item) is float and not math.isfinite(item):
            fail('document', 'finite numbers required')
    check(value)
    return json.loads(canonical(value))


def bounded(value, path):
    try:
        raw = canonical(clone(value))
    except (TypeError, ValueError, OverflowError, RecursionError):
        fail(path, 'finite JSON data required')
    if len(raw.encode('utf-8')) > MAX_JSON_BYTES:
        fail(path, 'JSON exceeds 64 KiB; use Stream/resource references for large data')
    return json.loads(raw)


def object_fields(value, required, optional, path):
    if not isinstance(value, dict):
        fail(path, 'object required')
    if set(value) - set(required) - set(optional):
        fail(path, 'unknown fields: ' + ', '.join(sorted(set(value) - set(required) - set(optional))))
    if set(required) - set(value):
        fail(path, 'missing fields: ' + ', '.join(sorted(set(required) - set(value))))


def identifier(value, path):
    if not isinstance(value, str) or not IDENTIFIER.fullmatch(value):
        fail(path, 'expected [A-Za-z][A-Za-z0-9_-]{0,63}')


def check_schema(schema, path):
    """Deliberately small JSON Schema subset; reject unsupported keywords."""
    object_fields(schema, {'type'}, {'properties', 'required', 'additionalProperties', 'items',
                                    'enum', 'minimum', 'maximum', 'description'}, path)
    kind = schema['type']
    if not isinstance(kind, str) or kind not in ('object', 'array', 'string', 'integer', 'number', 'boolean', 'null'):
        fail(path + '.type', 'unsupported type')
    allowed = {'object': {'properties', 'required', 'additionalProperties'}, 'array': {'items'},
               'number': {'minimum', 'maximum'}, 'integer': {'minimum', 'maximum'}}.get(kind, set())
    if set(schema) - allowed - {'type', 'enum', 'description'}:
        fail(path, 'keyword does not apply to this type')
    if 'description' in schema and not isinstance(schema['description'], str):
        fail(path + '.description', 'string required')
    if kind == 'object':
        properties = schema.get('properties', {})
        if not isinstance(properties, dict):
            fail(path + '.properties', 'object required')
        for key, child in properties.items():
            identifier(key, path + '.properties')
            check_schema(child, path + '.properties.' + key)
        required = schema.get('required', [])
        if (not isinstance(required, list) or any(not isinstance(k, str) for k in required)
                or len(set(required)) != len(required) or set(required) - set(properties)):
            fail(path + '.required', 'unique declared property names required')
        if type(schema.get('additionalProperties', True)) is not bool:
            fail(path + '.additionalProperties', 'boolean required')
    if kind == 'array':
        if 'items' not in schema:
            fail(path + '.items', 'item schema required')
        check_schema(schema['items'], path + '.items')
    for bound in ('minimum', 'maximum'):
        if bound in schema and (type(schema[bound]) not in (int, float) or not math.isfinite(schema[bound])):
            fail(path + '.' + bound, 'finite number required')
    if schema.get('minimum', -math.inf) > schema.get('maximum', math.inf):
        fail(path, 'minimum exceeds maximum')
    if 'enum' in schema:
        values = schema['enum']
        if not isinstance(values, list) or not values:
            fail(path + '.enum', 'nonempty array required')
        plain = {k: v for k, v in schema.items() if k != 'enum'}
        for i, value in enumerate(values):
            validate_value(value, plain, path + '.enum[' + str(i) + ']')
        if len({canonical(v) for v in values}) != len(values):
            fail(path + '.enum', 'duplicate values')


def validate_value(value, schema, path):
    kind = schema['type']
    matches = {'object': isinstance(value, dict), 'array': isinstance(value, list),
               'string': isinstance(value, str), 'integer': type(value) is int,
               'number': type(value) in (int, float), 'boolean': type(value) is bool,
               'null': value is None}[kind]
    if not matches:
        fail(path, 'expected ' + kind)
    if kind in ('integer', 'number'):
        if type(value) is float and not math.isfinite(value):
            fail(path, 'finite number required')
        if value < schema.get('minimum', -math.inf) or value > schema.get('maximum', math.inf):
            fail(path, 'outside numeric bounds')
    if 'enum' in schema and canonical(value) not in {canonical(v) for v in schema['enum']}:
        fail(path, 'value is outside enum')
    if kind == 'object':
        properties = schema.get('properties', {})
        if set(schema.get('required', [])) - set(value):
            fail(path, 'missing required properties')
        if not schema.get('additionalProperties', True) and set(value) - set(properties):
            fail(path, 'unknown properties: ' + ', '.join(sorted(set(value) - set(properties))))
        for key, child in value.items():
            if key in properties:
                validate_value(child, properties[key], path + '.' + key)
    elif kind == 'array':
        for i, child in enumerate(value):
            validate_value(child, schema['items'], path + '[' + str(i) + ']')


def reference_schema(reference, environment, path):
    if not isinstance(reference, str):
        fail(path, 'reference must be a string')
    parts = reference.split('.')
    if parts[0] == 'input':
        schema = environment['input']
        parts = parts[1:]
    elif parts[0] == 'loop' and 'loop' in environment:
        schema = environment['loop']
        parts = parts[1:]
    elif len(parts) >= 2 and parts[0] == 'steps':
        if parts[1] not in environment['steps']:
            fail(path, 'step is unavailable in this scope: ' + parts[1])
        schema = environment['steps'][parts[1]]
        parts = parts[2:]
    else:
        fail(path, 'reference must start with input, steps.<id>, or loop inside a loop')
    for key in parts:
        if schema['type'] != 'object' or key not in schema.get('properties', {}):
            fail(path, 'unknown field: ' + key)
        if key not in schema.get('required', []):
            fail(path, 'optional fields cannot be referenced without a total-value adapter: ' + key)
        schema = schema['properties'][key]
    return schema


def assignable(source, target, path):
    if source['type'] != target['type'] and not (source['type'] == 'integer' and target['type'] == 'number'):
        fail(path, 'reference type is incompatible with target')
    if 'enum' in target and ('enum' not in source or
            not {canonical(v) for v in source['enum']} <= {canonical(v) for v in target['enum']}):
        fail(path, 'reference does not guarantee target enum')
    for bound in ('minimum', 'maximum'):
        if bound in target:
            if bound not in source or (source[bound] < target[bound] if bound == 'minimum' else source[bound] > target[bound]):
                fail(path, 'reference does not guarantee numeric bounds')
    if target['type'] == 'object':
        sp = source.get('properties', {})
        tp = target.get('properties', {})
        if set(target.get('required', [])) - set(source.get('required', [])):
            fail(path, 'reference does not guarantee required fields')
        if not target.get('additionalProperties', True):
            if source.get('additionalProperties', True) or set(sp) - set(tp):
                fail(path, 'reference may include undeclared fields')
        for key in set(sp) & set(tp):
            assignable(sp[key], tp[key], path + '.' + key)
    elif target['type'] == 'array':
        assignable(source['items'], target['items'], path + '[]')


def check_template(value, schema, environment, path):
    if isinstance(value, dict) and '$ref' in value:
        if set(value) != {'$ref'}:
            fail(path, '$ref must be the entire value')
        assignable(reference_schema(value['$ref'], environment, path), schema, path)
    elif schema['type'] == 'object' and isinstance(value, dict):
        properties = schema.get('properties', {})
        if set(schema.get('required', [])) - set(value):
            fail(path, 'missing required properties')
        if not schema.get('additionalProperties', True) and set(value) - set(properties):
            fail(path, 'undeclared properties')
        for key, child in value.items():
            if key not in properties:
                # Opaque extensions are literal JSON, not hidden expressions.
                if contains_reference(child):
                    fail(path + '.' + key, 'references require declared properties')
            else:
                check_template(child, properties[key], environment, path + '.' + key)
        if 'enum' in schema:
            if contains_reference(value):
                fail(path, 'object enum requires a literal value or whole-object reference')
            validate_value(value, schema, path)
    elif schema['type'] == 'array' and isinstance(value, list):
        for i, child in enumerate(value):
            check_template(child, schema['items'], environment, path + '[' + str(i) + ']')
        if 'enum' in schema:
            if contains_reference(value):
                fail(path, 'array enum requires a literal value or whole-array reference')
            validate_value(value, schema, path)
    else:
        validate_value(value, schema, path)


def contains_reference(value):
    if isinstance(value, dict):
        return '$ref' in value or any(contains_reference(v) for v in value.values())
    return isinstance(value, list) and any(contains_reference(v) for v in value)


def resolve(value, inputs, steps, local=None):
    if isinstance(value, dict):
        if set(value) == {'$ref'}:
            parts = value['$ref'].split('.')
            result = inputs if parts[0] == 'input' else local if parts[0] == 'loop' else steps[parts[1]]
            for key in parts[1:] if parts[0] in ('input', 'loop') else parts[2:]:
                result = result[key]
            return clone(result)
        return {key: resolve(child, inputs, steps, local) for key, child in value.items()}
    if isinstance(value, list):
        return [resolve(child, inputs, steps, local) for child in value]
    return value


@dataclass(frozen=True)
class CompiledWorkflow:
    """Canonical bytes are immutable; callers receive detached document copies."""
    payload: str
    revision: str

    @property
    def document(self):
        return json.loads(self.payload)


def compile_workflow(workflow, capabilities, bindings, subflows=()):
    documents = [clone(workflow)] + [clone(w) for w in subflows]
    capabilities, bindings = clone(capabilities), clone(bindings)
    object_fields(capabilities, {'schema_version', 'capabilities'}, set(), 'capabilities')
    object_fields(bindings, {'schema_version', 'capabilities'}, set(), 'bindings')
    if capabilities['schema_version'] != CAPABILITY_VERSION:
        fail('capabilities.schema_version', 'unsupported version')
    if bindings['schema_version'] != BINDING_VERSION:
        fail('bindings.schema_version', 'unsupported version')
    contracts = capabilities['capabilities']
    deployment = bindings['capabilities']
    if not isinstance(contracts, dict) or not isinstance(deployment, dict):
        fail('capabilities', 'capabilities mappings required')
    for name, contract in contracts.items():
        identifier(name, 'capabilities.' + name)
        object_fields(contract, {'input_schema', 'output_schema'}, {'description'}, 'capabilities.' + name)
        if 'description' in contract and not isinstance(contract['description'], str):
            fail('capabilities.' + name + '.description', 'string required')
        for side in ('input_schema', 'output_schema'):
            check_schema(contract[side], 'capabilities.' + name + '.' + side)
    if set(deployment) - set(contracts):
        fail('bindings.capabilities', 'binding has no capability contract')
    for name, binding in deployment.items():
        object_fields(binding, {'adapter', 'config'}, {'devices', 'resources'}, 'bindings.' + name)
        identifier(binding['adapter'], 'bindings.' + name + '.adapter')
        if not isinstance(binding['config'], dict):
            fail('bindings.' + name + '.config', 'object required')
        if 'devices' in binding or 'resources' in binding:
            if binding['adapter'] != 'managed_action':
                fail('bindings.' + name, 'device claims and resource pins require managed_action')
        devices = binding.get('devices', [])
        if (not isinstance(devices, list) or any(not isinstance(d, str) or
                not re.fullmatch(r'[A-Za-z][A-Za-z0-9_.:/-]{0,127}', d) for d in devices)
                or len(set(devices)) != len(devices) or len(devices) > 16):
            fail('bindings.' + name + '.devices', 'at most 16 unique device IDs required')
        pins = binding.get('resources', {})
        if not isinstance(pins, dict) or len(pins) > 16:
            fail('bindings.' + name + '.resources', 'at most 16 named resource pins required')
        for alias, pin in pins.items():
            identifier(alias, 'bindings.' + name + '.resources')
            pp = 'bindings.' + name + '.resources.' + alias
            object_fields(pin, {'resource', 'version', 'fingerprint'}, {'spec_digest'}, pp)
            for field in ('resource', 'version'):
                if not isinstance(pin[field], str) or not 1 <= len(pin[field]) <= 128:
                    fail(pp + '.' + field, 'nonempty string of at most 128 characters required')
            if not isinstance(pin['fingerprint'], str) or not 1 <= len(pin['fingerprint']) <= 256:
                fail(pp + '.fingerprint', 'nonempty resolver fingerprint of at most 256 characters required')
            if 'spec_digest' in pin and (not isinstance(pin['spec_digest'], str) or
                                       not re.fullmatch(r'[0-9a-f]{64}', pin['spec_digest'])):
                fail(pp + '.spec_digest', 'lowercase SHA-256 descriptor digest required')

    library = {}
    for w in documents:
        path = 'workflow.' + str(w.get('id', '?')) if isinstance(w, dict) else 'workflow'
        object_fields(w, {'schema_version', 'id', 'input_schema', 'output_schema', 'steps', 'outputs'},
                      {'description', 'events'}, path)
        if 'description' in w and not isinstance(w['description'], str):
            fail(path + '.description', 'string required')
        if w['schema_version'] != WORKFLOW_VERSION:
            fail(path + '.schema_version', 'unsupported version')
        identifier(w['id'], path + '.id')
        if w['id'] in library:
            fail(path + '.id', 'duplicate workflow')
        library[w['id']] = w
        for side in ('input_schema', 'output_schema'):
            check_schema(w[side], path + '.' + side)
    from .control_contracts import compile_control
    all_events = {}
    for name, w in library.items():
        if not isinstance(w.get('events', {}), dict):
            fail('workflow.' + name + '.events', 'event schema mapping required')
        for event, schema in w.get('events', {}).items():
            identifier(event, 'workflow.' + name + '.events')
            check_schema(schema, 'workflow.' + name + '.events.' + event)
            if event in all_events and canonical(all_events[event]) != canonical(schema):
                fail('workflow.' + name + '.events.' + event, 'inconsistent schema across subflows')
            all_events[event] = schema
    graph = {name: set() for name in library}
    for name, w in library.items():
        seen = set()
        def sequence(nodes, available, path, depth=0, local=None):
            if depth > 32:
                fail(path, 'nesting exceeds 32 levels')
            if not isinstance(nodes, list):
                fail(path, 'steps must be an array')
            available = dict(available)
            for index, node in enumerate(nodes):
                np = path + '[' + str(index) + ']'
                if not isinstance(node, dict):
                    fail(np, 'node object required')
                kind = node.get('type')
                if not isinstance(kind, str):
                    fail(np + '.type', 'string required')
                required = {'call': {'capability', 'inputs'}, 'subflow': {'workflow', 'inputs'},
                            'switch': {'value', 'cases', 'default'},
                            'wait_event': {'event', 'correlation', 'timeout_s'},
                            'scope': {'steps', 'timeout_s', 'output_schema', 'outputs'},
                            'parallel': {'mode', 'branches'},
                            'foreach': {'items', 'max_items', 'steps', 'output_schema', 'outputs'},
                            'repeat': {'count', 'steps', 'output_schema', 'outputs'}}.get(kind)
                if required is None:
                    fail(np + '.type', 'unsupported workflow node')
                optional = {'call': {'timeout_s'}, 'scope': {'on_timeout', 'on_error', 'interrupt', 'on_interrupt'},
                            'repeat': {'until', 'collect'}, 'wait_event': {'since'}}.get(kind, set())
                object_fields(node, {'id', 'type'} | required, {'description'} | optional, np)
                if 'description' in node and not isinstance(node['description'], str):
                    fail(np + '.description', 'string required')
                identifier(node['id'], np + '.id')
                if node['id'] in seen:
                    fail(np + '.id', 'node IDs must be unique within a workflow')
                seen.add(node['id'])
                env = {'input': w['input_schema'], 'steps': available, **({'loop': local} if local else {})}
                if kind in ('call', 'subflow'):
                    target = node['capability' if kind == 'call' else 'workflow']
                    if not isinstance(target, str):
                        fail(np, 'target ID must be a string')
                    if kind == 'call':
                        if target not in contracts or target not in deployment:
                            fail(np + '.capability', 'capability contract or binding is missing')
                        contract = contracts[target]
                        timeout = node.get('timeout_s', 60)
                        if type(timeout) not in (int, float) or not math.isfinite(timeout) or not 0 < timeout <= 3600:
                            fail(np + '.timeout_s', 'expected 0 < timeout <= 3600')
                    else:
                        if target not in library:
                            fail(np + '.workflow', 'subflow is missing')
                        graph[name].add(target)
                        contract = library[target]
                    check_template(node['inputs'], contract['input_schema'], env, np + '.inputs')
                    available[node['id']] = contract['output_schema']
                elif kind == 'switch':
                    selector = node['value']
                    if isinstance(selector, dict) and set(selector) == {'$ref'}:
                        schema = reference_schema(selector['$ref'], env, np + '.value')
                    else:
                        if type(selector) not in (str, int, float, bool, type(None)):
                            fail(np + '.value', 'scalar or typed reference required')
                        schema = {'type': {str: 'string', int: 'integer', float: 'number',
                                           bool: 'boolean', type(None): 'null'}[type(selector)]}
                    if schema['type'] in ('object', 'array'):
                        fail(np + '.value', 'switch requires a scalar')
                    if not isinstance(node['cases'], list) or not node['cases']:
                        fail(np + '.cases', 'nonempty array required')
                    cases = set()
                    for i, case in enumerate(node['cases']):
                        cp = np + '.cases[' + str(i) + ']'
                        object_fields(case, {'equals', 'steps'}, set(), cp)
                        validate_value(case['equals'], schema, cp + '.equals')
                        key = canonical(case['equals'])
                        if key in cases:
                            fail(cp, 'duplicate switch case')
                        cases.add(key)
                        sequence(case['steps'], available, cp + '.steps', depth + 1, local)
                    sequence(node['default'], available, np + '.default', depth + 1, local)
                    # Branch-local values never leak. Use subflow outputs for merges.
                else:
                    def children(nodes, inherited, child_path, child_local):
                        return sequence(nodes, inherited, child_path, depth + 1, child_local)
                    available[node['id']] = compile_control(node, env, np, children, w.get('events', {}))
            return available
        available = sequence(w['steps'], {}, 'workflow.' + name + '.steps')
        check_template(w['outputs'], w['output_schema'],
                       {'input': w['input_schema'], 'steps': available}, 'workflow.' + name + '.outputs')
    heights, active = {}, set()
    def visit(name):
        if name in active:
            fail('workflow.' + name, 'recursive subflows are unsupported')
        if name in heights:
            return heights[name]
        if len(active) > 32:
            fail('workflow.' + name, 'subflow depth exceeds 32')
        active.add(name)
        height = 1 + max((visit(child) for child in sorted(graph[name])), default=0)
        active.remove(name)
        if height > 32:
            fail('workflow.' + name, 'subflow depth exceeds 32')
        heights[name] = height
        return height
    for name in graph:
        visit(name)
    claim_cache = {}
    def claimed(nodes):
        devices = set()
        for node in nodes:
            kind = node['type']
            if kind == 'call':
                devices.update(deployment[node['capability']].get('devices', []))
            elif kind == 'subflow':
                target = node['workflow']
                if target not in claim_cache:
                    claim_cache[target] = claimed(library[target]['steps'])
                devices.update(claim_cache[target])
            elif kind == 'parallel':
                used = set()
                for branch in node['branches']:
                    branch_devices = claimed(branch['steps'])
                    if used & branch_devices:
                        fail('workflow.parallel.' + node['id'], 'parallel branches share devices: ' +
                             ', '.join(sorted(used & branch_devices)))
                    used.update(branch_devices)
                devices.update(used)
            elif kind == 'switch':
                for case in node['cases']:
                    devices.update(claimed(case['steps']))
                devices.update(claimed(node['default']))
            elif kind in ('scope', 'repeat', 'foreach'):
                devices.update(claimed(node['steps']))
                for handler in ('on_timeout', 'on_error', 'on_interrupt'):
                    if handler in node:
                        devices.update(claimed(node[handler]['steps']))
        return devices
    for w in library.values():
        claimed(w['steps'])
    payload = canonical({'entry': workflow['id'], 'workflows': library,
                         'capabilities': capabilities, 'bindings': bindings})
    if len(payload.encode()) > 1048576:
        fail('workflow', 'compiled definition exceeds 1 MiB')
    return CompiledWorkflow(payload, hashlib.sha256(payload.encode()).hexdigest())
