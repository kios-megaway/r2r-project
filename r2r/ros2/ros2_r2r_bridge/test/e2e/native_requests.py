#!/usr/bin/env python3
"""Exercise both SDK directions through a real Daemon and Native Worker."""
import argparse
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

ROOT=Path(__file__).resolve().parents[4]
HERE=Path(__file__).resolve().parent
ID='R2R.Test.RosRequests__tests'


def wait(check,timeout=20):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        value=check()
        if value:return value
        time.sleep(.02)
    raise TimeoutError('native compatibility condition timed out')


def port():
    with socket.socket() as connection:
        connection.bind(('127.0.0.1',0));return connection.getsockname()[1]


def probe(root):
    sys.path[:0]=[str(ROOT/'ros2/ros2_r2r_bridge'),str(ROOT/'r2r_core/python_runtime'),os.environ['R2R_BRIDGE_EXT_DIR']]
    import rclpy
    from rclpy.node import Node
    from rclpy.executors import MultiThreadedExecutor
    from rclpy.callback_groups import ReentrantCallbackGroup
    from rclpy.action import ActionClient,ActionServer,CancelResponse
    from rclpy.qos import QoSProfile,DurabilityPolicy
    from std_msgs.msg import String
    from example_interfaces.srv import AddTwoInts
    from example_interfaces.action import Fibonacci
    from ros2_r2r_bridge.node import BridgeNode
    from r2r.ros import RosBridgeClient
    import r2r_worker_zenoh as transport
    rclpy.init(args=['--ros-args','-p','config:='+str(root/'bridge.json'),'-p','stats_period_s:=0.0'])
    bridge=BridgeNode();node=Node('native_request_probe');group=ReentrantCallbackGroup()
    node.create_service(AddTwoInts,'/native_compat/add',lambda request,response:AddTwoInts.Response(sum=request.a+request.b),callback_group=group)
    def fibonacci(goal):
        sequence=[0,1]
        while len(sequence)<goal.request.order:
            if goal.is_cancel_requested:goal.canceled();return Fibonacci.Result(sequence=sequence)
            sequence.append(sum(sequence[-2:]));goal.publish_feedback(Fibonacci.Feedback(sequence=sequence));time.sleep(.01)
        goal.succeed();return Fibonacci.Result(sequence=sequence)
    action=ActionServer(node,Fibonacci,'/native_compat/fibonacci',fibonacci,callback_group=group,cancel_callback=lambda goal:CancelResponse.ACCEPT)
    publisher=node.create_publisher(String,'/native_compat/history',QoSProfile(depth=3,durability=DurabilityPolicy.TRANSIENT_LOCAL))
    timer=node.create_timer(.1,lambda:publisher.publish(String(data='history')))
    outgoing=[];node.create_subscription(String,'/native_compat/out',lambda message:outgoing.append(message.data),10)
    executor=MultiThreadedExecutor(num_threads=8);executor.add_node(bridge);executor.add_node(node)
    spin=threading.Thread(target=executor.spin);spin.start()
    try:
        wait(lambda:bridge.gateway.entries['service','add']['client'].service_is_ready())
        wait(lambda:bridge.gateway.entries['action','fibonacci']['client'].server_is_ready())
        (root/'probe_ready').touch()
        provider=RosBridgeClient('native_provider',transport=transport,timeout_ms=200)
        def ready():
            try:return provider.describe()
            except Exception:return None
        wait(ready)
        client=node.create_client(AddTwoInts,'/native_compat/native_add',callback_group=group)
        assert client.wait_for_service(timeout_sec=3)
        value=client.call_async(AddTwoInts.Request(a=12,b=30));wait(value.done);assert value.result().sum==42
        client_action=ActionClient(node,Fibonacci,'/native_compat/native_fibonacci',callback_group=group)
        assert client_action.wait_for_server(timeout_sec=3)
        feedback=[]
        future=client_action.send_goal_async(Fibonacci.Goal(order=12),feedback_callback=lambda value:feedback.append(value.feedback.sequence))
        wait(future.done);goal=future.result();completion=goal.get_result_async();wait(completion.done)
        assert completion.result().status==4 and completion.result().result.sequence[-1]==89 and feedback
        future=client_action.send_goal_async(Fibonacci.Goal(order=100));wait(future.done);goal=future.result();time.sleep(.03)
        cancellation=goal.cancel_goal_async();wait(cancellation.done);assert cancellation.result().goals_canceling
        completion=goal.get_result_async();wait(completion.done);assert completion.result().status==5
        wait(lambda:'native' in outgoing)
        (root/'probe_passed').write_text(json.dumps(dict(service=True,action=True,feedback=True,cancel=True,topic=True)))
        wait(lambda:(root/'finish').exists())
    finally:
        executor.shutdown(timeout_sec=5);spin.join(timeout=5);bridge.shutdown()
        action.destroy();node.destroy_node();bridge.destroy_node();rclpy.shutdown()


