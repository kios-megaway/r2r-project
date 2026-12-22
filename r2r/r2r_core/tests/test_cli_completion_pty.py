"""Exercise actual readline Tab sequences using a framed fake Unix daemon."""
import json
import os
import pty
import select
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path


class CompletionPTY(unittest.TestCase):
    def test_readline_and_bounded_queries(self):
        with tempfile.TemporaryDirectory(prefix='r2r-complete-') as tmp:
            path = str(Path(tmp)/'daemon.sock')
            server = socket.socket(socket.AF_UNIX)
            server.bind(path)
            server.listen(10)
            server.settimeout(.1)
            stopped = threading.Event()
            requests = []
            stall = threading.Event()

            def connection(conn):
                with conn:
                    def exact(n):
                        value = b''
                        while len(value) < n:
                            part = conn.recv(n-len(value))
                            if not part:
                                return None
                            value += part
                        return value
                    length = exact(4)
                    if length is None:
                        return
                    body = exact(struct.unpack('!I', length)[0])
                    request = json.loads(body)
                    requests.append(request['command'])
                    if stall.is_set():
                        stopped.wait(2)
                        return
                    data = ['demo_task'] if request['command'] == 'list_tasks' else {}
                    response = json.dumps({'success': True, 'message': 'ok', 'data': data}).encode()
                    # Fragment the response header too: real sockets need exact reads.
                    frame = struct.pack('!I', len(response)) + response
                    for b in (frame[:1], frame[1:3], frame[3:]):
                        conn.sendall(b)

            def serve():
                while not stopped.is_set():
                    try:
                        conn, _ = server.accept()
                    except socket.timeout:
                        continue
                    threading.Thread(target=connection, args=(conn,), daemon=True).start()

            thread = threading.Thread(target=serve, daemon=True)
            thread.start()
            master, slave = pty.openpty()
            env = dict(os.environ, TERM='xterm', INPUTRC='/dev/null')
            proc = subprocess.Popen([os.environ['R2R_TEST_CLI'], '--socket', path],
                                    stdin=slave, stdout=slave, stderr=slave, env=env)
            os.close(slave)

            def read_until(marker, timeout=3):
                end = time.monotonic()+timeout
                data = b''
                while marker not in data and time.monotonic() < end:
                    if select.select([master], [], [], max(0, end-time.monotonic()))[0]:
                        data += os.read(master, 65536)
                self.assertIn(marker, data, data.decode(errors='replace'))
                return data

            def attempt(text, expected):
                os.write(master, b'\x15'+text+b'\t')
                return read_until(expected)

            try:
                read_until(b'r2r> ')
                attempt(b'list pri', b'primitives ')
                attempt(b'project rel', b'reload ')
                attempt(b'run dem', b'demo_task ')
                attempt(b'run demo_task --w', b'--wait ')
                attempt(b'descri', b'describe ')
                attempt(b'job his', b'history ')
                os.write(master, b'\x15list \t\t')
                result = read_until(b'primitives')
                self.assertNotIn(b'ntp_sync', result)
                self.assertEqual(requests, ['list_tasks'])
                # No response from daemon: a Tab must still let Enter execute help.
                stall.set()
                start = time.monotonic()
                os.write(master, b'\x15run missing\t\x15help\n')
                read_until(b'Available Commands', timeout=1.5)
                self.assertLess(time.monotonic()-start, 1.5)
                os.write(master, b'quit\n')
                proc.wait(timeout=3)
                self.assertEqual(proc.returncode, 0)
            finally:
                stopped.set()
                if proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=3)
                os.close(master)
                thread.join(timeout=1)
                server.close()


    def test_websocket_completion_timeout_keeps_repl_responsive(self):
        import asyncio
        import websockets
        ready, stall = threading.Event(), threading.Event()
        state = {}

        async def handler(ws, *args):
            try:
                async for text in ws:
                    if stall.is_set():
                        continue
                    req = json.loads(text)
                    await ws.send(json.dumps({'success': True, 'message': 'ok',
                        'request_id': req['request_id'], 'data': ['ws_demo']}))
            except websockets.exceptions.ConnectionClosed:
                pass

        async def serve():
            state['loop'] = asyncio.get_running_loop()
            state['stop'] = asyncio.Event()
            async with websockets.serve(handler, '127.0.0.1', 0,
                                        subprotocols=['r2r-protocol'], close_timeout=.1) as server:
                state['port'] = server.sockets[0].getsockname()[1]
                ready.set()
                await state['stop'].wait()

        thread = threading.Thread(target=lambda: asyncio.run(serve()), daemon=True)
        thread.start()
        self.assertTrue(ready.wait(3))
        master, slave = pty.openpty()
        proc = subprocess.Popen([os.environ['R2R_TEST_CLI'], '--url',
            f"ws://127.0.0.1:{state['port']}"], stdin=slave, stdout=slave, stderr=slave,
            env=dict(os.environ, TERM='xterm', INPUTRC='/dev/null'))
        os.close(slave)

        def read_until(marker, timeout=3):
            end = time.monotonic()+timeout
            data = b''
            while marker not in data and time.monotonic() < end:
                if select.select([master], [], [], max(0, end-time.monotonic()))[0]:
                    data += os.read(master, 65536)
            self.assertIn(marker, data, data.decode(errors='replace'))
            return data

        try:
            read_until(b'r2r> ')
            os.write(master, b'run ws_\t')
            read_until(b'ws_demo ')
            stall.set()
            start = time.monotonic()
            os.write(master, b'\x15run missing\t\x15help\n')
            output = read_until(b'Available Commands', timeout=.8)
            self.assertLess(time.monotonic()-start, .8)
            self.assertNotIn(b'[WS]', output)
            os.write(master, b'quit\n')
            proc.wait(timeout=3)
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=3)
            os.close(master)
            state['loop'].call_soon_threadsafe(state['stop'].set)
            thread.join(timeout=2)
            self.assertFalse(thread.is_alive())


if __name__ == '__main__':
    unittest.main(verbosity=2)
