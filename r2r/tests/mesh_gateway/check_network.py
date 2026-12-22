"""Verify cached multi-hop diagnostics and windowed files in the gateway test."""
import json, os, socket, struct, hashlib
from pathlib import Path
root=Path(os.environ['OUT'])
def call(node, command, params=None):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(60);sock.connect(str(root/'run'/f'{node}.sock'))
        body=json.dumps(dict(command=command,params=params or {})).encode();sock.sendall(struct.pack('!I',len(body))+body)
        def read(n):
            data=b''
            while len(data)<n:
                piece=sock.recv(n-len(data))
                if not piece:raise RuntimeError('closed')
                data+=piece
            return data
        while True:
            reply=json.loads(read(struct.unpack('!I',read(4))[0]))
            if reply.get('data',{}).get('is_final') is False:continue
            if not reply.get('success'):raise RuntimeError(reply)
            return reply['data']
status=call('A','network_status')
(root/'network-status.json').write_text(json.dumps(status,indent=2))
assert len(status['peers'])==3,status
assert all(p['link']['measured'] and p['link']['probe_samples']>0 for p in status['peers']),status
print('PASS multi-hop measured network_status',flush=True)
target=next(p['uuid'] for p in status['peers'] if p['name']=='robot_d')
source=root/'source.bin';payload=bytes(range(256))*(32768+1);source.write_bytes(payload)
pushed=call('A','transfer_file',dict(remote_uuid=target,remote_path=str(root/'remote.bin'),local_file=str(source)))
assert pushed['success'] and pushed['window']==4,pushed
assert hashlib.sha256((root/'remote.bin').read_bytes()).digest()==hashlib.sha256(payload).digest()
print('PASS multi-hop windowed push',flush=True)
pulled=call('A','pull_file',dict(remote_uuid=target,remote_path=str(root/'remote.bin'),local_file=str(root/'pulled.bin')))
assert pulled['success'] and pulled['window']==4,pulled
assert (root/'pulled.bin').read_bytes()==payload
print('PASS multi-hop windowed pull',flush=True)
