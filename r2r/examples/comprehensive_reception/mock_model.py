"""Deterministic model protocol server for the reception demo."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import threading
import time


def decide(event, context):
    if event.get('type') == 'arbitration.monitor':
        return {'decision': {'kind': 'intent', 'intent': 'welcome', 'slots': {}}}
    if event['source'] == '__lifecycle':
        return {'decision': {'kind': 'wait', 'reason': 'no_change'}}
    text = event['data'].get('text', '')
    evidence = [event['event_id']]
    if '画面' in text:
        observations = context.get('evidence', [])
        if not observations:
            return {'decision': {'kind': 'observe', 'observation': 'scene'}}
        return {'decision': {'kind': 'wait', 'reason': 'no_change'}, 'interaction': {
            'kind': 'answer', 'text': '已收到接待区的模拟相机画面。',
            'evidence_ids': [observations[-1]['evidence_id']]}}
    if any(word in text for word in ('咖啡', 'coffee', '矿泉水', 'water')) or text.strip() in ('水', '一杯水', '两杯水'):
        beverage = 'coffee' if '咖啡' in text or 'coffee' in text else 'water'
        quantity = 3 if '三' in text else 2 if '两' in text or '二' in text else 1
        return {'decision': {'kind': 'intent', 'intent': 'order_drink',
                             'slots': {'beverage': beverage, 'quantity': quantity}}}
    if '喝' in text or '饮品' in text:
        return {'decision': {'kind': 'wait', 'reason': 'clarification'},
                'draft': {'intent': 'order_drink', 'partial_slots': {}, 'evidence_ids': evidence},
                'interaction': {'kind': 'question', 'text': '您想喝水还是咖啡？',
                                'slot_targets': ['beverage'], 'evidence_ids': evidence}}
    if '会议室' in text or '接待区' in text:
        return {'decision': {'kind': 'intent', 'intent': 'guide_visitor',
                             'slots': {'destination': 'meeting_room' if '会议室' in text else 'reception'}}}
    if '欢迎' in text or '你好' in text:
        return {'decision': {'kind': 'intent', 'intent': 'welcome', 'slots': {}}}
    return {'decision': {'kind': 'wait', 'reason': 'no_change'}, 'interaction': {
        'kind': 'answer', 'text': '我可以为您登记饮品、引导前往会议室，或按需查看画面。',
        'evidence_ids': evidence}}


class MockModelServer(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address=('127.0.0.1', 8767)):
        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_POST(self):
                self.connection.settimeout(5)
                length = int(self.headers.get('Content-Length', 0))
                if not 0 < length <= 2 * 1024 * 1024:
                    self.send_error(413)
                    return
                try:
                    request = json.loads(self.rfile.read(length))
                    content = request['messages'][1]['content']
                    supplied = json.loads(content[0]['text'] if isinstance(content, list) else content)
                    result = decide(supplied['event'], supplied['context'])
                except (ValueError, KeyError, TypeError, IndexError):
                    self.send_error(400)
                    return
                content = json.dumps(result, ensure_ascii=False)
                if not request.get('stream'):
                    raw = json.dumps({'choices': [{'finish_reason': 'stop', 'message': {'content': content}}]}).encode()
                    self.send_response(200)
                    self.send_header('Content-Type', 'application/json')
                    self.send_header('Content-Length', str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                    return
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Connection', 'close')
                self.end_headers()
                self.close_connection = True
                try:
                    for start in range(0, len(content), 24):
                        chunk = {'choices': [{'index': 0, 'delta': {'content': content[start:start + 24]}, 'finish_reason': None}]}
                        self.wfile.write(('data: ' + json.dumps(chunk, ensure_ascii=False) + '\n\n').encode())
                        self.wfile.flush()
                        time.sleep(.01)
                    self.wfile.write(b'data: {"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n')
                    self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    pass
        super().__init__(address, Handler)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, default=8767)
    args = parser.parse_args()
    with MockModelServer(('127.0.0.1', args.port)) as server:
        print(f'Mock model: http://127.0.0.1:{server.server_port}/v1/chat/completions', flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == '__main__':
    main()