def run(build,ros_setup,domain):
    sys.path.insert(0,str(ROOT/'python_sdk'))
    from r2r import DaemonClient,SessionClient,TaskClient
    with tempfile.TemporaryDirectory(prefix='r2r-native-ros-') as temporary:
        root=Path(temporary);package=root/'cpp/R2R_Test_RosRequests__tests';(package/'lib').mkdir(parents=True)
        spec=dict(id=ID,lang='cpp',author='tests',version='1.0.0',summary='ROS compatibility',args=[],inputs=[],outputs=[],waits=[],emits=[])
        (package/'r2r_package.yaml').write_text(json.dumps(spec))
        (package/'native-build.json').write_text(json.dumps(dict(id=ID,sdk_abi=1,system='Linux',architecture=os.uname().machine)))
        subprocess.run(['/usr/bin/g++','-std=c++17','-shared','-fPIC','-pthread','-DR2R_PRIMITIVE_ID="'+ID+'"','-I'+str(ROOT/'cpp_sdk/include'),
                         str(HERE/'native_request_fixture.cpp'),'-o',str(package/'lib/primitive.so')],check=True)
        endpoint='tcp/127.0.0.1:'+str(port())
        (root/'manifest.json').write_text(json.dumps(dict(uuid='ros_native_'+root.name,morphology=dict(type='Generic'),capabilities=[dict(id=ID,
            implementations=[dict(name='default',profiles=[dict(name='default',quality=1,costs=dict(latency=.01,energy=0,compute=.01))])])])))
        (root/'tasks.json').write_text('{"tasks":[]}')
        (root/'node.json').write_text(json.dumps(dict(node=dict(manifest_path='manifest.json',log_level='info'),
            network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',listen_port=int(endpoint.rsplit(':',1)[1])),visualization=dict(port=port())),
            tasks=dict(config_path='tasks.json',journal_dir=str(root/'sessions')),
            extensions=dict(cpp_primitive_dir=str(root/'cpp'),worker_pool_size=2,worker_pool_min=2,worker_pool_max=2),
            collaboration=dict(bidding_window_ms=20,silent_threshold=0,safety=dict(min_battery_soc=0)),
            security=dict(local_auth=False),time_sync=dict(enabled=False),daemon=dict(socket_path=str(root/'daemon.sock')))))
        (root/'bridge.json').write_text(json.dumps(dict(r2r=dict(root=str(ROOT),connect=[endpoint]),rpc=dict(endpoint='native_compat'),
            services=[dict(ros='/native_compat/add',r2r='add',type='example_interfaces/srv/AddTwoInts'),
                      dict(ros='/native_compat/native_add',r2r='native_add',type='example_interfaces/srv/AddTwoInts',direction='ros_to_r2r',provider='native_provider')],
            actions=[dict(ros='/native_compat/fibonacci',r2r='fibonacci',type='example_interfaces/action/Fibonacci'),
                     dict(ros='/native_compat/native_fibonacci',r2r='native_fibonacci',type='example_interfaces/action/Fibonacci',direction='ros_to_r2r',provider='native_provider')],
            mappings=[dict(ros='/native_compat/history',r2r='history',type='std_msgs/msg/String',direction='ros_to_r2r',transport='managed',qos=dict(depth=3,durability='transient_local')),
                      dict(ros='/native_compat/out',r2r='out',type='std_msgs/msg/String',direction='r2r_to_ros',transport='managed')],time=True)))
        env=dict(os.environ,LD_LIBRARY_PATH=str(build/'lib')+':'+os.environ.get('LD_LIBRARY_PATH',''),PYTHONHOME='/usr/local',
                 R2R_STATE_FILE=str(root/'state.json'),XDG_CONFIG_HOME=str(root/'config'),XDG_STATE_HOME=str(root/'state'),R2R_WEBSOCKET_HOST='127.0.0.1')
        for key in ('PYTHONPATH','R2R_DAEMON_TOKEN','R2R_WORKER_BIN'):env.pop(key,None)
        processes=[]
        with (root/'run.log').open('w+') as log:
            def start(args,environment):
                process=subprocess.Popen(args,env=environment,stdout=log,stderr=subprocess.STDOUT,start_new_session=True);processes.append(process);return process
            daemon=start([str(build/'bin/r2r_daemon'),str(root/'node.json')],env)
            try:
                api=DaemonClient(socket_path=str(root/'daemon.sock'),timeout=5)
                def ready():
                    assert daemon.poll() is None
                    try:return api.call('status').get('ready')
                    except OSError:return False
                wait(ready)
                ros_env=dict(os.environ,R2R_BRIDGE_EXT_DIR=str(build/'bridge'),ROS_DOMAIN_ID=str(domain),LD_LIBRARY_PATH=env['LD_LIBRARY_PATH'])
                ros_env.pop('PYTHONHOME',None)
                ros=start(['bash','-c','source "$1" && exec /usr/bin/python3 "$2" --probe "$3"','native-ros',str(ros_setup),str(Path(__file__).resolve()),str(root)],ros_env)
                wait(lambda:(root/'probe_ready').exists() or ros.poll() is not None);assert ros.poll() is None
                tasks=TaskClient(socket_path=str(root/'daemon.sock'));sessions=SessionClient(socket_path=str(root/'daemon.sock'))
                tasks.register(dict(id='native_provider',steps=[dict(step_id='provider',action=ID,background=True,params=dict(mode='provider',ledger=str(root/'native-ledger.json')))]))
                provider_session=tasks.run('native_provider')['session_id']
                tasks.register(dict(id='native_client',steps=[dict(step_id='client',action=ID)]))
                client_session=tasks.run('native_client')['session_id']
                report=sessions.wait(client_session,timeout=20)
                assert report['summary']['status']=='COMPLETED',report
                wait(lambda:(root/'probe_passed').exists() or ros.poll() is not None);assert (root/'probe_passed').exists()
                (root/'finish').touch();assert ros.wait(timeout=10)==0
                sessions.cancel(provider_session)
                saved=json.loads((root/'native-ledger.json').read_text())
                assert any(record['state']=='SUCCEEDED' and record.get('result',{}).get('sum')==42 for record in saved.values())
                assert any(record['state']=='CANCELED' for record in saved.values())
                assert (root/'native-ledger.json').stat().st_mode & 0o777 == 0o600
                print(json.dumps(dict(native_client=True,ros_to_native=json.loads((root/'probe_passed').read_text())),indent=2))
            except BaseException:
                log.flush();log.seek(0);print(log.read()[-20000:],file=sys.stderr);raise
            finally:
                for process in reversed(processes):
                    if process.poll() is None:
                        os.killpg(process.pid,signal.SIGTERM)
                        try:process.wait(timeout=8)
                        except subprocess.TimeoutExpired:os.killpg(process.pid,signal.SIGKILL);process.wait()


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--build',type=Path,default=ROOT/'build-e2e');parser.add_argument('--ros-setup',type=Path,default=Path('/opt/ros/humble/setup.bash'));parser.add_argument('--domain',type=int,default=175);parser.add_argument('--probe',type=Path)
    args=parser.parse_args()
    if args.probe:probe(args.probe)
    else:run(args.build.resolve(),args.ros_setup,args.domain)
