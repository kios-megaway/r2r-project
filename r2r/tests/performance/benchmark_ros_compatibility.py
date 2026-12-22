#!/usr/bin/env python3
"""Same-host process-separated ROS/R2R request and topic round-trip benchmark.

Source ROS setup before running. This measures communication paths, not task
scheduling or hard real-time behavior. Results include topology and QoS scope.
"""
import argparse
import collections
import contextlib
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

PROFILE = None
RAW_SAMPLES = False


class Profile:
    def __init__(self):
        self.values = collections.defaultdict(list)

    @contextlib.contextmanager
    def stage(self, name):
        start = time.perf_counter_ns()
        try:
            yield
        finally:
            self.values[name].append((time.perf_counter_ns()-start)/1000)

    def transport(self, module):
        for method in ('query_rpc', 'publish', 'read'):
            original = getattr(module, method)
            def measured(*args, _method=method, _original=original, **kwargs):
                name = _method
                if _method == 'query_rpc':
                    name += ':' + json.loads(args[1])['operation']
                sent_wall = time.time()
                with self.stage(name):
                    result = _original(*args, **kwargs)
                if _method == 'query_rpc':
                    data = json.loads(result).get('data', {})
                    if name == 'query_rpc:submit' and 'created_at' in data:
                        self.values['submit_send_to_admit_us'].append((data['created_at']-sent_wall)*1e6)
                        self.values['submit_admit_to_return_us'].append((time.time()-data['created_at'])*1e6)
                    if data.get('state') in ('SUCCEEDED', 'ABORTED', 'CANCELED'):
                        self.values['server_record_age_us'].append((data['updated_at']-data['created_at'])*1e6)
                return result
            setattr(module, method, measured)

    def summary(self):
        return {name: dict(samples=len(v), p50_us=statistics.median(v),
                           p95_us=sorted(v)[int((len(v)-1)*.95)])
                for name, v in self.values.items() if v}


def stage(name):
    return PROFILE.stage(name) if PROFILE else contextlib.nullcontext()


ROOT=Path(__file__).resolve().parents[2]
sys.path[:0]=[str(ROOT/'r2r_core/python_runtime'),str(ROOT/'ros2/ros2_r2r_bridge')]
if os.environ.get('R2R_BRIDGE_EXT_DIR'):sys.path.insert(0,os.environ['R2R_BRIDGE_EXT_DIR'])


def wait(check,timeout=15):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        value=check()
        if value:return value
        time.sleep(.01)
    raise TimeoutError('benchmark startup timed out')


def open_transport(endpoint,listen):
    import r2r_worker_zenoh as transport
    config=dict(mode='peer' if listen else 'client',scouting=dict(multicast=dict(enabled=False),gossip=dict(enabled=False),delay=0))
    config['listen' if listen else 'connect']=dict(endpoints=[endpoint])
    transport.open(json.dumps(config));return transport


