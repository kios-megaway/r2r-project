#!/usr/bin/env python3
"""Local Flow locks. Content identity is not approval, deployment or model training.

No daemon is contacted by this CLI. Use existing validate_plan/inject_plan with
its emitted plan; the daemon independently verifies the lock and live contracts.
"""
from __future__ import annotations
import argparse
import copy
import hashlib
import json
import math
import os
from pathlib import Path
import re
import stat
import struct
import tempfile

from task_operations import CONTRACT as OPERATIONS_CONTRACT, SERVICE as TASK_SERVICE, expand_operations

LOCK_SCHEMA = 'r2r.flow-lock.v1'
CANONICAL = 'r2r.typed-json.v1'
COMPILER_CONTRACT = 'r2r.flow-plan.v1'
MAX_BYTES = 1024 * 1024
MAX_DEPTH = 48
MAX_NODES = 20000
MAX_INT = (1 << 53) - 1
CONTRACT_KEYS = ('id', 'args', 'inputs', 'outputs', 'resident', 'environment',
                 'operation_protocol', 'node_requirements', 'spec_declared')
RESERVED = {'flow_ref', 'flow_lock', 'flow_verification', 'execution_binding'}
SECRET_KEYS = {'api_key', 'apikey', 'password', 'passwd', 'token', 'access_token',
               'refresh_token', 'authorization', 'secret', 'cluster_secret', '__token'}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def identifier(value):
    require(isinstance(value, str) and re.fullmatch(r'[A-Za-z0-9_-]{1,128}', value), 'invalid Flow identifier')
    return value


def canonical_bytes(value):
    """Length-framed types, UTF-8 sorted keys, exact finite IEEE754 binary64.

    Not JSON serialization: independently versioned, golden-tested with C++.
    Integers and floating point numbers remain distinct; array order is semantic.
    """
    chunks = []
    size = count = 0
    def put(raw):
        nonlocal size
        size += len(raw)
        require(size <= MAX_BYTES, 'Flow canonical payload exceeds 1 MiB')
        chunks.append(raw)
    def visit(item, depth=0):
        nonlocal count
        count += 1
        require(count <= MAX_NODES and depth <= MAX_DEPTH, 'Flow structure exceeds limits')
        if item is None:
            put(b'n;')
        elif type(item) is bool:
            put(b'b1;' if item else b'b0;')
        elif type(item) is int:
            require(abs(item) <= MAX_INT, 'Flow integer outside exact safe range')
            put(('i' + str(item) + ';').encode())
        elif type(item) is float:
            require(math.isfinite(item), 'Flow nonfinite number')
            put(b'f' + struct.pack('>d', item).hex().encode() + b';')
        elif isinstance(item, str):
            raw = item.encode('utf-8', errors='strict')
            put(('s' + str(len(raw)) + ':').encode()); put(raw)
        elif isinstance(item, list):
            put(('a' + str(len(item)) + ':').encode())
            for child in item:
                visit(child, depth + 1)
        elif isinstance(item, dict):
            require(all(isinstance(k, str) for k in item), 'Flow map keys must be strings')
            put(('o' + str(len(item)) + ':').encode())
            for key in sorted(item, key=lambda k: k.encode('utf-8')):
                visit(key, depth + 1); visit(item[key], depth + 1)
        else:
            raise ValueError('Flow contains non-JSON value')
    visit(value)
    return b''.join(chunks)


def digest(value):
    return hashlib.sha256(canonical_bytes(value)).hexdigest()


def no_secrets(value):
    if isinstance(value, dict):
        for key, child in value.items():
            normalized = key.lower().replace('-', '_')
            require(normalized not in SECRET_KEYS, 'credentials are forbidden in Flow assets; use runtime profiles')
            require(not key.startswith('__'), 'runtime internal fields are forbidden in Flow assets')
            no_secrets(child)
    elif isinstance(value, list):
        for child in value:
            no_secrets(child)
    elif isinstance(value, str):
        require(not re.search(r'https?://[^/\s]*@', value, re.I), 'credential URL forbidden in Flow assets')
        require(not re.search(r'[?&](?:api_key|token|access_token|password)=', value, re.I), 'credential URL query forbidden')


def strict_json(raw):
    require(len(raw) <= MAX_BYTES, 'Flow file exceeds 1 MiB')
    def unique(pairs):
        result = {}
        for key, value in pairs:
            require(key not in result, 'duplicate JSON key')
            result[key] = value
        return result
    value = json.loads(raw, object_pairs_hook=unique,
                       parse_constant=lambda _: (_ for _ in ()).throw(ValueError('nonfinite JSON')))
    canonical_bytes(value)
    return value


