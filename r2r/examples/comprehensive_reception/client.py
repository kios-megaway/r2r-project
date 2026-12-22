"""External reception client: typed IO and status, without runtime session IDs."""
import argparse
import json
import os
from pathlib import Path
import time
import uuid
from r2r import InteractionClient
from r2r.msg.codec import from_jsonable


def reply_data(message):
    data = message['data']
    return json.loads(data['json']) if 'json' in data else data


def submit(client, port, data, *, message_id=None):
    return client.write(port, data, message_id=message_id or uuid.uuid4().hex)


def watch(client, *, after=0, interval=.1):
    while True:
        page = client.poll(after=after)
        if page.get('truncated'):
            print('事件游标出现缺口，请重新查询状态和业务记录。', flush=True)
        for event in page['events']:
            if event['type'] == 'port.data':
                if event['port'] == 'camera_frames':
                    continue
                print(json.dumps({'port': event['port'], 'data': reply_data(event['message'])}, ensure_ascii=False), flush=True)
            elif event['type'] in ('state', 'gap', 'error'):
                print(json.dumps(event, ensure_ascii=False), flush=True)
        after = page['next_cursor']
        time.sleep(interval)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', default=os.environ.get('R2R_AGENT_URL', 'http://127.0.0.1:8766/v1/agents/frontdesk'))
    parser.add_argument('--message-id', help='重试同一输入时复用该 ID')
    sub = parser.add_subparsers(dest='command', required=True)
    sub.add_parser('status'); sub.add_parser('ports'); sub.add_parser('cancel')
    p = sub.add_parser('watch'); p.add_argument('--after', type=int, default=0)
    p = sub.add_parser('text'); p.add_argument('text')
    p = sub.add_parser('order'); p.add_argument('beverage', choices=('water', 'coffee'))
    p = sub.add_parser('guide'); p.add_argument('destination', choices=('reception', 'meeting_room'))
    p = sub.add_parser('visitor'); p.add_argument('present', choices=('on', 'off'))
    p = sub.add_parser('frame'); p.add_argument('path', type=Path)
    args = parser.parse_args()
    client = InteractionClient(args.url, token=os.environ['R2R_APP_TOKEN'])
    if args.command == 'watch':
        try:
            watch(client, after=args.after)
        except KeyboardInterrupt:
            pass
        return
    if args.command == 'frame':
        page = client.read('camera_frames')
        if not page['messages']:
            raise SystemExit('当前还没有相机帧，请稍后重试。')
        frame = from_jsonable('sensor_msgs/msg/CompressedImage', page['messages'][-1]['data'])
        with args.path.open('xb') as stream:
            stream.write(bytes(frame.data))
        result = {'path': str(args.path), 'format': frame.format, 'header': page['messages'][-1]['data']['header']}
    elif args.command in ('status', 'ports', 'cancel'):
        result = getattr(client, args.command)()
    else:
        port, data = {
            'text': ('dialogue', {'text': getattr(args, 'text', '')}),
            'order': ('drink_orders', {'data': getattr(args, 'beverage', '')}),
            'guide': ('guide_requests', {'data': getattr(args, 'destination', '')}),
            'visitor': ('camera_control', {'data': getattr(args, 'present', '') == 'on'}),
        }[args.command]
        result = submit(client, port, data, message_id=args.message_id)
    print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
