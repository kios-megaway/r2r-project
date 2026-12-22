"""Start once and observe through the public WebSocket management SDK."""
import argparse
import json
from r2r import TaskClient, SessionClient, DaemonClient


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', default='ws://127.0.0.1:19340')
    parser.add_argument('--token', default=None)
    parser.add_argument('--session', help='observe an existing session instead of starting another')
    args = parser.parse_args()
    options = dict(url=args.url, token=args.token, timeout=60)
    sessions = SessionClient(**options)
    session = args.session
    if session is None:
        session = TaskClient(**options).run('segmentation_demo')['session_id']
        print('session_id:', session, flush=True)
    report = sessions.wait(session, timeout=1800)
    print(json.dumps(report, ensure_ascii=False, indent=2))
    print(json.dumps(DaemonClient(**options).scheduler_status(), ensure_ascii=False, indent=2))
    if report['summary']['status'] != 'COMPLETED':
        raise SystemExit(1)

if __name__ == '__main__':
    main()
