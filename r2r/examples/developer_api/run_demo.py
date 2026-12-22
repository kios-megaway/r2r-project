"""Run either mock task using the installed public SDK; no hardware required."""
import argparse
import json
import os
from r2r import CapabilityClient, TaskClient, SessionClient


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--socket', default='/tmp/r2r_multitask.sock')
    parser.add_argument('--task', default='policy_once')
    args = parser.parse_args()
    connection = dict(socket_path=args.socket, token=os.environ.get('R2R_DAEMON_TOKEN'))
    tasks = TaskClient(**connection)
    sessions = SessionClient(**connection)
    capabilities = CapabilityClient(**connection)
    plan = tasks.get(args.task)['task']['plan']
    validation = tasks.validate(plan)
    if not validation['valid']:
        raise SystemExit(json.dumps(validation, ensure_ascii=False, indent=2))
    print(json.dumps({'catalog_coverage': capabilities.primitives()['coverage']}, ensure_ascii=False))
    started = tasks.run(args.task)
    sid = started['session_id']
    print(json.dumps(started, ensure_ascii=False))
    for page in sessions.watch(sid, timeout=30):
        for event in page['events']:
            print(json.dumps(event, ensure_ascii=False))
    report = sessions.get(sid)
    print(json.dumps(report['summary'], ensure_ascii=False, indent=2))
    return 0 if report['summary']['status'] == 'COMPLETED' else 1


if __name__ == '__main__':
    raise SystemExit(main())