def strict_yaml(raw):
    import yaml
    require(len(raw) <= MAX_BYTES, 'Flow YAML exceeds 1 MiB')
    # Reject extensions before construction, including recursive aliases.
    for event in yaml.parse(raw):
        require(not isinstance(event, yaml.AliasEvent) and getattr(event, 'anchor', None) is None,
                'Flow YAML anchors and aliases are not supported')
        require(getattr(event, 'tag', None) is None, 'Flow YAML explicit tags are not supported')
    class Loader(yaml.SafeLoader):
        pass
    def mapping(loader, node, deep=False):
        result = {}
        for key_node, value_node in node.value:
            require(key_node.tag == 'tag:yaml.org,2002:str', 'Flow YAML keys must be strings')
            key = loader.construct_object(key_node, deep=deep)
            require(key not in result and key != '<<', 'duplicate/merge YAML key')
            result[key] = loader.construct_object(value_node, deep=deep)
        return result
    Loader.add_constructor('tag:yaml.org,2002:map', mapping)
    value = yaml.load(raw, Loader=Loader)
    canonical_bytes(value)  # Reject dates, nonfinite values and non-JSON types.
    return value


def read_file(path):
    """Bounded regular files; no symlink at any path component."""
    path = Path(path).absolute()
    require('..' not in path.parts, 'parent path traversal forbidden')
    fd = os.open('/', os.O_RDONLY | os.O_DIRECTORY)
    try:
        for part in path.parts[1:-1]:
            nxt = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=fd)
            os.close(fd); fd = nxt
        child = os.open(path.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=fd)
    finally:
        os.close(fd)
    with os.fdopen(child, 'rb') as stream:
        info = os.fstat(stream.fileno())
        require(stat.S_ISREG(info.st_mode) and info.st_size <= MAX_BYTES, 'Flow input must be a bounded regular file')
        raw = stream.read(MAX_BYTES + 1)
        require(len(raw) <= MAX_BYTES, 'Flow input grew beyond limit')
        return raw


def contract(spec):
    require(isinstance(spec, dict) and spec.get('spec_declared') is True, 'Flow capability must have a declared spec')
    require(isinstance(spec.get('id'), str) and bool(spec['id']), 'Flow capability ID required')
    value = {k: copy.deepcopy(spec[k]) for k in CONTRACT_KEYS if k in spec}
    for key in ('args', 'inputs', 'outputs'):
        value.setdefault(key, [])
        require(isinstance(value[key], list), 'invalid Flow capability ports/args')
    for arg in value['args']:
        if isinstance(arg, dict) and isinstance(arg.get('name'), str) and 'default' in arg:
            no_secrets({arg['name']: arg['default']})
    value.setdefault('resident', False)
    for key in ('environment', 'operation_protocol'):
        if not value.get(key):
            value.pop(key, None)
    if not value.get('node_requirements'):
        value.pop('node_requirements', None)
    canonical_bytes(value)
    return value


def clean_plan(plan):
    require(isinstance(plan, dict), 'Flow task must be an object')
    result = copy.deepcopy(plan)
    metadata = result.get('metadata')
    if metadata is not None:
        require(isinstance(metadata, dict), 'Flow metadata must be an object')
        for key in ('flow_ref', 'flow_lock', 'context_id'):
            metadata.pop(key, None)
        if not metadata:
            result.pop('metadata', None)
    return result


def actions_in(plan):
    require(isinstance(plan, dict), 'Flow task must be an object')
    if 'operations' in plan:
        expand_operations(plan)  # Validate author shape before deriving the closure.
    require(isinstance(plan, dict) and isinstance(plan.get('steps'), list) and 1 <= len(plan['steps']) <= 128,
            'Flow v1 requires 1..128 explicit steps')
    require(not plan.get('roles') and plan.get('reinject', False) is False, 'Flow v1 does not lock roles/reinject')
    names, actions = set(), set()
    for step in plan['steps']:
        require(isinstance(step, dict), 'Flow step must be an object')
        sid = identifier(step.get('step_id'))
        require(sid not in names, 'duplicate Flow step ID'); names.add(sid)
        require(all(key not in step for key in ('foreach', 'loop', 'race', 'task', 'role')), 'unsupported Flow v1 control structure')
        action = step.get('action')
        require(isinstance(action, str) and bool(action), 'Flow v1 needs explicit primitive action, not external task reference')
        actions.add(action)
        if 'milestone' in step:
            require(isinstance(step['milestone'], dict), 'invalid milestone configuration')
            if step['milestone'].get('enabled', True):
                actions.add('R2R.VLM.Milestone')
    if 'operations' in plan:
        actions.add(TASK_SERVICE)
    return actions


