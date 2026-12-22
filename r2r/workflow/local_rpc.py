"""Bounded JSON messages over private local sockets; one request per connection."""
import asyncio
import json
import socket

MAX_FRAME = 2 * 1048576
VERSION = 'r2r.workflow.rpc.v1'


def encode(value):
    data = json.dumps(value, ensure_ascii=False, allow_nan=False, separators=(',', ':')).encode() + b'\n'
    if len(data) > MAX_FRAME:
        raise ValueError('RPC message exceeds 2 MiB')
    return data


def reply_bytes(value):
    try:
        return encode(value)
    except (ValueError, TypeError):
        return encode({'success': False, 'error': 'RPC response exceeds bounds or contains invalid JSON'})


async def read(reader):
    data = await reader.readline()
    if not data or len(data) > MAX_FRAME or not data.endswith(b'\n'):
        raise ValueError('incomplete or oversized RPC message')
    def pairs(items):
        result = {}
        for k, v in items:
            if k in result:
                raise ValueError('duplicate JSON key')
            result[k] = v
        return result
    return json.loads(data, object_pairs_hook=pairs, parse_constant=lambda _: (_ for _ in ()).throw(ValueError('nonfinite JSON')))


async def request(path, method, params=None, *, timeout=10):
    async def call():
        reader, writer = await asyncio.open_unix_connection(str(path), limit=MAX_FRAME)
        try:
            writer.write(encode({'schema_version': VERSION, 'method': method, 'params': params or {}}))
            await writer.drain()
            reply = await read(reader)
            if not reply.get('success'):
                raise RuntimeError(reply.get('error', 'local RPC failed'))
            return reply['data']
        finally:
            writer.close()
            await writer.wait_closed()
    return await asyncio.wait_for(call(), timeout) if timeout is not None else await call()


def request_sync(path, method, params):
    """Driver command entrance: verify with the live coordinator, never a cached grant."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(2)
        sock.connect(str(path))
        sock.sendall(encode({'schema_version': VERSION, 'method': method, 'params': params}))
        data = bytearray()
        while not data.endswith(b'\n'):
            part = sock.recv(65536)
            if not part or len(data) + len(part) > MAX_FRAME:
                raise RuntimeError('authority reply lost or oversized')
            data.extend(part)
        reply = json.loads(data)
        if not reply.get('success'):
            raise RuntimeError(reply.get('error', 'authority rejected'))
        return reply['data']


async def serve_connection(reader, writer, dispatch):
    try:
        try:
            message = await asyncio.wait_for(read(reader), 5)
            if message.get('schema_version') != VERSION or not isinstance(message.get('params'), dict):
                raise ValueError('invalid RPC envelope')
            data = await dispatch(message['method'], message['params'])
            reply = {'success': True, 'data': data}
        except Exception as exc:
            reply = {'success': False, 'error': str(exc)}
        try:
            writer.write(reply_bytes(reply))
            await writer.drain()
        except ConnectionError:
            pass  # A disconnected observer never cancels an admitted action.
    finally:
        writer.close()
        try:
            await writer.wait_closed()
        except ConnectionError:
            pass
