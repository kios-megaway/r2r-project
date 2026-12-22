#!/usr/bin/env python3
"""Bounded-window, application-confirmed ROS/R2R throughput on TCP loopback.

Source ROS and set R2R_BRIDGE_EXT_DIR. Includes Python serialization and full
payload validation for both topic paths; reports round-trip latency, not one-way
latency or an unbounded saturation bandwidth. Uses the compatibility echo servers.
"""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import queue
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time

import benchmark_ros_compatibility as bench


def summary(latencies, elapsed, before_cpu, pids, payload_bytes=0):
    cpu, rss = bench.counters(pids)
    values = sorted(latencies)
    return dict(samples=len(values), elapsed_s=elapsed,
                p50_us=statistics.median(values), p95_us=values[int((len(values)-1)*.95)],
                p99_us=values[int((len(values)-1)*.99)],
                completions_per_s=len(values)/elapsed,
                confirmed_payload_mib_s=len(values)*payload_bytes/elapsed/1048576,
                aggregate_cpu_core_percent=(cpu-before_cpu)/elapsed*100,
                aggregate_rss_mib=rss/1048576, processes=len(pids), failures=0,
                latencies_us=latencies)


def concurrent_calls(function, count, warmup, window, pids):
    # One application worker per outstanding operation, equally for ROS and R2R.
    with concurrent.futures.ThreadPoolExecutor(max_workers=window) as pool:
        list(pool.map(function, range(warmup)))
        def call(i):
            stamp = time.perf_counter_ns()
            function(i)
            return (time.perf_counter_ns()-stamp)/1000
        before, _ = bench.counters(pids)
        started = time.perf_counter()
        pending, latencies, sent = set(), [], 0
        while sent < count or pending:
            while sent < count and len(pending) < window:
                pending.add(pool.submit(call, sent))
                sent += 1
            done, pending = concurrent.futures.wait(pending, return_when=concurrent.futures.FIRST_COMPLETED)
            latencies.extend(f.result() for f in done)
        return summary(latencies, time.perf_counter()-started, before, pids)


def stream(send, receive, count, warmup, window, pids, payload_bytes):
    for i in range(warmup):
        send(i)
        assert receive() == i
    before, _ = bench.counters(pids)
    started = time.perf_counter()
    sent, completed, pending, latencies = 0, 0, {}, []
    while completed < count:
        while sent < count and len(pending) < window:
            pending[sent] = time.perf_counter_ns()
            send(sent)
            sent += 1
        sequence = receive()
        if sequence not in pending:
            raise RuntimeError('unexpected/duplicate topic sequence: %s' % sequence)
        latencies.append((time.perf_counter_ns()-pending.pop(sequence))/1000)
        completed += 1
    result = summary(latencies, time.perf_counter()-started, before, pids, payload_bytes)
    result.update(sent=sent, received=completed, missing=len(pending))
    return result


