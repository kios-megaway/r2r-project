#!/usr/bin/env python3
"""Exercise real Zenoh deferred replies, authentication, backpressure and teardown."""
import concurrent.futures
import json
import os
from pathlib import Path
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[4]
sys.path[:0] = [str(ROOT/'r2r_core/python_runtime'), os.environ['R2R_BRIDGE_EXT_DIR']]
import r2r_worker_zenoh as transport
from r2r.ros import RosProvider


def unavailable(function):
    try:
        function()
    except RuntimeError:
        return
    raise AssertionError('query unexpectedly succeeded')


def main():
    transport.open(json.dumps(dict(mode='peer',scouting=dict(multicast=dict(enabled=False),gossip=dict(enabled=False),delay=0))))
    try:
        with tempfile.TemporaryDirectory(prefix='r2r-ros-rpc-') as directory:
            secret = Path(directory)/'secret'
            bad = Path(directory)/'bad'
            secret.write_text('a'*48); secret.chmod(0o600)
            bad.write_text('b'*48); bad.chmod(0o600)
            key='r2r/ros2/transport_test/rpc'
            transport.declare_rpc(key,str(secret),1)
            with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
                query=pool.submit(transport.query_rpc,key,b'hello',1000,str(secret))
                ident,payload=transport.receive_rpc(key,500)
                assert payload==b'hello'
                overflow=pool.submit(transport.query_rpc,key,b'overflow',150,str(secret))
                unavailable(overflow.result)
                assert transport.reply_rpc(key,ident,b'world')
                assert query.result()==b'world'
                unavailable(lambda:transport.query_rpc(key,b'bad',150,str(bad)))
                assert transport.receive_rpc(key,10) is None
                waiter=pool.submit(transport.receive_rpc,key,2000)
                transport.undeclare_rpc(key)
                assert waiter.result() is None
            provider=RosProvider(endpoint='discovery_test',transport=transport)
            provider.start()
            try:
                response=json.loads(transport.query_rpc(provider.key,json.dumps(dict(protocol='r2r.ros.v1',operation='submit',request_id='a'*32)).encode(),1000))
                assert response['code']=='ENDPOINT_BINDING_REQUIRED'
                assert not provider.ledger.records
            finally:
                provider.close()
        print(json.dumps(dict(authenticated_rpc=True,rejected_bad_secret=True,bounded_pending=True,shutdown_wakes_reader=True,discovery_cannot_mutate=True)))
    finally:
        transport.close()


if __name__=='__main__':
    main()
