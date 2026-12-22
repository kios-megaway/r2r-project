"""On-demand capability discovery and read-only execution evidence."""
import argparse
import copy
import json
from pathlib import Path

from .arbitration import contract_digest
from .management import CapabilityClient, SessionClient


def primitive_capability(spec):
    declaration = {key: copy.deepcopy(value) for key, value in spec.items()
                   if key not in {'script_path', 'resolved', 'resolve_error', 'is_final', 'reference'}}
    if not declaration.get('spec_declared', False):
        raise ValueError('capability requires a declared primitive spec')
    version = declaration.get('version', '')
    result = dict(schema_version='r2r.capability.v1', kind='primitive',
                  primitive_reference=declaration['id'] + ('@' + version if version else ''),
                  resolved=bool(version), contract_sha256=contract_digest(declaration))
    for key in ('id', 'version', 'author', 'lang', 'summary', 'args', 'inputs', 'outputs', 'waits', 'emits', 'request_schema', 'result_channels',
                'config_schema', 'execution', 'dependencies', 'assets', 'resumption', 'scheduling', 'compatible', 'environment',
                'supports_service', 'supports_arbitration', 'arbitration_protocol',
                'cost', 'resident', 'node_requirements', 'operation_protocol', 'arbitration', 'extensions',
                'entry', 'stream_inputs', 'stream_outputs'):
        if key in declaration:
            result[key] = declaration[key]
    return result


def evaluate_trace(trace, *, required_actions=(), forbidden_actions=(), expected_status='COMPLETED'):
    """Deterministic evidence checks. Never executes primitives or contacts models."""
    if trace.get('schema_version') != 'r2r.harness.trace.v1':
        raise ValueError('unsupported trace schema')
    events = trace.get('events', trace.get('page', {}).get('events', []))
    completed = {event.get('action') for event in events if event.get('status') == 'COMPLETED'}
    attempted = {event.get('action') for event in events if event.get('status') in {'RUNNING', 'COMPLETED', 'FAILED', 'TIMEOUT', 'KILLED', 'RESULT_UNCONFIRMED'}}
    missing = sorted(set(required_actions) - completed)
    forbidden = sorted(set(forbidden_actions) & attempted)
    complete = trace.get('complete') is True
    checks = dict(integrity=('trace_sha256' not in trace or trace['trace_sha256'] == contract_digest(
                      {k: v for k, v in trace.items() if k != 'trace_sha256'})), complete=complete, status=trace.get('summary', {}).get('status') == expected_status,
                  required_actions=not missing, forbidden_actions=not forbidden)
    return dict(schema_version='r2r.harness.evaluation.v1', passed=all(checks.values()), checks=checks,
                missing_actions=missing, forbidden_actions=forbidden, trace_id=trace.get('trace_id'))


def export_catalog(client, **options):
    """Read every page and retain the node's declared installation state."""
    items, after = [], ''
    while True:
        page = client.catalog(after=after, **options)
        if 'items' not in page:
            # A session-scoped query returns the existing arbitration contract.
            return page
        items.extend(page['items'])
        next_after = page.get('next_after')
        if not next_after:
            break
        if next_after <= after:
            raise RuntimeError('capability cursor did not advance')
        after = next_after
    refs = [item['primitive_reference'] for item in items]
    if len(refs) != len(set(refs)):
        raise RuntimeError('capability directory changed during pagination; query again')
    page.pop('page_sha256', None)
    page.update(items=items, complete=True, next_after=None,
                snapshot_sha256=contract_digest(items), consistency='paged_live_catalog')
    return page


def export_trace(client, session_id, *, include_data=False):
    """Export one journal watermark. Running snapshots stay explicitly partial."""
    events, after, through, summary = [], 0, None, None
    gap = False
    while True:
        value = client.trace(session_id, after=after, through=through, include_data=include_data)
        page = value['page']
        if through is None:
            through = page['through']
            summary = value['summary']
        gap |= page.get('gap', False)
        for event in page['events']:
            cursor = event['journal_cursor']
            if cursor != after + 1:
                gap = True
            if cursor <= after or cursor > through:
                raise RuntimeError('trace cursor is outside the requested snapshot')
            events.append(event)
            after = cursor
        if not page.get('has_more', False):
            break
        if page['next_cursor'] != after or not page['events']:
            raise RuntimeError('trace cursor did not advance')
    value.pop('page')
    value.update(events=events, summary=summary, through=through, gap=gap,
                 complete=not gap and after == through and summary['status'] in client.TERMINAL
                          and summary.get('stop_confirmation') not in {'PENDING', 'UNKNOWN'},
                 payload_complete=include_data and not any(e.get('payload_omitted') for e in events))
    value['trace_sha256'] = contract_digest(value)
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--socket', default='/tmp/r2r_daemon.sock')
    parser.add_argument('--token')
    sub = parser.add_subparsers(dest='command', required=True)
    catalog = sub.add_parser('capabilities')
    catalog.add_argument('--node')
    catalog.add_argument('--session')
    catalog.add_argument('--scope', default='/task')
    trace = sub.add_parser('trace')
    trace.add_argument('session_id')
    trace.add_argument('--include-data', action='store_true')
    trace.add_argument('--out')
    evaluate = sub.add_parser('evaluate')
    evaluate.add_argument('path')
    evaluate.add_argument('--require-action', action='append', default=[])
    evaluate.add_argument('--forbid-action', action='append', default=[])
    args = parser.parse_args()
    if args.command == 'evaluate':
        value = evaluate_trace(json.loads(Path(args.path).read_text()), required_actions=args.require_action,
                               forbidden_actions=args.forbid_action)
        print(json.dumps(value, ensure_ascii=False, indent=2))
        return 0 if value['passed'] else 1
    options = dict(socket_path=args.socket, token=args.token, timeout=30)
    if args.command == 'capabilities':
        value = export_catalog(CapabilityClient(**options), node_uid=args.node, session_id=args.session, scope_path=args.scope)
    else:
        value = export_trace(SessionClient(**options), args.session_id, include_data=args.include_data)
    text = json.dumps(value, ensure_ascii=False, indent=2, allow_nan=False) + '\n'
    if args.command == 'trace' and args.out:
        with open(args.out, 'x', encoding='utf-8') as stream:
            stream.write(text)
    else:
        print(text, end='')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
