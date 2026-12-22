"""Executable event-source mock for reception and inspection. No hardware access."""
import argparse
import asyncio
import hashlib
import json
from pathlib import Path
import sys
import uuid

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from workflow import MockAdapter, RunStore, WorkflowRuntime, compile_workflow
from workflow.__main__ import load

HERE = Path(__file__).resolve().parent


def definition(inspection=False, short_timeout=False):
    entry = load(HERE / ('inspection-events.yaml' if inspection else 'reception-events.yaml'))
    subflows = [] if inspection else [load(HERE / name) for name in
        ('coffee-service.yaml', 'beverage-service.yaml', 'drink-dialogue.yaml')]
    if short_timeout:
        # A scenario fixture setting, part of the resulting immutable revision.
        subflows[-1]['steps'][0]['steps'][1]['timeout_s'] = .05
    return compile_workflow(entry, load(HERE / 'event-capabilities.yaml'),
                            load(HERE / 'event-bindings.yaml'), subflows)


async def run_scenario(store_path, *, drink='coffee', clarify_first=False, depart=False,
                       timeout=False, inspection=False, request_key='demo_visit'):
    compiled = definition(inspection, short_timeout=timeout and not inspection)
    with RunStore(store_path) as store:
        runtime = WorkflowRuntime(store, {'mock': MockAdapter()})
        try:
            if inspection:
                rid = runtime.start(compiled, {'checkpoints': ['entry', 'gallery']}, request_key=request_key)
                admission = {'accepted': True, 'run_id': rid}
                duplicate = second = None
            else:
                visit = 'visitor_' + hashlib.sha256(request_key.encode()).hexdigest()[:12]
                def arrival(who):
                    event_id = 'arrival_' + uuid.uuid4().hex
                    runtime.publish_event('visitor_arrived', who, {'visitor': who}, event_id=event_id)
                    return event_id
                inputs = {'visitor': visit}
                admission = runtime.admit_event(compiled, inputs, event_id=arrival(visit),
                                                trigger_id='reception', dedup_key=request_key)
                if not admission['accepted']:
                    return {'execution_mode': 'mock', 'admission': admission}
                rid = admission['run_id']
                duplicate = runtime.admit_event(compiled, inputs, event_id=arrival(visit),
                                                trigger_id='reception', dedup_key=request_key)
                second = None if admission['duplicate'] else runtime.admit_event(compiled, {'visitor': 'second_visitor'},
                                             event_id=arrival('second_visitor'), trigger_id='reception',
                                             dedup_key=request_key + '_second')
            pending = asyncio.create_task(runtime.wait(rid))
            cursor, answers = 0, 0
            while not pending.done():
                for event in store.events(rid, after=cursor, limit=1000):
                    cursor = event['seq']
                    if event['kind'] != 'EVENT_WAITING':
                        continue
                    waiting = event['payload']
                    name, correlation = waiting['event'], waiting['correlation']
                    if name == 'door_opened':
                        payload = {'open': True}
                    elif name == 'visitor_at_reception':
                        payload = {'arrived': True}
                    elif name == 'checkpoint_ack':
                        payload = {'value': 'clear'}
                    elif name == 'drink_answer':
                        if timeout:
                            continue
                        if depart:
                            runtime.publish_event('visitor_left', correlation, {},
                                                  event_id='left_' + uuid.uuid4().hex)
                            continue
                        payload = {'choice': 'unclear' if clarify_first and answers == 0 else drink}
                        answers += 1
                    else:
                        raise ValueError('mock event source does not implement ' + name)
                    runtime.publish_event(name, correlation, payload, event_id='mock_' + uuid.uuid4().hex)
                await asyncio.sleep(.001)
            result = await pending
            return {'execution_mode': 'mock', 'run_id': rid, 'state': result['state'],
                    'output': result['output'], 'error': result['error'], 'admission': admission,
                    'duplicate_arrival': duplicate, 'second_visitor': second, 'answers': answers}
        finally:
            await runtime.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--store', required=True)
    parser.add_argument('--request-key', default='demo_visit')
    parser.add_argument('--drink', choices=['coffee', 'beverage', 'none', 'unclear'], default='coffee')
    parser.add_argument('--clarify-first', action='store_true')
    parser.add_argument('--depart', action='store_true')
    parser.add_argument('--timeout', action='store_true')
    parser.add_argument('--inspection', action='store_true')
    args = parser.parse_args()
    result = asyncio.run(run_scenario(args.store, drink=args.drink, clarify_first=args.clarify_first,
                                     depart=args.depart, timeout=args.timeout,
                                     inspection=args.inspection, request_key=args.request_key))
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0 if result.get('state') == 'COMPLETED' else 1


if __name__ == '__main__':
    raise SystemExit(main())
