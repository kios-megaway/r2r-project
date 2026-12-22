"""Static contracts for structured control nodes; shared lexical scope rules."""
from .contracts import (assignable, check_schema, check_template, fail, identifier,
                        object_fields, reference_schema)


def record_schema(properties):
    return {'type': 'object', 'properties': properties, 'required': list(properties),
            'additionalProperties': False}


def timeout(value, path):
    import math
    if type(value) not in (int, float) or not math.isfinite(value) or not 0 < value <= 3600:
        fail(path, 'expected 0 < timeout <= 3600')


def value_schema(value, env, path):
    if isinstance(value, dict) and set(value) == {'$ref'}:
        return reference_schema(value['$ref'], env, path)
    kinds = {str: 'string', int: 'integer', float: 'number', bool: 'boolean', type(None): 'null'}
    if type(value) not in kinds:
        fail(path, 'scalar or typed reference required')
    return {'type': kinds[type(value)]}


def compile_control(node, env, path, sequence, events):
    """sequence(nodes, available, path, local) returns child-local step schemas."""
    kind = node['type']
    available, local = env['steps'], env.get('loop')
    if kind == 'wait_event':
        identifier(node['event'], path + '.event')
        if node['event'] not in events:
            fail(path + '.event', 'event schema is not declared in this workflow')
        check_template(node['correlation'], {'type': 'string'}, env, path + '.correlation')
        timeout(node['timeout_s'], path + '.timeout_s')
        if node.get('since', 'wait_start') not in ('wait_start', 'run_start'):
            fail(path + '.since', 'expected wait_start or run_start')
        return events[node['event']]

    def result(container, scope, cp, loop=local):
        check_schema(container['output_schema'], cp + '.output_schema')
        check_template(container['outputs'], container['output_schema'],
                       {'input': env['input'], 'steps': scope, **({'loop': loop} if loop else {})}, cp + '.outputs')
        return container['output_schema']

    if kind == 'scope':
        timeout(node['timeout_s'], path + '.timeout_s')
        child = sequence(node['steps'], available, path + '.steps', local)
        output = result(node, child, path)
        if 'on_interrupt' in node and 'interrupt' not in node:
            fail(path + '.on_interrupt', 'interrupt declaration required')
        if 'interrupt' in node:
            ip = path + '.interrupt'
            object_fields(node['interrupt'], {'event', 'correlation'}, set(), ip)
            identifier(node['interrupt']['event'], ip + '.event')
            if node['interrupt']['event'] not in events:
                fail(ip + '.event', 'event schema is not declared in this workflow')
            check_template(node['interrupt']['correlation'], {'type': 'string'}, env, ip + '.correlation')
        for handler in ('on_timeout', 'on_error', 'on_interrupt'):
            if handler in node:
                hp = path + '.' + handler
                object_fields(node[handler], {'steps', 'outputs'}, set(), hp)
                handled = sequence(node[handler]['steps'], available, hp + '.steps', local)
                check_template(node[handler]['outputs'], output,
                               {**env, 'steps': handled}, hp + '.outputs')
        return output
    if kind == 'parallel':
        if node['mode'] not in ('all', 'first'):
            fail(path + '.mode', 'expected all or first')
        branches = node['branches']
        if not isinstance(branches, list) or not 1 <= len(branches) <= 16:
            fail(path + '.branches', 'expected 1..16 branches')
        schemas = {}
        for index, branch in enumerate(branches):
            bp = path + '.branches[' + str(index) + ']'
            object_fields(branch, {'id', 'steps', 'output_schema', 'outputs'}, set(), bp)
            identifier(branch['id'], bp + '.id')
            if branch['id'] in schemas:
                fail(bp + '.id', 'duplicate branch ID')
            child = sequence(branch['steps'], available, bp + '.steps', local)
            schemas[branch['id']] = result(branch, child, bp)
        if node['mode'] == 'all':
            return record_schema(schemas)
        target = next(iter(schemas.values()))
        for name, schema in schemas.items():
            assignable(schema, target, path + '.branches.' + name)
        return record_schema({'branch': {'type': 'string', 'enum': list(schemas)}, 'result': target})
    if kind in ('foreach', 'repeat'):
        if kind == 'foreach':
            items = node['items']
            if isinstance(items, dict) and set(items) == {'$ref'}:
                source = reference_schema(items['$ref'], env, path + '.items')
                if source['type'] != 'array':
                    fail(path + '.items', 'array reference required')
                item_schema = source['items']
            else:
                fail(path + '.items', 'typed array reference required')
            limit = node['max_items']
        else:
            limit = node['count']
            item_schema = None
        if type(limit) is not int or not 1 <= limit <= 100:
            fail(path, 'loop bound must be an integer in 1..100')
        props = {'index': {'type': 'integer', 'minimum': 0, 'maximum': limit - 1}}
        if item_schema is not None:
            props['item'] = item_schema
        loop = record_schema(props)
        child = sequence(node['steps'], available, path + '.steps', loop)
        output = result(node, child, path, loop)
        if 'until' in node:
            condition = node['until']
            object_fields(condition, {'value', 'equals'}, {'negate'}, path + '.until')
            if type(condition.get('negate', False)) is not bool:
                fail(path + '.until.negate', 'boolean required')
            condition_env = {**env, 'steps': child, 'loop': loop}
            source = value_schema(condition['value'], condition_env, path + '.until.value')
            if source['type'] in ('object', 'array'):
                fail(path + '.until', 'scalar condition required')
            check_template(condition['equals'], source, condition_env, path + '.until.equals')
        if kind == 'repeat':
            if node.get('collect', 'all') not in ('all', 'last'):
                fail(path + '.collect', 'expected all or last')
            if node.get('collect') == 'last':
                return output
        return {'type': 'array', 'items': output}
    fail(path + '.type', 'unknown control node')
