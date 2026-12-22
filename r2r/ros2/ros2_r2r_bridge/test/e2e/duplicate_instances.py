#!/usr/bin/env python3
"""Prove duplicate public names cannot fan out a mutating request."""
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[4]
sys.path[:0] = [str(ROOT/'r2r_core/python_runtime'),os.environ['R2R_BRIDGE_EXT_DIR']]
from r2r.ros import RosBridgeClient, RosProvider, RosError
import r2r_worker_zenoh as transport


def open_transport(endpoint, listen):
    config=dict(mode='peer' if listen else 'client',scouting=dict(multicast=dict(enabled=False),gossip=dict(enabled=False),delay=0))
    config['listen' if listen else 'connect']=dict(endpoints=[endpoint])
    transport.open(json.dumps(config))


def child(endpoint,directory,name):
    path=Path(directory)
    stop=threading.Event()
    signal.signal(signal.SIGTERM,lambda *_:stop.set())
    open_transport(endpoint,False)
    provider=RosProvider(endpoint='duplicate',transport=transport,cancelled=stop.is_set)
    def add(request,context):
        with (path/(name+'.calls')).open('a') as file:
            file.write(context.request_id+'\n')
        return dict(sum=request['a']+request['b'])
    provider.service('add','example_interfaces/srv/AddTwoInts',add)
    provider.start();(path/(name+'.ready')).touch()
    try:
        provider.serve()
    finally:
        provider.close();transport.close()


def main():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1',0));endpoint='tcp/127.0.0.1:'+str(sock.getsockname()[1])
    open_transport(endpoint,True)
    processes=[]
    try:
        with tempfile.TemporaryDirectory(prefix='r2r-ros-discovery-') as directory:
            path=Path(directory)
            for name in ('first','second'):
                processes.append(subprocess.Popen([sys.executable,__file__,'--child',endpoint,directory,name]))
            end=time.monotonic()+10
            while not all((path/(name+'.ready')).exists() for name in ('first','second')):
                if time.monotonic()>end:raise TimeoutError('provider startup timed out')
                if any(process.poll() is not None for process in processes):raise RuntimeError('provider exited')
                time.sleep(.01)
            client=RosBridgeClient('duplicate',transport=transport,timeout_ms=1000)
            try:
                client.call_service('add',dict(a=20,b=22))
            except RosError as error:
                assert error.code=='UNAVAILABLE' and 'multiple' in str(error)
            else:
                raise AssertionError('duplicate endpoint accepted a mutation')
            assert not list(path.glob('*.calls'))
            removed=processes.pop()
            removed.terminate();removed.wait(timeout=5)
            time.sleep(.3)
            assert client.call_service('add',dict(a=20,b=22)).result()==dict(sum=42)
            assert len((path/'first.calls').read_text().splitlines())==1
            print(json.dumps(dict(duplicate_discovery_rejected=True,no_fanout_execution=True,unique_instance_executes_once=True)))
    finally:
        for process in processes:
            process.terminate()
            try:process.wait(timeout=5)
            except subprocess.TimeoutExpired:process.kill();process.wait()
        transport.close()


if __name__=='__main__':
    if len(sys.argv)>1:child(*sys.argv[2:])
    else:main()