def frozen_plan(plan, capabilities):
    result = clean_plan(plan)
    actions = actions_in(result)
    require(actions == set(capabilities), 'Flow capabilities must match the exact action closure')
    no_secrets(result); no_secrets(capabilities)
    members = set()
    if 'operations' in result:
        config = result['operations']
        config['steps'] = [dict(step_id=s) if isinstance(s, str) else s for s in config['steps']]
        for item in config['steps']:
            members.update(item.values())
        for key in ('ready_timeout_ms', 'operation_timeout_ms'):
            config.setdefault(key, 30000)
    for step in result['steps']:
        spec = capabilities[step['action']]
        params = step.setdefault('params', {})
        require(isinstance(params, dict), 'Flow params must be an object')
        for arg in spec['args']:
            require(isinstance(arg, dict) and isinstance(arg.get('name'), str), 'invalid capability argument')
            if step['step_id'] in members and arg['name'] == 'channel':
                continue  # Compiler-owned, not an author parameter.
            if arg['name'] not in params and 'default' in arg:
                params[arg['name']] = copy.deepcopy(arg['default'])
        if not params:
            step.pop('params', None)
    no_secrets(result)  # Defaults are inputs too; inspect after materializing them.
    canonical_bytes(result)
    return result


def make_lock(plan, flow_id, catalog):
    identifier(flow_id)
    require(isinstance(catalog, list), 'catalog must be captured list_primitives.primitives')
    specs = {}
    for spec in catalog:
        require(isinstance(spec, dict) and isinstance(spec.get('id'), str), 'invalid catalog entry')
        require(spec['id'] not in specs, 'duplicate catalog capability')
        specs[spec['id']] = spec
    actions = actions_in(plan)
    require(actions <= set(specs), 'Flow capability missing from captured catalog')
    capabilities = {a: contract(specs[a]) for a in sorted(actions)}
    payload = dict(schema_version=LOCK_SCHEMA, canonicalization=CANONICAL,
                   compiler_contract=COMPILER_CONTRACT, flow_id=flow_id,
                   plan=frozen_plan(plan, capabilities), capabilities=capabilities)
    if 'operations' in payload['plan']:
        payload['compiler_contract'] = OPERATIONS_CONTRACT
        payload['expanded_digest'] = digest(expand_operations(payload['plan']))
    return dict(payload, revision=digest(payload))


def verify_lock(lock):
    require(isinstance(lock, dict), 'Flow lock must be an object')
    operations = lock.get('compiler_contract') == OPERATIONS_CONTRACT
    fields = {'schema_version', 'canonicalization', 'compiler_contract', 'flow_id', 'revision', 'plan', 'capabilities'}
    if operations:
        fields.add('expanded_digest')
    require(set(lock) == fields, 'invalid Flow lock fields')
    require(lock['schema_version'] == LOCK_SCHEMA and lock['canonicalization'] == CANONICAL
            and lock['compiler_contract'] in (COMPILER_CONTRACT, OPERATIONS_CONTRACT), 'unsupported Flow lock version')
    require(isinstance(lock['plan'], dict) and ('operations' in lock['plan']) == operations, 'Flow compiler contract does not match task')
    identifier(lock['flow_id'])
    require(isinstance(lock['revision'], str) and re.fullmatch('[0-9a-f]{64}', lock['revision']), 'invalid Flow revision')
    require(isinstance(lock['capabilities'], dict), 'invalid Flow capability map')
    for action, spec in lock['capabilities'].items():
        require(contract(spec) == spec and spec['id'] == action, 'invalid locked capability')
    payload = {k: v for k, v in lock.items() if k != 'revision'}
    require(digest(payload) == lock['revision'], 'Flow lock digest mismatch')
    require(digest(frozen_plan(lock['plan'], lock['capabilities'])) == digest(lock['plan']), 'Flow defaults not frozen')
    if operations:
        require(lock['expanded_digest'] == digest(expand_operations(lock['plan'])), 'Flow operations expansion mismatch')
    return dict(id=lock['flow_id'], revision=lock['revision'], canonicalization=CANONICAL)