def server(options):
    stop=threading.Event();signal.signal(signal.SIGTERM,lambda *_:stop.set())
    root=Path(options.directory)
    if options.role=='r2r':
        from r2r.ros import RosProvider
        transport=open_transport(options.endpoint,True)
        provider=RosProvider(endpoint='bench_native',transport=transport,cancelled=stop.is_set)
        provider.service('add','example_interfaces/srv/AddTwoInts',lambda request,ctx:dict(sum=request['a']+request['b']))
        provider.action('fibonacci','example_interfaces/action/Fibonacci',lambda goal,ctx:dict(sequence=[0,1]))
        provider_thread=threading.Thread(target=provider.serve);provider_thread.start()
        transport.declare_subscriber('bench_in','r2r/pubsub/bench/input')
        transport.declare_publisher('bench_out','r2r/pubsub/bench/output')
        (root/'ready').touch()
        while not stop.is_set():
            raw=transport.read('bench_in',100)
            if raw is not None:transport.publish('bench_out',raw)
        provider_thread.join();transport.close();return
    import rclpy
    from rclpy.node import Node
    from rclpy.executors import MultiThreadedExecutor
    from rclpy.callback_groups import ReentrantCallbackGroup
    from rclpy.action import ActionServer
    from example_interfaces.srv import AddTwoInts
    from example_interfaces.action import Fibonacci
    from std_msgs.msg import String
    rclpy.init(args=[])
    group=ReentrantCallbackGroup()
    if options.role=='ros':
        node=Node('ros_benchmark_echo')
        node.create_service(AddTwoInts,'/bench/add',lambda request,response:AddTwoInts.Response(sum=request.a+request.b),callback_group=group)
        def execute(goal):goal.succeed();return Fibonacci.Result(sequence=[0,1])
        action=ActionServer(node,Fibonacci,'/bench/fibonacci',execute,callback_group=group)
        publisher=node.create_publisher(String,'/bench/ros_output',10)
        node.create_subscription(String,'/bench/ros_input',publisher.publish,10,raw=True)
    else:
        transport=open_transport(options.endpoint,True)
        config=dict(r2r=dict(root=str(ROOT)),rpc=dict(endpoint='bench_bridge'),
            services=[dict(ros='/bench/add',r2r='add',type='example_interfaces/srv/AddTwoInts')],
            actions=[dict(ros='/bench/fibonacci',r2r='fibonacci',type='example_interfaces/action/Fibonacci')],
            mappings=[dict(ros='/bench/ros_input',r2r='input' if options.role=='managed' else 'bench/input',type='std_msgs/msg/String',direction='r2r_to_ros',transport='managed' if options.role=='managed' else 'topic'),
                      dict(ros='/bench/ros_output',r2r='output' if options.role=='managed' else 'bench/output',type='std_msgs/msg/String',direction='ros_to_r2r',transport='managed' if options.role=='managed' else 'topic')])
        file=root/'config.json';file.write_text(json.dumps(config))
        from rclpy.parameter import Parameter
        # BridgeNode reads node parameters during construction.
        rclpy.shutdown();rclpy.init(args=['--ros-args','-p','config:='+str(file),'-p','stats_period_s:=0.0'])
        from ros2_r2r_bridge.node import BridgeNode
        node=BridgeNode()
    if options.role == 'ros':
        executor = MultiThreadedExecutor(num_threads=options.ros_threads)
    else:
        from ros2_r2r_bridge.node import create_executor
        executor = create_executor(options.bridge_threads or node.get_parameter('executor_threads').value)
    executor.add_node(node)
    (root/'ready').touch()
    try:
        while not stop.is_set():executor.spin_once(timeout_sec=.05)
    finally:
        executor.shutdown(timeout_sec=5)
        if options.role!='ros':node.shutdown()
        else:action.destroy()
        node.destroy_node();rclpy.shutdown()


def counters(pids):
    cpu=0.;rss=0
    for pid in pids:
        stat=Path('/proc/%d/stat'%pid).read_text().split(') ',1)[1].split()
        cpu+=(int(stat[11])+int(stat[12]))/os.sysconf('SC_CLK_TCK')
        rss+=int(Path('/proc/%d/statm'%pid).read_text().split()[1])*os.sysconf('SC_PAGE_SIZE')
    return cpu,rss


def measure(function,count,warmup,pids):
    for i in range(warmup):function(i)
    if PROFILE: PROFILE.values.clear()
    before,_=counters(pids);start=time.perf_counter();latencies=[]
    for i in range(count):
        stamp=time.perf_counter_ns();function(i);latencies.append((time.perf_counter_ns()-stamp)/1000)
    elapsed=time.perf_counter()-start;cpu,rss=counters(pids)
    values=sorted(latencies)
    result = dict(samples=count,warmup=warmup,p50_us=statistics.median(values),p95_us=values[int((count-1)*.95)],
                p99_us=values[int((count-1)*.99)],roundtrips_per_s=count/elapsed,
                aggregate_cpu_core_percent=(cpu-before)/elapsed*100,aggregate_rss_mib=rss/1048576,
                processes=len(pids),failures=0,elapsed_s=elapsed,
                mean_us=statistics.mean(values),min_us=min(values),max_us=max(values))
    if RAW_SAMPLES: result['latencies_us'] = latencies
    if PROFILE: result['stages'] = PROFILE.summary()
    return result


