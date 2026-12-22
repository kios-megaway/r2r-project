import asyncio
import copy
import http.client
import json
from pathlib import Path
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch
from http.server import ThreadingHTTPServer

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from runtime_bridge import Bridge, handler_for

TOKEN = 'studio-test-token-not-for-production'


class FakeDaemon:
    calls = []
    valid = True
    async def __aenter__(self): return self
    async def __aexit__(self, *args): pass
    def __init__(self, *args, **kwargs): pass
    async def call(self, command, params):
        self.calls.append((command, params))
        if command == 'start_task': return {'session_id': 's'}
        return {'accepted': True}
    async def validate_plan(self, plan):
        self.calls.append(('validate_plan', plan)); return {'valid': self.valid}
    async def list_sessions(self, limit): return {'sessions': []}
    async def business_report(self, sid, source):
        return {'summary': {'session_id': sid}, 'episodes': []}


class BridgeDispatchTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.bridge = Bridge('ws://127.0.0.1:1', 'daemon-secret', TOKEN)
        FakeDaemon.calls = []; FakeDaemon.valid = True

    async def test_capture_allowlist_keeps_daemon_credentials_private(self):
        for params in [dict(action='start', session_id='s', channels=[dict(step_id='a', port='out')], __token='injection'),
                       dict(action='download', capture_id='../bad'),
                       dict(action='start', session_id='s', channels=[]),
                       dict(action='status', capture_id='a'*32, path='/tmp/private')]:
            with self.assertRaises(ValueError):
                await self.bridge.dispatch('capture', params)
        with patch('runtime_bridge.DaemonClient', FakeDaemon):
            await self.bridge.dispatch('capture', dict(action='start', session_id='s', channels=[dict(step_id='a', port='out')]))
        self.assertEqual(FakeDaemon.calls[-1][0], 'channel_capture')

    async def test_allowlist_and_field_injection(self):
        for command, params in [('cancel', {}), ('inject_plan', {'plan': {}}),
                                ('connect', {'__token': 'override'}), ('status', {'session_id':'../bad'}),
                                ('start', {'plan': {}, 'context_id': 'ctx'}),
                                ('evidence', {'session_id': 's','request_id':'r','evaluation_id':'../file'})]:
            with self.subTest(command=command), self.assertRaises(ValueError):
                await self.bridge.dispatch(command, params)

    async def test_harness_queries_are_bounded_and_credentials_are_server_owned(self):
        with patch('runtime_bridge.DaemonClient', FakeDaemon):
            await self.bridge.dispatch('capabilities', {'node_uid':'peer', 'limit':64})
            self.assertEqual(FakeDaemon.calls[-1], ('capability_catalog', {'node_uid':'peer', 'limit':64}))
            await self.bridge.dispatch('trace', {'session_id':'s', 'after':0, 'limit':100, 'through':5})
            self.assertEqual(FakeDaemon.calls[-1][0], 'session_trace')
        for command, params in [('trace', {'session_id':'s', '__token':'override'}),
                                ('trace', {'session_id':'s', 'limit':129}),
                                ('trace', {'session_id':'s', 'after':True}),
                                ('trace', {'session_id':'s', 'include_data':'yes'}),
                                ('capabilities', {'limit':0})]:
            with self.assertRaises(ValueError):
                await self.bridge.dispatch(command, params)

    async def test_network_status_has_no_client_supplied_fields(self):
        with patch('runtime_bridge.DaemonClient', FakeDaemon):
            await self.bridge.dispatch('network', {})
        self.assertEqual(FakeDaemon.calls[-1], ('network_status', {}))
        with self.assertRaises(ValueError):
            await self.bridge.dispatch('network', {'__token': 'override'})

    async def test_monitor_forwards_only_validated_filters(self):
        params = {'session_id': 's', 'step_id': '', 'node_uid': ''}
        with patch('runtime_bridge.DaemonClient', FakeDaemon):
            await self.bridge.dispatch('monitor', params)
        self.assertEqual(FakeDaemon.calls[-1], ('resource_snapshot', params))
        for bad in ({'session_id': 's\n', 'step_id': '', 'node_uid': ''},
                    {'session_id': 's', 'step_id': '', 'node_uid': '', '__token': 'x'}):
            with self.assertRaises(ValueError): await self.bridge.dispatch('monitor', bad)

    async def test_start_validates_and_preserves_context(self):
        plan = {'operations': {'steps': ['a']}, 'steps': []}
        with patch('runtime_bridge.DaemonClient', FakeDaemon):
            result = await self.bridge.dispatch('start', {'plan': plan, 'context_id': 'saved_ctx'})
        self.assertEqual(result['session_id'], 's')
        self.assertEqual(FakeDaemon.calls[-1], ('start_task', {'plan': plan, 'context_id': 'saved_ctx'}))
        FakeDaemon.valid = False; FakeDaemon.calls.clear()
        with patch('runtime_bridge.DaemonClient', FakeDaemon):
            result = await self.bridge.dispatch('start', {'plan': plan, 'context_id': 'saved_ctx'})
        self.assertFalse(result['started']); self.assertEqual(len(FakeDaemon.calls), 1)

    async def test_original_json_preserves_float_types_and_rejects_duplicate_keys(self):
        raw='{"operations":{"steps":["a"]},"steps":[],"x":1.0,"y":-0.0}'
        with patch('runtime_bridge.DaemonClient', FakeDaemon):
            await self.bridge.dispatch('start', {'plan':raw,'context_id':'ctx'})
        forwarded=FakeDaemon.calls[-1][1]['plan']
        self.assertIs(type(forwarded['x']), float)
        self.assertEqual(json.dumps(forwarded['y']), '-0.0')
        with self.assertRaises(ValueError):
            await self.bridge.dispatch('validate', {'plan':'{"operations":{},"operations":{}}'})

    async def test_submit_bounded_payload_and_no_retry(self):
        with self.assertRaises(ValueError):
            await self.bridge.dispatch('submit', {'session_id':'s','request_id':'r','payload':'x'*32769})
        with patch('runtime_bridge.DaemonClient', FakeDaemon):
            await self.bridge.dispatch('submit', {'session_id':'s','request_id':'r','payload':{'target':'x'}})
        self.assertEqual(len(FakeDaemon.calls), 1)

    async def test_evidence_requires_matching_request_and_known_evaluation(self):
        self.bridge.evidence_root = Path('/not-a-client-path')
        episode = {'identity': {'session_id':'s','request_id':'r'}, 'verification': {'checks': [
            {'evaluation_id':'e','evidence':'available','verdict':'PASS','evidence_ref':{'report_sha256':'wrong'}}]}}
        with patch('runtime_bridge.DaemonClient', FakeDaemon), patch('runtime_bridge.from_session_report', return_value=[episode]), patch('runtime_bridge.attach_evidence', side_effect=lambda eps, root: eps), patch('runtime_bridge._artifact') as read:
            for params in ({'session_id':'s','request_id':'other','evaluation_id':'e'},
                           {'session_id':'s','request_id':'r','evaluation_id':'unknown'}):
                with self.assertRaises(ValueError): await self.bridge.dispatch('evidence', params)
            read.assert_not_called()
            read.return_value=b'{}'
            with self.assertRaisesRegex(ValueError, 'changed'):
                await self.bridge.dispatch('evidence', {'session_id':'s','request_id':'r','evaluation_id':'e'})

    def test_requires_auth_configuration_and_exact_origin(self):
        for token, origin in [('', 'http://127.0.0.1:4180'), (TOKEN, 'http://host/path'), (TOKEN, 'http://u:p@host')]:
            with self.assertRaises(ValueError): Bridge('ws://localhost', 'secret', token, origin=origin)
        with self.assertRaises(ValueError): Bridge('ws://localhost', '', TOKEN)


class BridgeHTTPTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        root=Path(cls.temp.name);(root/'index.html').write_text('<h1>Studio</h1>');(root/'secret').symlink_to('/etc/passwd')
        cls.bridge=Bridge('ws://localhost', 'daemon-secret', TOKEN, static_root=root)
        cls.commands=[]
        async def dispatch(command, params):
            cls.commands.append((command, params))
            return {'connected':True}
        cls.bridge.dispatch=dispatch
        cls.server=ThreadingHTTPServer(('127.0.0.1',0),handler_for(cls.bridge))
        cls.host=f'127.0.0.1:{cls.server.server_port}'; cls.origin='http://'+cls.host
        cls.bridge.host=cls.host; cls.bridge.origin=cls.origin
        cls.thread=threading.Thread(target=cls.server.serve_forever,daemon=True);cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown();cls.server.server_close();cls.thread.join();cls.temp.cleanup()

    def request(self, method='POST', path='/api/runtime', raw=None, **overrides):
        headers={'Origin':self.origin,'Authorization':'Bearer '+TOKEN,'Content-Type':'application/json',**overrides}
        body=raw if raw is not None else json.dumps({'command':'connect','params':{}})
        conn=http.client.HTTPConnection(self.host,timeout=3)
        conn.request(method,path,body=body if method=='POST' else None,headers=headers)
        response=conn.getresponse();data=response.read();status=response.status;response_headers=dict(response.getheaders());conn.close()
        return status,data,response_headers

    def test_token_origin_host_and_cors(self):
        for headers in ({'Authorization':'Bearer wrong'}, {'Origin':'http://evil.test'}, {'Origin':''}, {'Host':'evil.test'}):
            status,_,_=self.request(**headers);self.assertIn(status,(401,403))
        status,body,headers=self.request();self.assertEqual(status,200)
        self.assertNotIn('Access-Control-Allow-Origin',headers)
        self.assertEqual(headers['Cache-Control'],'no-store');self.assertNotIn(b'daemon-secret',body)

    def test_input_format_size_and_duplicate_fields(self):
        self.assertEqual(self.request(**{'Content-Type':'text/plain'})[0],415)
        # The server rejects Content-Length before reading the body. Do not race
        # its deliberate early close with a megabyte upload (BrokenPipe on Linux).
        self.assertEqual(self.request(raw='', **{'Content-Length': str(1024*1024+1)})[0],413)
        self.assertEqual(self.request(raw='{"command":"connect","command":"cancel","params":{}}')[0],400)
        self.assertEqual(self.request(raw='{"command":"connect","params":{},"extra":1}')[0],400)

    def test_static_routes_do_not_read_arbitrary_files(self):
        self.assertEqual(self.request('GET','/')[0],200)
        for path in ('/secret','/../etc/passwd','/%2e%2e/etc/passwd','/.env'):
            self.assertEqual(self.request('GET',path)[0],404)
        self.assertEqual(self.request('GET','/api/runtime')[0],405)


if __name__ == '__main__': unittest.main()
