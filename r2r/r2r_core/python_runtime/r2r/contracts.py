"""Offline contracts for coding tools. This module never imports primitive code."""
import argparse
import copy
import hashlib
import json
from pathlib import Path

from .spec_validation import require_valid_spec


def export_contracts(primitives, *, message_types=None):
    """Build a portable, complete catalog with deterministic content identity."""
    values = []
    seen = set()
    for item in primitives:
        if not isinstance(item, dict):
            require_valid_spec(item)
        if item.get('spec_declared') is False or item.get('resolved') is False or item.get('resolve_error'):
            raise ValueError('complete declaration unavailable: ' + str(item.get('id', '?')))
        item = {key: value for key, value in item.items() if key not in ('script_path', 'resolved', 'resolve_error', 'is_final', 'reference')}
        require_valid_spec(item)
        if (item['id'], item['version']) in seen:
            raise ValueError('duplicate primitive id: ' + item['id'])
        seen.add((item['id'], item['version']))
        values.append(copy.deepcopy(item))
    values.sort(key=lambda item: (item['id'], item['version']))
    result = dict(schema_version='r2r.developer-context.v1', primitives=values,
                  trust_model='trusted-native-code',
                  validation={'required_fields': ['summary', 'args', 'inputs', 'outputs', 'waits', 'emits'],
                              'local_python': 'r2r.testing.invoke / PrimitiveTest',
                              'plan': 'validate_plan',
                              'extensions': 'descriptive metadata; never permissions or enforcement'})
    if message_types is not None:
        result['message_types'] = copy.deepcopy(sorted(message_types, key=lambda item: item['type']))
    wire = json.dumps(result, sort_keys=True, separators=(',', ':'), ensure_ascii=True, allow_nan=False).encode()
    result['sha256'] = hashlib.sha256(wire).hexdigest()
    return result


_CONTROLS = {'R2R.Control.ServiceCall', 'R2R.Control.SignalGate', 'R2R.Control.SignalWatch',
             'R2R.Control.CompositeCall', 'R2R.Control.Barrier', 'R2R.Control.ScopeExit'}


def _contract_nodes(node):
    if not isinstance(node, dict):
        raise ValueError('plan graph nodes must be objects')
    if 'action' in node:
        yield node, node['action']
    elif 'primitive' in node:
        yield node, node['primitive']
    milestone = node.get('milestone')
    if isinstance(milestone, dict) and milestone.get('enabled', True):
        evaluator = milestone.setdefault('evaluator', {})
        yield evaluator, evaluator.get('primitive', 'R2R.VLM.Milestone')
    for step in node.get('steps', []):
        yield from _contract_nodes(step)
    for service in node.get('services', {}).values():
        yield from _contract_nodes(service)
    for field in ('foreach', 'arbitration'):
        if field in node:
            yield from _contract_nodes(node[field])


def referenced_primitives(plan):
    """Read graph references without inspecting business payloads or changing the plan."""
    return sorted({_locked_reference(node, action) for node, action in _contract_nodes(copy.deepcopy(plan)) if action not in _CONTROLS})


def _locked_reference(node, action):
    if '@' not in action and isinstance(node.get('requires'), dict) and isinstance(node['requires'].get('version'), str):
        return action + '@' + node['requires']['version']
    return action


def lock_plan(plan, primitives, *, default_versions=None):
    """Pin every referenced action to its full declaration, without executing it."""
    catalog = {}
    by_id = {}
    for item in export_contracts(primitives)['primitives']:
        catalog[item['id'] + '@' + item['version']] = item
        by_id.setdefault(item['id'], []).append(item)
    for identity, releases in by_id.items():
        if len(releases) == 1:
            catalog[identity] = releases[0]
        elif default_versions and identity in default_versions:
            catalog[identity] = catalog[identity + '@' + default_versions[identity]]
    result = copy.deepcopy(plan)
    for node, action in _contract_nodes(result):
        if action in _CONTROLS:
            continue
        reference = _locked_reference(node, action)
        if reference not in catalog:
            raise ValueError('cannot lock unknown or ambiguous primitive; select an exact version: ' + reference)
        spec = catalog[reference]
        node['requires'] = dict(version=spec['version'], contract=copy.deepcopy(spec))
    return result


def compare_contracts(before, after):
    """Return conservative change findings; a changed contract needs review."""
    require_valid_spec(before)
    require_valid_spec(after)
    issues = []
    if before['id'] != after['id']:
        issues.append(dict(code='identity-changed', field='id'))
    for field in ('lang', 'args', 'inputs', 'outputs', 'waits', 'emits', 'request_schema',
                  'config_schema', 'result_channels', 'execution', 'resumption', 'scheduling', 'operation_protocol',
                  'supports_service', 'supports_arbitration', 'arbitration_protocol', 'arbitration'):
        if before.get(field) != after.get(field):
            issues.append(dict(code='contract-changed', field=field))
    if issues and before['version'] == after['version']:
        issues.append(dict(code='version-not-incremented', field='version'))
    return dict(compatible=not issues, issues=issues)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    export = sub.add_parser('export')
    export.add_argument('catalog', nargs='?', help='JSON list or list_primitives response with full declarations')
    export.add_argument('--socket', help='Daemon socket when exporting the live catalog')
    plans = export.add_mutually_exclusive_group()
    plans.add_argument('--plan', help='JSON plan to lock to this catalog')
    plans.add_argument('--task', help='Lock an existing Daemon task without converting its source files')
    export.add_argument('--output', required=True)
    diff = sub.add_parser('diff')
    diff.add_argument('before')
    diff.add_argument('after')
    options = parser.parse_args()
    if options.command == 'diff':
        result = compare_contracts(json.loads(Path(options.before).read_text()), json.loads(Path(options.after).read_text()))
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return 0 if result['compatible'] else 1
    if options.task and options.catalog:
        parser.error('--task reads the live Daemon; use --plan with a saved catalog')
    if options.task:
        from .management import CapabilityClient
        result = CapabilityClient(**({'socket_path': options.socket} if options.socket else {})).lock(options.task)
        Path(options.output).write_text(json.dumps(result, ensure_ascii=False, indent=2, allow_nan=False) + '\n')
        return 0
    if options.catalog:
        value = json.loads(Path(options.catalog).read_text())
    else:
        from .management import CapabilityClient
        value = CapabilityClient(**({'socket_path': options.socket} if options.socket else {})).export()
    specs = value['primitives'] if isinstance(value, dict) else value
    result = lock_plan(json.loads(Path(options.plan).read_text()), specs) if options.plan else export_contracts(
        specs, message_types=value.get('message_types') if isinstance(value, dict) else None)
    Path(options.output).write_text(json.dumps(result, ensure_ascii=False, indent=2, allow_nan=False) + '\n')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
