"""Authenticated loopback WS goal endpoint, lifetime bound to one R2R session.

Requires websockets==12.0 in Worker environment. No hardware/model dependencies.
"""
import asyncio
import hmac
import json
import os
from pathlib import Path
import time
import r2r
from r2r import R2RPrimitiveBase
from fc_config import load_config
from fc_goal import GoalError, GoalInbox, strict_json, canonical, MAX_MESSAGE


@r2r.primitive(name='R2R.FC.Goal.WebSocket', cost=.1, spec={
    'summary':'Receive one authenticated user goal, freeze and repeatedly publish it as Stream',
    'args':[{'name':'endpoint_profile','type':'string','required':True},
            {'name':'receive_timeout_ms','type':'int','default':120000}],
    'inputs':[], 'outputs':[{'name':'goal','type':'r2r_msgs/msg/Json','method':'stream'}],
    'waits':[], 'emits':[]}, version="0.1.0", author="R2R Team")
class R2R_FC_Goal_WebSocket(R2RPrimitiveBase):
    def execute(self):
        try:
            return asyncio.run(self._serve())
        except Exception as exc:
            # Do not log tokens, raw client input, URLs or provider exceptions.
            return self.create_result(False, 'Goal endpoint failed: ' + type(exc).__name__)

    async def _serve(self):
        from websockets.server import serve
        from websockets.exceptions import ConnectionClosed
        path = os.environ.get('FC_GOAL_CONFIG', '')
        if not path:
            raise GoalError('missing_endpoint_config')
        cfg = load_config(path, max_bytes=MAX_MESSAGE)[self.params['endpoint_profile']]
        if not isinstance(cfg, dict) or cfg.get('host', '127.0.0.1') != '127.0.0.1':
            raise GoalError('loopback_only')
        port = cfg.get('port')
        if type(port) is not int or not 1024 <= port <= 65535:
            raise GoalError('invalid_port')
        token_env = cfg.get('token_env', 'FC_GOAL_TOKEN')
        if not isinstance(token_env, str):
            raise GoalError('invalid_token_env')
        token = os.environ.get(token_env, '')
        if len(token) < 16:
            raise GoalError('missing_endpoint_token')
        origins = cfg.get('origins', [])
        if not isinstance(origins, list) or any(not isinstance(x,str) or x == '*' for x in origins):
            raise GoalError('invalid_origins')
        inbox = GoalInbox(getattr(self, '_session_id', ''), cfg.get('targets'), self.params.get('__goal_kind','single'))
        output = self.get_output_stream('goal')
        if output is None:
            raise GoalError('missing_goal_output')
        receive_ms = self.params.get('receive_timeout_ms',120000)
        if type(receive_ms) is not int or not 1 <= receive_ms <= 300000:
            raise GoalError('invalid_receive_timeout')
        clients = set()
        deadline = time.monotonic() + receive_ms / 1000

        async def handler(ws):
            if len(clients) >= 8:
                await ws.close(1013, 'busy'); return
            clients.add(ws)
            try:
                auth = strict_json(await asyncio.wait_for(ws.recv(), timeout=3))
                if not isinstance(auth,dict) or set(auth) != {'type','token'} or auth.get('type') != 'auth' or not isinstance(auth.get('token'),str) or not hmac.compare_digest(auth['token'].encode(), token.encode()):
                    await ws.close(1008, 'unauthorized'); return
                await ws.send(canonical({'type':'ready', 'accepts':'submit_batch' if inbox.kind=='batch' else 'submit_goal', 'session_id':inbox.session_id, 'goal':inbox.receipt() if inbox.snapshot else None}))
                timestamps = []
                async for raw in ws:
                    now = time.monotonic()
                    timestamps[:] = [x for x in timestamps if now-x < 1]
                    if len(timestamps) >= 10:
                        await ws.close(1008, 'rate_limit'); return
                    timestamps.append(now)
                    try:
                        message = strict_json(raw)
                        if message == {'type':'get_status'}:
                            reply = {'type':'goal_status','session_id':inbox.session_id,'goal':inbox.receipt() if inbox.snapshot else None}
                        else:
                            if inbox.snapshot is None and time.monotonic() >= deadline:
                                raise GoalError('receive_timeout')
                            reply = inbox.submit(message)
                        await ws.send(canonical(reply))
                    except GoalError as exc:
                        await ws.send(canonical({'type':'error','code':str(exc)}))
            except (ConnectionClosed, asyncio.TimeoutError, GoalError):
                await ws.close(1008, 'invalid_connection')
            finally:
                clients.discard(ws)

        # Independent endpoint: no daemon commands; browser origins are opt-in.
        async with serve(handler, '127.0.0.1', port, origins=[None] + origins,
                         max_size=MAX_MESSAGE if inbox.kind=="batch" else 16384, max_queue=4, compression=None,
                         ping_interval=10, ping_timeout=10, close_timeout=1):
            while not r2r.is_cancelled():
                if inbox.snapshot is not None:
                    if not output.write(canonical(inbox.snapshot).encode()):
                        raise GoalError('goal_publish_failed')
                elif time.monotonic() >= deadline:
                    return self.create_result(False, 'Goal receive timeout')
                await asyncio.sleep(.2)
        return self.create_result(False, 'Goal endpoint cancelled')

UserPrimitive = R2R_FC_Goal_WebSocket
