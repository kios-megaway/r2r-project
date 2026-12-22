#!/usr/bin/env python3
"""Local Studio runtime bridge. Not a public production HTTP server.

Serves a built Studio and an authenticated, same-origin command allowlist.
Daemon credentials and the evidence root are process configuration only.
"""
from __future__ import annotations

import argparse
import asyncio
import base64
import hashlib
import hmac
import re
import json
import mimetypes
import os
from pathlib import Path
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit, unquote

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'llm_agent'))
from daemon_client import DaemonClient, DaemonError
from episodes import from_session_report, attach_evidence, _artifact
from flow_assets import strict_json, digest, require, read_file
from r2r.observations import identifier, decode


class Bridge:
    def __init__(self, daemon_url, daemon_token, bridge_token, *, evidence_root=None,
                 static_root=None, origin='http://127.0.0.1:4180', candidate_db=None, test_environments=None):
        if not daemon_token or len(bridge_token) < 24:
            raise ValueError('daemon token and a bridge token of at least 24 characters are required')
        url = urlsplit(origin)
        if url.scheme not in ('http', 'https') or not url.netloc or url.path not in ('', '/') or url.query or url.fragment or url.username:
            raise ValueError('origin must be one exact HTTP(S) origin')
        self.origin = f'{url.scheme}://{url.netloc}'
        self.host = url.netloc
        self.daemon_url, self.daemon_token, self.bridge_token = daemon_url, daemon_token, bridge_token
        self.evidence_root = Path(evidence_root).absolute() if evidence_root else None
        self.static_root = Path(static_root or ROOT / 'studio/web/dist').resolve()
        self.slots = threading.BoundedSemaphore(8)
        self.candidates = None
        if candidate_db:
            from candidates import Candidates
            environments = {}
            for item in test_environments or []:
                require(isinstance(item, dict) and set(item) <= {'id', 'label', 'kind', 'daemon_url', 'token_env', 'evidence_root'}
                        and {'id', 'label', 'kind', 'daemon_url', 'token_env'} <= set(item), 'invalid test environment fields')
                identifier(item['id'])
                require(item['id'] not in environments and item['kind'] in ('simulation', 'hardware'), 'invalid/duplicate test environment')
                require(isinstance(item['label'], str) and 1 <= len(item['label']) <= 100, 'invalid test environment label')
                target_url = urlsplit(item['daemon_url'])
                require(target_url.scheme in ('ws', 'wss') and target_url.hostname and not target_url.username
                        and not target_url.query and not target_url.fragment, 'invalid test daemon URL')
                target = Bridge(item['daemon_url'], os.environ.get(item['token_env'], ''), bridge_token,
                                evidence_root=item.get('evidence_root'), origin=origin)
                environments[item['id']] = {'label': item['label'], 'kind': item['kind'],
                                            'identity': digest(item), 'bridge': target}
            self.candidates = Candidates(candidate_db, self, environments)

    async def dispatch(self, command, params):
        if isinstance(command, str) and command.startswith('candidate_'):
            if self.candidates is None:
                raise ValueError('候选功能未启用：请为 Bridge 配置 --candidate-db')
            return await self.candidates.dispatch(command, params)
        if command == 'capture':
            if not isinstance(params, dict):
                raise ValueError('invalid capture request')
            action = params.get('action')
            actions = {
                'channels': ({'session_id'}, set()),
                'start': ({'session_id', 'channels'}, {'duration_ms', 'max_hz', 'max_sample_bytes', 'max_storage_bytes', 'max_frames', 'queue_bytes', 'capture_blobs'}),
                'list': (set(), {'session_id', 'offset', 'limit'}),
                'status': ({'capture_id'}, set()), 'stop': ({'capture_id'}, set()),
                'read': ({'capture_id'}, {'after', 'limit'}), 'data': ({'capture_id'}, {'offset', 'limit'}),
                'export': ({'capture_id'}, set()), 'download': ({'capture_id'}, {'offset', 'limit'}),
                'delete': ({'capture_id'}, set()),
            }
            if action not in actions:
                raise ValueError('unsupported capture action')
            required, optional = actions[action]
            if not required.issubset(params) or not set(params) <= required | optional | {'action'}:
                raise ValueError('unsupported capture fields')
            if 'session_id' in params:
                identifier(params['session_id'])
            if 'capture_id' in params and (not isinstance(params['capture_id'], str) or not re.fullmatch(r'[0-9a-f]{32}', params['capture_id'])):
                raise ValueError('invalid capture ID')
            if action == 'start':
                channels = params['channels']
                if not isinstance(channels, list) or not 1 <= len(channels) <= 16:
                    raise ValueError('select 1..16 channels')
                for channel in channels:
                    if not isinstance(channel, dict) or set(channel) != {'step_id', 'port'}:
                        raise ValueError('invalid capture channel')
                    for value in channel.values():
                        if not isinstance(value, str) or not 1 <= len(value) <= 256 or any(ord(c) < 32 for c in value):
                            raise ValueError('invalid capture channel')
            for key in set(params) - {'action', 'capture_id', 'session_id', 'channels', 'capture_blobs'}:
                if type(params[key]) is not int or params[key] < 0:
                    raise ValueError('invalid capture limit')
            if 'capture_blobs' in params and type(params['capture_blobs']) is not bool:
                raise ValueError('invalid capture_blobs')
            async with DaemonClient(self.daemon_url, token=self.daemon_token, timeout=20) as client:
                return await client.call('channel_capture', params)
        if command in ('capabilities', 'trace'):
            optional = {'node_uid', 'session_id', 'scope_path', 'after', 'limit', 'primitive_id'} if command == 'capabilities' else {'session_id', 'after', 'limit', 'include_data', 'through'}
            if not isinstance(params, dict) or not set(params) <= optional or (command == 'trace' and not params.get('session_id')):
                raise ValueError('invalid Harness fields')
            for key in ('after', 'through') if command == 'trace' else ():
                if key in params and (type(params[key]) is not int or params[key] < 0):
                    raise ValueError('invalid trace cursor')
            if 'limit' in params and (type(params['limit']) is not int or not 1 <= params['limit'] <= 128):
                raise ValueError('invalid Harness limit')
            if 'include_data' in params and type(params['include_data']) is not bool:
                raise ValueError('invalid include_data')
            for key in ('node_uid', 'session_id', 'scope_path', 'primitive_id') + (('after',) if command == 'capabilities' else ()):
                if key in params and (not isinstance(params[key], str) or len(params[key]) > 512):
                    raise ValueError('invalid Harness identifier')
            async with DaemonClient(self.daemon_url, token=self.daemon_token, timeout=20) as client:
                return await client.call('capability_catalog' if command == 'capabilities' else 'session_trace', params)
        fields = {
            'network': set(),
            'monitor': {'session_id', 'step_id', 'node_uid'},
            'connect': set(), 'sessions': set(), 'validate': {'plan'},
            'start': {'plan', 'context_id'}, 'status': {'session_id'},
            'submit': {'session_id', 'request_id', 'payload'},
            'result': {'session_id', 'request_id'}, 'report': {'session_id'},
            'evidence': {'session_id', 'request_id', 'evaluation_id'},
        }
        if command not in fields or not isinstance(params, dict):
            raise ValueError('unsupported command or fields')
        required = fields[command]
        allowed = required | {'offset', 'limit'} if command == 'monitor' else required
        if not required.issubset(params) or not set(params).issubset(allowed):
            raise ValueError('unsupported command or fields')
        for key in ('session_id', 'request_id', 'context_id', 'evaluation_id'):
            if key in params and command != 'monitor':
                identifier(params[key])
        if command == 'monitor':
            for key in ('session_id', 'step_id', 'node_uid'):
                if not isinstance(params[key], str) or len(params[key]) > 256 or any(ord(c) < 32 for c in params[key]):
                    raise ValueError('invalid monitor filter')
        if command == 'monitor':
            for key, minimum, maximum in (('offset', 0, 1000000), ('limit', 1, 1000)):
                if key in params and (type(params[key]) is not int or not minimum <= params[key] <= maximum):
                    raise ValueError('invalid monitor page')
        if command in ('validate', 'start'):
            if isinstance(params['plan'], str):
                # Keep typed JSON numbers in content locks intact. JavaScript
                # would otherwise serialize 1.0 as 1 (and -0.0 as 0).
                params = dict(params, plan=strict_json(params['plan'].encode('utf-8')))
            if not isinstance(params['plan'], dict) or 'operations' not in params['plan']:
                raise ValueError('Studio execution currently requires an operations task')
        if command == 'submit' and len(json.dumps(params['payload'], ensure_ascii=False).encode()) > 32768:
            raise ValueError('goal payload exceeds 32 KiB')
        async with DaemonClient(self.daemon_url, token=self.daemon_token, timeout=20) as client:
            if command == 'network':
                return await client.call('network_status', {})
            if command == 'monitor':
                return await client.call('resource_snapshot', params)
            if command == 'connect':
                # Authenticated goal endpoint, even before any task is selected.
                try:
                    await client.call('goal_status', {'session_id': 'studio_connection_probe'})
                except DaemonError as exc:
                    if 'unauthorized' in str(exc).lower():
                        raise
                    if 'not active' not in str(exc).lower():
                        raise
                return {'connected': True, 'evidence_available': self.evidence_root is not None}
            if command == 'sessions':
                return await client.list_sessions(limit=100)
            if command == 'validate':
                return await client.validate_plan(params['plan'])
            if command == 'start':
                validation = await client.validate_plan(params['plan'])
                if not validation.get('valid'):
                    return {'started': False, 'validation': validation}
                # Caller persists context before sending: lost HTTP reply is
                # resolved via sessions, never a second start with a new ID.
                return await client.call('start_task', params)
            if command == 'status':
                return await client.call('goal_status', params)
            if command == 'submit':
                return await client.call('submit_goal', params)
            if command == 'result':
                return await client.call('goal_status', params)
            report = await client.business_report(params['session_id'], 'r2r_task_service')
            episodes = attach_evidence(from_session_report(report), self.evidence_root)
            if command == 'report':
                return {'summary': report['summary'], 'episodes': episodes}
            if self.evidence_root is None:
                raise ValueError('evidence root is not configured')
            matches = [check for ep in episodes
                       if ep['identity']['session_id'] == params['session_id']
                       and ep['identity']['request_id'] == params['request_id']
                       for check in ep['verification']['checks']
                       if check.get('evaluation_id') == params['evaluation_id']
                       and check.get('evidence') == 'available']
            if len(matches) != 1:
                raise ValueError('evidence is unavailable or does not belong to this request')
            check = matches[0]
            raw = _artifact(self.evidence_root, params['evaluation_id'], 'evaluation.json', 2*1024*1024)
            if hashlib.sha256(raw).hexdigest() != check['evidence_ref']['report_sha256']:
                raise ValueError('evidence changed during read')
            evaluation = decode(raw)
            mime = evaluation['image']['mime_type']
            image = _artifact(self.evidence_root, params['evaluation_id'],
                              'image.png' if mime == 'image/png' else 'image.jpg', 16*1024*1024)
            if hashlib.sha256(image).hexdigest() != check['evidence_ref']['image_sha256']:
                raise ValueError('image changed during read')
            # Do not return provider traces, local paths or arbitrary report fields.
            criteria = [{k: c.get(k) for k in ('id', 'description', 'verdict', 'effective_verdict', 'reason')}
                        for c in evaluation.get('criteria', []) if isinstance(c, dict)]
            return {'evaluation_id': params['evaluation_id'], 'verdict': check['verdict'],
                    'model': check.get('model'), 'criteria': criteria,
                    'evidence_ref': check['evidence_ref'], 'mime_type': mime,
                    'image_base64': base64.b64encode(image).decode('ascii')}