def prepare_plan(lock, context_id=None):
    ref = verify_lock(lock)
    plan = copy.deepcopy(lock['plan'])
    metadata = plan.setdefault('metadata', {})
    metadata.update(flow_ref=ref, flow_lock=copy.deepcopy(lock))
    if context_id is not None:
        metadata['context_id'] = identifier(context_id)
    canonical_bytes(plan)
    return plan


def load_flow(path, catalog):
    raw = read_file(path)
    descriptor = strict_yaml(raw)
    require(isinstance(descriptor, dict) and set(descriptor) == {'schema_version', 'id', 'task'}
            and descriptor['schema_version'] == 'r2r.flow.v1', 'invalid flow.yaml descriptor')
    task = descriptor['task']
    require(isinstance(task, dict) and set(task) == {'file', 'id'}, 'invalid Flow task reference')
    identifier(task['id'])
    require(isinstance(task['file'], str) and bool(task['file']), 'Flow task file required')
    relative = Path(task['file'])
    require(not relative.is_absolute() and '..' not in relative.parts, 'Flow task file must be package-relative')
    task_raw = read_file(Path(path).absolute().parent / relative)
    document = strict_yaml(task_raw)
    require(isinstance(document, dict) and isinstance(document.get('tasks'), list), 'Flow source must contain tasks array')
    ids = [t.get('id') if isinstance(t, dict) else None for t in document['tasks']]
    require(all(isinstance(i, str) for i in ids) and len(ids) == len(set(ids)), 'invalid or duplicate task IDs')
    require(task['id'] in ids, 'Flow task entry not found')
    plan = document['tasks'][ids.index(task['id'])]
    metadata = plan.get('metadata', {})
    require(not any(k in metadata for k in RESERVED), 'author task cannot supply generated Flow metadata')
    lock = make_lock(plan, descriptor['id'], catalog)
    # Source provenance is outside semantic revision: editing a comment doesn't
    # change the executable asset. This object itself is not an approval artifact.
    source = dict(flow_yaml_sha256=hashlib.sha256(raw).hexdigest(), task_file=task['file'],
                  task_yaml_sha256=hashlib.sha256(task_raw).hexdigest(),
                  capabilities_sha256=digest(lock['capabilities']), revision=lock['revision'])
    return lock, source


def write_new(path, value):
    """Publish a fully written file atomically; refuse any existing destination."""
    path = Path(path)
    raw = (json.dumps(value, ensure_ascii=False, indent=2, allow_nan=False) + '\n').encode()
    require(len(raw) <= MAX_BYTES, 'Flow output exceeds 1 MiB')
    fd, temp = tempfile.mkstemp(prefix='.r2r-flow-', dir=path.parent)
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(raw); stream.flush(); os.fchmod(stream.fileno(), 0o444); os.fsync(stream.fileno())
        os.link(temp, path)  # Atomic no-clobber, including symlink destinations.
        parent = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(parent)
        finally:
            os.close(parent)
    finally:
        os.unlink(temp)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    lock_cmd = commands.add_parser('lock', help='lock one task and captured capability contracts')
    lock_cmd.add_argument('--flow', type=Path, required=True)
    lock_cmd.add_argument('--catalog', type=Path, required=True, help='saved list_primitives response data JSON')
    lock_cmd.add_argument('--output', type=Path, required=True)
    lock_cmd.add_argument('--provenance', type=Path, help='optional separate source-hash file')
    verify = commands.add_parser('verify', help='verify content integrity locally, not robot capability')
    verify.add_argument('lock', type=Path)
    emit = commands.add_parser('plan', help='emit JSON plan for existing daemon validate/inject APIs')
    emit.add_argument('lock', type=Path)
    emit.add_argument('--context-id')
    emit.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if args.command == 'lock':
        captured = strict_json(read_file(args.catalog))
        require(isinstance(captured, dict) and isinstance(captured.get('primitives'), list), 'expected list_primitives data')
        lock, provenance = load_flow(args.flow, captured['primitives'])
        write_new(args.output, lock)
        if args.provenance:
            write_new(args.provenance, provenance)
        print(json.dumps(verify_lock(lock), ensure_ascii=False))
    else:
        lock = strict_json(read_file(args.lock))
        if args.command == 'verify':
            print(json.dumps(verify_lock(lock), ensure_ascii=False))
        else:
            write_new(args.output, prepare_plan(lock, args.context_id))


if __name__ == '__main__':
    main()
