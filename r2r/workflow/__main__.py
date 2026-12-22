"""python -m workflow: explicit offline validation/mock execution and journal query."""
import argparse
import asyncio
import json
from pathlib import Path
import sys

from . import MockAdapter, RunStore, WorkflowRuntime, compile_workflow


def load(path):
    path = Path(path)
    text = path.read_text(encoding='utf-8')
    if len(text.encode()) > 1048576:
        raise ValueError(str(path) + ': document exceeds 1 MiB')
    if path.suffix.lower() == '.json':
        def unique(pairs):
            result = {}
            for key, value in pairs:
                if key in result:
                    raise ValueError('duplicate mapping key: ' + key)
                result[key] = value
            return result
        return json.loads(text, object_pairs_hook=unique)
    import yaml  # Optional for YAML; JSON and the engine need only the stdlib.
    class UniqueLoader(yaml.SafeLoader):
        pass
    def mapping(loader, node):
        result = {}
        for key_node, value_node in node.value:
            key = loader.construct_object(key_node, deep=True)
            if not isinstance(key, str) or key in result:
                raise ValueError('mapping keys must be unique strings')
            result[key] = loader.construct_object(value_node, deep=True)
        return result
    UniqueLoader.add_constructor(yaml.resolver.BaseResolver.DEFAULT_MAPPING_TAG, mapping)
    return yaml.load(text, Loader=UniqueLoader)


def definition(args):
    return compile_workflow(load(args.workflow), load(args.capabilities), load(args.bindings),
                            [load(path) for path in args.subflow])


def main(argv=None):
    parser = argparse.ArgumentParser(description='R2R 0.7 workflow foundation (mock execution only)')
    commands = parser.add_subparsers(dest='command', required=True)
    for name in ('validate', 'run'):
        cmd = commands.add_parser(name)
        cmd.add_argument('workflow')
        cmd.add_argument('--capabilities', required=True)
        cmd.add_argument('--bindings', required=True)
        cmd.add_argument('--subflow', action='append', default=[])
        if name == 'run':
            cmd.add_argument('--mock', action='store_true', required=True,
                             help='allow only the built-in mock adapter; no hardware calls')
            cmd.add_argument('--input', required=True, help='JSON or YAML input file')
            cmd.add_argument('--request-key', required=True)
            cmd.add_argument('--store', required=True, help='persistent SQLite journal')
    for name in ('get', 'list', 'events', 'calls', 'devices'):
        cmd = commands.add_parser(name)
        cmd.add_argument('--store', required=True)
        if name not in ('list', 'devices'):
            cmd.add_argument('run_id')
        if name == 'events':
            cmd.add_argument('--after', type=int, default=0)
        cmd.add_argument('--limit', type=int, default=50)
    args = parser.parse_args(argv)
    try:
        if args.command == 'validate':
            compiled = definition(args)
            result = {'valid': True, 'revision': compiled.revision,
                      'adapter_validation': 'deferred_to_runtime',
                      'entry': compiled.document['entry']}
        elif args.command == 'run':
            compiled = definition(args)
            async def execute():
                with RunStore(args.store) as store:
                    runtime = WorkflowRuntime(store, {'mock': MockAdapter()})
                    try:
                        rid = runtime.start(compiled, load(args.input), request_key=args.request_key)
                        return await runtime.wait(rid)
                    finally:
                        await runtime.close()
            result = asyncio.run(execute())
            result['execution_mode'] = 'mock'
        else:
            with RunStore(args.store, read_only=True) as store:
                if args.command == 'devices':
                    exists = store.db.execute(
                        "SELECT 1 FROM sqlite_master WHERE type='table' AND name='workflow_devices'").fetchone()
                    result = [dict(r) for r in store.db.execute('SELECT * FROM workflow_devices ORDER BY device')] if exists else []
                elif args.command == 'calls':
                    result = store.calls(args.run_id)
                elif args.command == 'get':
                    result = store.get(args.run_id)
                elif args.command == 'list':
                    result = store.list(args.limit)
                else:
                    events = store.events(args.run_id, after=args.after, limit=args.limit)
                    result = {'events': events, 'next_cursor': events[-1]['seq'] if events else args.after}
        print(json.dumps(result, ensure_ascii=False, allow_nan=False, indent=2))
        return 0 if args.command != 'run' or result['state'] == 'COMPLETED' else 1
    except Exception as exc:
        print(json.dumps({'error': str(exc)}, ensure_ascii=False), file=sys.stderr)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