def benchmark(options):
    import rclpy
    from rclpy.node import Node
    from rclpy.executors import SingleThreadedExecutor
    from rclpy.action import ActionClient
    from example_interfaces.srv import AddTwoInts
    from example_interfaces.action import Fibonacci
    from std_msgs.msg import String
    from rclpy.serialization import serialize_message,deserialize_message
    from r2r.ros import RosBridgeClient
    from ros2_r2r_bridge.convert import Converter
    from r2r.msg import default_registry
    from rclpy.utilities import get_rmw_implementation_identifier
    import platform
    output=dict(platform=os.uname().machine,kernel=platform.release(),python=platform.python_version(),
                bridge_executor_threads=options.bridge_threads or 'production default', ros_server_threads=options.ros_threads,
                ros_distro=os.getenv('ROS_DISTRO'),rmw=get_rmw_implementation_identifier(),
                scope='loopback, separate processes, sequential application-confirmed round trips; no Daemon scheduler',
                topic_qos='ROS reliable/volatile/keep_last(10); legacy R2R topic measured with explicit echo confirmation, not claimed DDS-QoS-equivalent',
                managed_topic_qos='reliable/volatile/keep_last(10), bounded bridge history, RPC reads',
                ros_executor_threads=options.ros_threads,python_switch_interval_s=sys.getswitchinterval(),
                source_head=subprocess.check_output(['git','-C',str(ROOT),'rev-parse','HEAD'],text=True).strip(),
                source_state='modified worktree',
                persistence='request ledgers in memory; disk durability excluded from these timings',cases={})
    rclpy.init(args=[]);node=Node('ros_r2r_benchmark_client');executor=SingleThreadedExecutor();executor.add_node(node)
    spinning=threading.Thread(target=executor.spin);spinning.start()
    def await_future(future):
        event=threading.Event();future.add_done_callback(lambda _:event.set())
        if not event.wait(5):raise TimeoutError('ROS response timed out')
        return future.result()
    with tempfile.TemporaryDirectory(prefix='r2r-ros-bench-') as temporary:
        root=Path(temporary);processes=[]
        with (root/'server.log').open('w+') as log:
            def start(role,endpoint=''):
                directory=root/(role+str(len(processes)));directory.mkdir()
                before=time.monotonic()
                process=subprocess.Popen([sys.executable,str(Path(__file__).resolve()),'--role',role,'--directory',str(directory),'--endpoint',endpoint],
                    stdout=log,stderr=subprocess.STDOUT,start_new_session=True,
                    env=dict(os.environ, R2R_BENCH_ROS_THREADS=str(options.ros_threads),
                             R2R_BENCH_BRIDGE_THREADS=str(options.bridge_threads or 0)))
                processes.append(process)
                wait(lambda:(directory/'ready').exists() or process.poll() is not None)
                if process.poll() is not None:raise RuntimeError('benchmark server failed')
                return process,time.monotonic()-before
            def stop(process):
                if process.poll() is None:
                    os.killpg(process.pid,signal.SIGTERM)
                    try:process.wait(timeout=8)
                    except subprocess.TimeoutExpired:os.killpg(process.pid,signal.SIGKILL);process.wait()
            try:
                ros,ros_startup=start('ros')
                client=node.create_client(AddTwoInts,'/bench/add');assert client.wait_for_service(timeout_sec=10)
                action_client=ActionClient(node,Fibonacci,'/bench/fibonacci');assert action_client.wait_for_server(timeout_sec=10)
                def service(i):assert await_future(client.call_async(AddTwoInts.Request(a=i,b=1))).sum==i+1
                def action(i):
                    with stage('ros_goal_accept'):
                        goal=await_future(action_client.send_goal_async(Fibonacci.Goal(order=2)))
                    with stage('ros_goal_result'):
                        result=await_future(goal.get_result_async())
                    assert result.status==4 and list(result.result.sequence)==[0,1]
                output['cases']['ros_service']=measure(service,options.samples,options.warmup,[os.getpid(),ros.pid])
                output['cases']['ros_action']=measure(action,options.samples,options.warmup,[os.getpid(),ros.pid])
                received=queue.Queue();subscription=node.create_subscription(String,'/bench/ros_output',received.put,10,raw=True)
                publisher=node.create_publisher(String,'/bench/ros_input',10)
                wait(lambda:publisher.get_subscription_count()>0)
                for size in options.payload_bytes:
                    raw=serialize_message(String(data='x'*size))
                    def exchange(i):
                        publisher.publish(raw)
                        reply = received.get(timeout=5)
                        with stage('client_convert_validate'):
                            assert deserialize_message(reply,String).data == 'x'*size
                    output['cases']['ros_topic_'+str(size)]=measure(exchange,options.samples,options.warmup,[os.getpid(),ros.pid])
                node.destroy_subscription(subscription);node.destroy_publisher(publisher)
                for role in options.roles:
                    with socket.socket() as sock:sock.bind(('127.0.0.1',0));endpoint='tcp/127.0.0.1:'+str(sock.getsockname()[1])
                    current,startup=start(role,endpoint)
                    transport=open_transport(endpoint,False)
                    gateway=RosBridgeClient('bench_native' if role=='r2r' else 'bench_bridge',transport=transport)
                    gateway.describe();time.sleep(.3)
                    pids=[os.getpid(),current.pid]+([ros.pid] if role!='r2r' else [])
                    if role!='managed':
                        def service(i):assert gateway.call_service('add',dict(a=i,b=1)).result()==dict(sum=i+1)
                        output['cases'][role+'_service']=measure(service,options.samples,options.warmup,pids)
                    if role in ('r2r','bridge'):
                        def action(i):assert gateway.send_goal('fibonacci',dict(order=2)).result()==dict(sequence=[0,1])
                        output['cases'][role+'_action']=measure(action,options.samples,options.warmup,pids)
                    if role=='managed':
                        writer=gateway.publisher('input');reader=gateway.subscriber('output');time.sleep(.3)
                    else:
                        transport.declare_subscriber('bench_response','r2r/pubsub/bench/output')
                        transport.declare_publisher('bench_request','r2r/pubsub/bench/input');time.sleep(.3)
                    for size in options.payload_bytes:
                        body='x'*size
                        if role=='managed':
                            def exchange(i):writer.publish(dict(data=body));assert reader.read(5)['message']['data']==body
                        else:
                            converter=Converter('std_msgs/msg/String',default_registry())
                            raw=converter.ros_to_r2r(serialize_message(String(data=body)))
                            def exchange(i):
                                assert transport.publish('bench_request',raw)
                                reply=transport.read('bench_response',5000)
                                # Topic bridges regenerate R2RM sequence/timestamp headers.
                                with stage('client_convert_validate'):
                                    assert reply is not None and deserialize_message(converter.r2r_to_ros(reply),String).data==body
                        output['cases'][role+'_topic_'+str(size)]=measure(exchange,options.samples,options.warmup,pids)
                    if role=='managed':writer.close();reader.close()
                    transport.close();stop(current)
                output['startup_ros_s']=ros_startup
                destination=Path(options.out);destination.parent.mkdir(parents=True,exist_ok=True);destination.write_text(json.dumps(output,indent=2))
                print(json.dumps(output,indent=2))
            except BaseException:
                log.flush();log.seek(0);print(log.read()[-14000:],file=sys.stderr);raise
            finally:
                for process in reversed(processes):stop(process)
                executor.shutdown(timeout_sec=5);spinning.join(timeout=5);node.destroy_node();rclpy.shutdown()


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--role',choices=['ros','r2r','bridge','managed'])
    parser.add_argument('--endpoint',default='');parser.add_argument('--directory');parser.add_argument('--samples',type=int,default=300)
    parser.add_argument('--profile',action='store_true');parser.add_argument('--raw-samples',action='store_true')
    parser.add_argument('--roles',nargs='+',choices=['r2r','bridge','managed'],default=['r2r','bridge','managed'])
    parser.add_argument('--ros-threads',type=int,default=int(os.getenv('R2R_BENCH_ROS_THREADS','4')))
    parser.add_argument('--bridge-threads',type=int,default=int(os.getenv('R2R_BENCH_BRIDGE_THREADS','0')))
    parser.add_argument('--warmup',type=int,default=30);parser.add_argument('--payload-bytes',type=int,nargs='+',default=[256,65536,1048576]);parser.add_argument('--out',default='ros-r2r-performance.json')
    args=parser.parse_args()
    if args.samples < 1 or args.warmup < 0 or args.ros_threads < 1 or args.bridge_threads < 0 or any(n < 1 for n in args.payload_bytes):
        parser.error('samples, ROS threads and payload sizes must be positive; warmup and bridge threads must be nonnegative')
    RAW_SAMPLES = args.raw_samples
    if args.profile and not args.role:
        PROFILE = Profile()
        import r2r_worker_zenoh
        PROFILE.transport(r2r_worker_zenoh)
    if args.role:server(args)
    else:benchmark(args)
