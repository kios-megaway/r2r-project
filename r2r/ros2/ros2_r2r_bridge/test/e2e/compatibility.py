#!/usr/bin/env python3
"""Real Humble/Jazzy Service, Action, QoS, ROS clock and TF integration.

Run with the ROS environment sourced and R2R_BRIDGE_EXT_DIR pointing to a build.
All resources are private to this process and its selected ROS_DOMAIN_ID.
"""
import json
import os
from pathlib import Path
import tempfile
import threading
import time
import uuid

ROOT=Path(__file__).resolve().parents[4]


def wait(check,timeout=5):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        result=check()
        if result:return result
        time.sleep(.01)
    raise TimeoutError('integration condition timed out')


def main():
    import sys
    sys.path[:0]=[str(ROOT/'r2r_core/python_runtime'),str(ROOT/'ros2/ros2_r2r_bridge'),os.environ['R2R_BRIDGE_EXT_DIR']]
    import rclpy
    from rclpy.node import Node
    from rclpy.executors import MultiThreadedExecutor
    from rclpy.callback_groups import ReentrantCallbackGroup
    from rclpy.action import ActionClient,ActionServer,CancelResponse,GoalResponse
    from rclpy.qos import QoSProfile,DurabilityPolicy
    from example_interfaces.srv import AddTwoInts
    from example_interfaces.action import Fibonacci
    from std_msgs.msg import String
    from rosgraph_msgs.msg import Clock
    from geometry_msgs.msg import TransformStamped
    from tf2_ros import StaticTransformBroadcaster
    from r2r.ros import RosBridgeClient,RosProvider,RosError
    from r2r.ros_contracts import QoS,transform_point
    from ros2_r2r_bridge.node import BridgeNode
    import r2r_worker_zenoh as zenoh
    with tempfile.TemporaryDirectory(prefix='r2r-ros-compat-') as temporary:
        path=Path(temporary)
        config=dict(r2r=dict(root=str(ROOT)),rpc=dict(endpoint='compat',ledger=str(path/'bridge.sqlite')),
            services=[dict(ros='/compat/add',r2r='add',type='example_interfaces/srv/AddTwoInts',qos=dict(depth=4)),
                      dict(ros='/compat/r2r_add',r2r='provider_add',type='example_interfaces/srv/AddTwoInts',direction='ros_to_r2r',provider='compat_provider',qos=dict(depth=4))],
            actions=[dict(ros='/compat/fibonacci',r2r='fibonacci',type='example_interfaces/action/Fibonacci',qos=dict(feedback=dict(reliability='best_effort',depth=4))),
                     dict(ros='/compat/r2r_fibonacci',r2r='provider_fibonacci',type='example_interfaces/action/Fibonacci',direction='ros_to_r2r',provider='compat_provider',qos=dict(status=dict(durability='transient_local',depth=1)))],
            mappings=[dict(ros='/compat/history',r2r='history',type='std_msgs/msg/String',direction='ros_to_r2r',transport='managed',
                           qos=dict(durability='transient_local',depth=3)),
                      dict(ros='/compat/out',r2r='out',type='std_msgs/msg/String',direction='r2r_to_ros',transport='managed',
                           qos=dict(liveliness='manual_by_topic',liveliness_lease_duration_ns=200000000))],
            time=dict(clock_id='simulation',use_sim_time=True),tf=True)
        file=path/'bridge.json';file.write_text(json.dumps(config))
        rclpy.init(args=['--ros-args','-p','config:='+str(file),'-p','stats_period_s:=0.0'])
        zenoh.open(json.dumps(dict(mode='peer',scouting=dict(multicast=dict(enabled=False),gossip=dict(enabled=False),delay=0))))
        bridge=BridgeNode()
        probe=Node('r2r_compat_probe')
        group=ReentrantCallbackGroup()
        calls=[]
        def add(request,response):
            if request.a == 999:
                time.sleep(.15)
            calls.append((request.a,request.b));response.sum=request.a+request.b;return response
        probe.create_service(AddTwoInts,'/compat/add',add,callback_group=group)
        def fibonacci(goal):
            sequence=[0,1]
            for _ in range(max(0,goal.request.order-2)):
                if goal.is_cancel_requested:
                    goal.canceled();return Fibonacci.Result(sequence=sequence)
                sequence.append(sequence[-1]+sequence[-2]);goal.publish_feedback(Fibonacci.Feedback(sequence=sequence));time.sleep(.01)
            goal.succeed();return Fibonacci.Result(sequence=sequence[:goal.request.order])
        server=ActionServer(probe,Fibonacci,'/compat/fibonacci',fibonacci,callback_group=group,
                            goal_callback=lambda goal:GoalResponse.REJECT if goal.order<0 else GoalResponse.ACCEPT,
                            cancel_callback=lambda goal:CancelResponse.ACCEPT)
        stop=threading.Event()
        provider=RosProvider(endpoint='compat_provider',transport=zenoh,cancelled=stop.is_set)
        def provider_add(request, context):
            if request['a'] < 0:
                raise RuntimeError('intentional provider failure')
            return dict(sum=request['a']+request['b'])
        provider.service('provider_add','example_interfaces/srv/AddTwoInts',provider_add)
        def provider_fibonacci(goal,context):
            sequence=[0,1]
            for _ in range(max(0,goal['order']-2)):
                if context.cancelled():return context.canceled(dict(sequence=sequence))
                sequence.append(sequence[-1]+sequence[-2]);context.feedback(dict(sequence=list(sequence)));time.sleep(.01)
            return dict(sequence=sequence[:goal['order']])
        provider.action('provider_fibonacci','example_interfaces/action/Fibonacci',provider_fibonacci)
        provider_thread=threading.Thread(target=provider.serve);provider_thread.start()
        from rclpy.executors import SingleThreadedExecutor
        executor = (MultiThreadedExecutor(num_threads=8) if os.getenv('R2R_TEST_MULTI_EXECUTOR')
                    else SingleThreadedExecutor())
        executor.add_node(bridge)
        # Mock robot handlers deliberately sleep; they belong to a separate
        # executor, as the separate ROS server process does in deployment.
        probe_executor = MultiThreadedExecutor(num_threads=4)
        probe_executor.add_node(probe)
        probe_spin = threading.Thread(target=probe_executor.spin)
        probe_spin.start()
        spin=threading.Thread(target=executor.spin);spin.start()
        client=RosBridgeClient('compat',transport=zenoh,timeout_ms=2000)
        results={}
        try:
            wait(lambda:bridge.gateway.entries['service','add']['client'].service_is_ready())
            wait(lambda:bridge.gateway.entries['action','fibonacci']['client'].server_is_ready())
            request=client.call_service('add',dict(a=12,b=30))
            assert request.result()==dict(sum=42)
            assert client.call_service('add',dict(a=12,b=30),request_id=request.request_id).result()==dict(sum=42)
            assert calls==[(12,30)]
            try:client.call_service('add',dict(a=1,b=2),request_id=request.request_id)
            except RosError as error:assert error.code=='REQUEST_CONFLICT'
            else:raise AssertionError('conflicting request accepted')
            entry=bridge.gateway.entries['service','add']['spec']
            entry['timeout_ms']=30
            delayed=client.call_service('add',dict(a=999,b=1))
            wait(lambda:delayed.status()['state']=='UNKNOWN')
            wait(lambda:delayed.status()['state']=='SUCCEEDED')
            assert delayed.status()['reconciled'] and delayed.result()==dict(sum=1000)
            entry['timeout_ms']=30000
            results['timeout_and_late_result_reconciliation']=True
            results['r2r_to_ros_service']=True
            action=client.send_goal('fibonacci',dict(order=12));assert action.result()['sequence'][-1]==89
            assert action.feedback()['feedback']
            rejected=client.send_goal('fibonacci',dict(order=-1));assert rejected.wait()['state']=='REJECTED'
            cancel=client.send_goal('fibonacci',dict(order=100))
            wait(lambda:cancel.status()['state']=='EXECUTING');cancel.cancel()
            assert cancel.wait()['state']=='CANCELED'
            assert cancel.status()['cancel_accepted']
            results['r2r_to_ros_action_feedback_cancel_reject']=True
            ros_service=probe.create_client(AddTwoInts,'/compat/r2r_add',callback_group=group)
            assert ros_service.wait_for_service(timeout_sec=3)
            service_future=ros_service.call_async(AddTwoInts.Request(a=20,b=22));wait(service_future.done)
            assert service_future.result().sum==42
            failed_future=ros_service.call_async(AddTwoInts.Request(a=-1,b=0))
            time.sleep(.15)
            assert not failed_future.done()
            retry_future=ros_service.call_async(AddTwoInts.Request(a=21,b=21));wait(retry_future.done)
            assert retry_future.result().sum==42 and spin.is_alive()
            ros_service.remove_pending_request(failed_future)
            results['failed_service_no_fabricated_response_executor_survives']=True
            results['ros_to_r2r_service']=True
            ros_action=ActionClient(probe,Fibonacci,'/compat/r2r_fibonacci',callback_group=group)
            assert ros_action.wait_for_server(timeout_sec=3)
            feedback=[]
            accepted=ros_action.send_goal_async(Fibonacci.Goal(order=12),feedback_callback=lambda value:feedback.append(value.feedback.sequence))
            wait(accepted.done);goal=accepted.result();assert goal.accepted
            completion=goal.get_result_async();wait(completion.done)
            assert completion.result().status==4 and completion.result().result.sequence[-1]==89 and feedback
            accepted=ros_action.send_goal_async(Fibonacci.Goal(order=100));wait(accepted.done);goal=accepted.result()
            time.sleep(.05);cancellation=goal.cancel_goal_async();wait(cancellation.done)
            assert cancellation.result().goals_canceling
            completion=goal.get_result_async();wait(completion.done);assert completion.result().status==5
            early=ros_action.send_goal_async(Fibonacci.Goal(order=100));wait(early.done)
            early_goal=early.result();early_cancel=early_goal.cancel_goal_async();wait(early_cancel.done)
            assert early_cancel.result().goals_canceling
            early_result=early_goal.get_result_async();wait(early_result.done)
            assert early_result.result().status==5
            results['ros_to_r2r_action_early_cancel']=True
            results['ros_to_r2r_action_feedback_cancel']=True
            qos=QoSProfile(depth=3,durability=DurabilityPolicy.TRANSIENT_LOCAL)
            publisher=probe.create_publisher(String,'/compat/history',qos)
            wait(lambda:publisher.get_subscription_count()>0)
            for i in range(3):publisher.publish(String(data=str(i)));time.sleep(.02)
            wait(lambda:bridge.gateway.topics['history'].history.status()['retained']==3)
            with client.subscriber('history',qos=QoS(depth=3,durability='transient_local')) as reader:
                assert [reader.read()['message']['data'] for _ in range(3)]==['0','1','2']
            with client.subscriber('history') as reader:assert reader.read(.03) is None
            results['managed_transient_history_volatile_join']=True
            received=[]
            probe.create_subscription(String,'/compat/out',lambda message:received.append(message.data),10)
            writer=client.publisher('out',qos=QoS(liveliness='manual_by_topic',liveliness_lease_duration_ns=200000000))
            time.sleep(.05);writer.publish(dict(data='from R2R'));wait(lambda:received)
            assert received==['from R2R']
            wait(lambda:client.call('topic_status',topic='out')['ros_events'].get('liveliness_lost',0)>0)
            results['managed_write_liveliness']=True
            clock_pub=probe.create_publisher(Clock,'/clock',10)
            wait(lambda:clock_pub.get_subscription_count()>0)
            clock=Clock();clock.clock.sec=10
            for _ in range(3):clock_pub.publish(clock);time.sleep(.01)
            wait(lambda:client.clock()['nanoseconds']==10_000_000_000)
            before=client.clock()
            broadcaster=StaticTransformBroadcaster(probe)
            transform=TransformStamped();transform.header.stamp=clock.clock;transform.header.frame_id='map';transform.child_frame_id='base'
            transform.transform.translation.x=2.;transform.transform.rotation.w=1.
            broadcaster.sendTransform(transform)
            def lookup():
                try:return client.lookup_transform('map','base',clock_id='simulation',epoch=before['epoch'])
                except RosError:return None
            tf=wait(lookup)
            assert transform_point(dict(x=1,y=0,z=0),tf)==dict(x=3.,y=0.,z=0.)
            clock.clock.sec=5
            for _ in range(3):clock_pub.publish(clock);time.sleep(.01)
            wait(lambda:client.clock()['nanoseconds']==5_000_000_000)
            assert client.clock()['epoch']>before['epoch']
            try:client.lookup_transform('map','base',clock_id='simulation',epoch=before['epoch'])
            except RosError as error:assert error.code=='CLOCK_MISMATCH'
            else:raise AssertionError('stale clock epoch accepted')
            results['simulation_time_tf_clock_jump']=True
            print(json.dumps(dict(passed=results),indent=2))
        finally:
            stop.set();provider_thread.join(timeout=5)
            executor.shutdown(timeout_sec=5);spin.join(timeout=5)
            probe_executor.shutdown(timeout_sec=5);probe_spin.join(timeout=5)
            bridge.shutdown()
            server.destroy();probe.destroy_node();bridge.destroy_node();rclpy.shutdown()


if __name__=='__main__':main()