def handler_for(bridge):
    class Handler(BaseHTTPRequestHandler):
        server_version = 'R2RStudio/1'

        def setup(self):
            super().setup()
            self.connection.settimeout(25)

        def log_message(self, *_):
            pass  # Neither credentials nor business payloads belong in access logs.

        def reply(self, status, value, mime='application/json'):
            raw = value if isinstance(value, bytes) else json.dumps(value, ensure_ascii=False, allow_nan=False).encode()
            self.send_response(status)
            self.send_header('Content-Type', mime)
            self.send_header('Content-Length', str(len(raw)))
            self.send_header('Cache-Control', 'no-store')
            self.send_header('X-Content-Type-Options', 'nosniff')
            self.send_header('Referrer-Policy', 'no-referrer')
            self.send_header('Content-Security-Policy', "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; connect-src 'self'; frame-ancestors 'none'; base-uri 'self'")
            self.end_headers()
            self.wfile.write(raw)

        def do_POST(self):
            if self.path != '/api/runtime':
                return self.reply(404, {'error': 'not found'})
            if self.headers.get('Host') != bridge.host or self.headers.get('Origin') != bridge.origin:
                return self.reply(403, {'error': 'origin denied'})
            auth = self.headers.get('Authorization', '')
            if not hmac.compare_digest(auth.encode(), ('Bearer '+bridge.bridge_token).encode()):
                return self.reply(401, {'error': 'unauthorized'})
            if self.headers.get('Content-Type', '').split(';')[0] != 'application/json' or self.headers.get('Transfer-Encoding'):
                return self.reply(415, {'error': 'JSON required'})
            try:
                size = int(self.headers.get('Content-Length', '0'))
            except ValueError:
                size = 0
            if size < 1 or size > 1024*1024:
                return self.reply(413, {'error': 'request must be 1 byte..1 MiB'})
            if not bridge.slots.acquire(blocking=False):
                return self.reply(503, {'error': 'bridge busy; do not automatically retry actions'})
            try:
                body = strict_json(self.rfile.read(size))
                if not isinstance(body, dict) or set(body) != {'command', 'params'}:
                    raise ValueError('expected command and params')
                result = asyncio.run(bridge.dispatch(body['command'], body['params']))
                self.reply(200, {'data': result})
            except (ValueError, KeyError, TypeError) as exc:
                self.reply(400, {'error': str(exc)})
            except DaemonError:
                self.reply(502, {'error': 'daemon rejected the command; check runtime state and configuration'})
            except Exception:
                # A start/submit may have happened before the connection failed.
                self.reply(502, {'error': 'runtime response unavailable; query the saved identity before any new action'})
            finally:
                bridge.slots.release()

        def do_GET(self):
            if self.headers.get('Host') != bridge.host:
                return self.reply(403, {'error': 'host denied'})
            path = unquote(urlsplit(self.path).path)
            if path == '/api/runtime':
                return self.reply(405, {'error': 'POST required'})
            relative = Path(path.lstrip('/') or 'index.html')
            if '..' in relative.parts or any(part.startswith('.') for part in relative.parts):
                return self.reply(404, {'error': 'not found'})
            target = bridge.static_root / relative
            if not target.resolve().is_relative_to(bridge.static_root) or target.is_symlink() or not target.is_file():
                return self.reply(404, {'error': 'not found'})
            return self.reply(200, target.read_bytes(), mimetypes.guess_type(target.name)[0] or 'application/octet-stream')
    return Handler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', default='127.0.0.1')
    parser.add_argument('--port', type=int, default=4180)
    parser.add_argument('--origin', help='exact browser origin; required for non-loopback access')
    parser.add_argument('--daemon-url', default='ws://127.0.0.1:30928')
    parser.add_argument('--evidence-root', type=Path)
    parser.add_argument('--static-root', type=Path)
    parser.add_argument('--candidate-db', type=Path, help='local candidate SQLite database (opt-in)')
    parser.add_argument('--test-environments', type=Path, help='server-owned YAML/JSON test environment allowlist')
    args = parser.parse_args()
    if args.host != '127.0.0.1' and not args.origin:
        parser.error('--origin is required for a non-loopback bind')
    try:
        environments = read_file(args.test_environments) if args.test_environments else []
        require(isinstance(environments, list) and len(environments) <= 16, 'test environments must be a list of at most 16 entries')
        require(not environments or args.candidate_db, '--test-environments requires --candidate-db')
        bridge = Bridge(args.daemon_url, os.environ.get('R2R_DAEMON_TOKEN', ''),
                        os.environ.get('R2R_STUDIO_TOKEN', ''), evidence_root=args.evidence_root,
                        static_root=args.static_root, origin=args.origin or f'http://127.0.0.1:{args.port}',
                        candidate_db=args.candidate_db, test_environments=environments)
    except ValueError as exc:
        parser.error(str(exc))
    with ThreadingHTTPServer((args.host, args.port), handler_for(bridge)) as server:
        print(f'Studio: {bridge.origin} (local bridge, no automatic task execution)', flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == '__main__':
    main()