def benchmark(args):
    import rclpy
    from rclpy.node import Node
    from rclpy.executors import SingleThreadedExecutor
    from rclpy.action import ActionClient
    from rclpy.serialization import serialize_message, deserialize_message
    from example_interfaces.srv import AddTwoInts
    from example_interfaces.action import Fibonacci
    from std_msgs.msg import String
    from r2r.ros import RosBridgeClient
    from r2r.msg import default_registry
    from ros2_r2r_bridge.convert import Converter
    from rclpy.utilities import get_rmw_implementation_identifier

    rclpy.init(args=[])
    node = Node('ros_r2r_throughput_client')
    executor = SingleThreadedExecutor()
    executor.add_node(node)
    spinning = threading.Thread(target=executor.spin)
    spinning.start()
    processes = []
    output = dict(window=args.window, warmup=args.warmup,
                  bridge_executor='SingleThreadedExecutor (production default)', ros_server_threads=4,
                  scope='same host, separate processes, bounded outstanding window, application-confirmed RTT',
                  topic_encoding='String; serialize and validate full payload on each send/receive; IDs embedded in payload',
                  topic_qos='ROS reliable/volatile/keep_last(10); ordinary R2R echo is not full DDS QoS equivalence',
                  rmw=get_rmw_implementation_identifier(), ros_distro=os.getenv('ROS_DISTRO'),
                  source_head=subprocess.check_output(['git','-C',str(bench.ROOT),'rev-parse','HEAD'],text=True).strip(),
                  source_state='modified worktree',cases={})
    def await_future(future):
        event = threading.Event()
        future.add_done_callback(lambda _: event.set())
        if not event.wait(15):
            raise TimeoutError('ROS operation timed out')
        return future.result()
    def stop(process):
        if process.poll() is None:
            os.killpg(process.pid, signal.SIGTERM)
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
    try:
        with tempfile.TemporaryDirectory(prefix='r2r-throughput-') as temporary:
            root = Path(temporary)
            with (root/'server.log').open('w+') as log:
                def start(role, endpoint=''):
                    directory = root/(role+str(len(processes)))
                    directory.mkdir()
                    process = subprocess.Popen([sys.executable,str(Path(bench.__file__).resolve()),
                        '--role',role,'--directory',str(directory),'--endpoint',endpoint],
                        stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
                    processes.append(process)
                    bench.wait(lambda: (directory/'ready').exists() or process.poll() is not None)
                    if process.poll() is not None:
                        raise RuntimeError('server failed: '+(root/'server.log').read_text()[-4000:])
                    return process
                ros = start('ros')
                service_client = node.create_client(AddTwoInts,'/bench/add')
                action_client = ActionClient(node,Fibonacci,'/bench/fibonacci')
                assert service_client.wait_for_service(timeout_sec=15)
                assert action_client.wait_for_server(timeout_sec=15)
                def service(i):
                    assert await_future(service_client.call_async(AddTwoInts.Request(a=i,b=1))).sum == i+1
                def action(i):
                    goal = await_future(action_client.send_goal_async(Fibonacci.Goal(order=2)))
                    assert goal.accepted
                    result = await_future(goal.get_result_async())
                    assert result.status == 4 and list(result.result.sequence) == [0,1]
                for name, fn in [('ros_service',service),('ros_action',action)]:
                    output['cases'][name] = concurrent_calls(fn,args.samples,args.warmup,args.window,[os.getpid(),ros.pid])
                received = queue.Queue()
                subscription = node.create_subscription(String,'/bench/ros_output',received.put,10,raw=True)
                publisher = node.create_publisher(String,'/bench/ros_input',10)
                bench.wait(lambda: publisher.get_subscription_count()>0)
                def topics(role, pids, transport=None):
                    converter = Converter('std_msgs/msg/String',default_registry())
                    for size in args.payload_bytes:
                        suffix = 'x'*(size-16)
                        def send(i):
                            cdr = serialize_message(String(data=f'{i:016x}'+suffix))
                            if transport is None:
                                publisher.publish(cdr)
                            else:
                                assert transport.publish('bench_request',converter.ros_to_r2r(cdr))
                        def receive():
                            raw = received.get(timeout=15) if transport is None else transport.read('bench_response',15000)
                            assert raw is not None
                            cdr = raw if transport is None else converter.r2r_to_ros(raw)
                            body = deserialize_message(cdr,String).data
                            assert len(body) == size and body[16:] == suffix
                            return int(body[:16],16)
                        count = args.large_samples if size >= 1048576 else args.samples
                        output['cases'][role+'_topic_'+str(size)] = stream(send,receive,count,args.warmup,args.window,pids,size)
                topics('ros',[os.getpid(),ros.pid])
                node.destroy_subscription(subscription)
                node.destroy_publisher(publisher)
                for role in ('r2r','bridge'):
                    with socket.socket() as sock:
                        sock.bind(('127.0.0.1',0))
                        endpoint = 'tcp/127.0.0.1:'+str(sock.getsockname()[1])
                    current = start(role,endpoint)
                    transport = bench.open_transport(endpoint,False)
                    try:
                        gateway = RosBridgeClient('bench_native' if role=='r2r' else 'bench_bridge',transport=transport)
                        gateway.describe()
                        pids = [os.getpid(),current.pid]+([ros.pid] if role=='bridge' else [])
                        def service(i):
                            assert gateway.call_service('add',dict(a=i,b=1)).result() == dict(sum=i+1)
                        def action(i):
                            assert gateway.send_goal('fibonacci',dict(order=2)).result() == dict(sequence=[0,1])
                        for name, fn in [('service',service),('action',action)]:
                            output['cases'][role+'_'+name] = concurrent_calls(fn,args.samples,args.warmup,args.window,pids)
                        transport.declare_subscriber('bench_response','r2r/pubsub/bench/output')
                        transport.declare_publisher('bench_request','r2r/pubsub/bench/input')
                        time.sleep(.3)
                        topics(role,pids,transport)
                    finally:
                        transport.close()
                        stop(current)
                destination = Path(args.out)
                destination.parent.mkdir(parents=True,exist_ok=True)
                destination.write_text(json.dumps(output,indent=2)+'\n')
                print(json.dumps({name:{k:v for k,v in row.items() if k!='latencies_us'} for name,row in output['cases'].items()},indent=2))
    finally:
        for process in reversed(processes):
            stop(process)
        executor.shutdown(timeout_sec=5)
        spinning.join(timeout=5)
        node.destroy_node()
        rclpy.shutdown()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--window',type=int,default=8)
    parser.add_argument('--samples',type=int,default=600)
    parser.add_argument('--large-samples',type=int,default=200)
    parser.add_argument('--warmup',type=int,default=30)
    parser.add_argument('--payload-bytes',type=int,nargs='+',default=[256,65536,1048576])
    parser.add_argument('--out',required=True)
    args = parser.parse_args()
    if not 1 <= args.window <= 8 or min(args.samples,args.large_samples) < 1 or args.warmup < 0 or min(args.payload_bytes) < 16:
        parser.error('window must be 1..8 (ROS history depth 10); counts positive; warmup nonnegative; payload >=16')
    benchmark(args)
