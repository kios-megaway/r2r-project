#!/usr/bin/env python3
"""Python counterpart of cpp/communication_benchmark.cpp, using public APIs."""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import queue
import signal
import threading
import time

stopping = threading.Event()


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def payload(sequence, size):
    return f'{sequence:016x}' + 'x' * (size - 16)


def validate(data, size):
    require(isinstance(data, str) and len(data) == size, 'Payload size mismatch')
    require(all(c in '0123456789abcdef' for c in data[:16]), 'Invalid sequence')
    require(data[16:].count('x') == size - 16, 'Full payload content mismatch')
    return int(data[:16], 16)


class R2R:
    def __init__(self, args, worker=False):
        self.worker = worker
        import r2r_worker_zenoh as transport
        import r2r_worker_stream as streams
        from r2r.ros import RosBridgeClient, RosProvider
        self.transport, self.streams, self.args = transport, streams, args
        config = dict(mode='peer' if args.role == 'server' else 'client',
                      scouting=dict(multicast=dict(enabled=False), gossip=dict(enabled=False), delay=0))
        config['listen' if args.role == 'server' else 'connect'] = dict(endpoints=[args.endpoint])
        if not worker:
            transport.open(json.dumps(config))
        self.subscriptions, self.workers, self.provider = [], [], None
        self.incoming = queue.Queue(maxsize=32)
        self.rpc = None
        if args.case == 'topic':
            streams.advertise(args.prefix + ('/out' if args.role == 'server' else '/in'),
                              args.topic_congestion)
            self.registry = streams.SubscriptionRegistry()
            if args.role == 'server':
                self.topic_progress = dict(received=0, echoed=0, last_received=None, last_echoed=None)
                diagnostics = 'R2R_BENCHMARK_DIAGNOSTICS' in os.environ
                def echo(message):
                    if diagnostics:
                        self.topic_progress['received'] += 1
                        self.topic_progress['last_received'] = validate(message.data, args.bytes)
                    require(streams.publish(args.prefix + '/out', message, 'std_msgs/msg/String'),
                            'R2R echo publication failed')
                    if diagnostics:
                        self.topic_progress['echoed'] += 1
                        self.topic_progress['last_echoed'] = self.topic_progress['last_received']
                self.registry.subscribe(args.prefix + '/in', echo, 'std_msgs/msg/String')
            else:
                self.registry.subscribe(args.prefix + '/out', self.incoming.put_nowait, 'std_msgs/msg/String')
                end = time.monotonic() + 15
                while time.monotonic() < end:
                    self.send_topic(2**64 - 1)
                    try:
                        require(validate(self.incoming.get(timeout=.1).data, args.bytes) == 2**64 - 1,
                                'Readiness echo mismatch')
                        break
                    except queue.Empty:
                        continue
                else:
                    raise TimeoutError('R2R subscription readiness timeout')
        elif args.role == 'server':
            self.provider = RosProvider(endpoint=args.prefix, max_pending=32, cancelled=stopping.is_set)
            if args.case == 'service':
                self.provider.service('echo', 'r2r_benchmark_interfaces/srv/Echo', lambda request, ctx: ctx.result(request))
            else:
                self.provider.action('run', 'r2r_benchmark_interfaces/action/Run', self.action)
            self.provider.start()
            for _ in range(args.window):
                thread = threading.Thread(target=self.work, daemon=True)
                thread.start()
                self.workers.append(thread)
        else:
            self.rpc = RosBridgeClient(args.prefix, timeout_ms=15000, session_id=args.prefix, step_id='client')
            self.rpc.describe()

    def work(self):
        while not stopping.is_set():
            self.provider.process_one(.05)

    @staticmethod
    def action(request, ctx):
        sequence, count = request['sequence'], 0
        def feedback():
            nonlocal count
            count += 1
            ctx.feedback(dict(sequence=sequence, progress=count))
        if request['until_cancel']:
            time.sleep(.005)
            feedback()
            deadline = time.monotonic() + 10
            while not ctx.cancelled() and not stopping.is_set() and time.monotonic() < deadline:
                time.sleep(.001)
            if ctx.cancelled():
                return ctx.canceled(dict(sequence=sequence, feedback_count=count))
            return ctx.abort(dict(sequence=sequence, feedback_count=count), 'Cancel not received')
        for _ in range(request['feedback_count']):
            time.sleep(request['duration_ms'] / max(1, request['feedback_count']) / 1000)
            feedback()
        return ctx.result(dict(sequence=sequence, feedback_count=count))

    def send_topic(self, sequence):
        require(self.streams.publish(self.args.prefix + '/in', dict(data=payload(sequence, self.args.bytes)),
                                     'std_msgs/msg/String'), 'R2R publication failed')

    def receive_topic(self):
        try:
            message = self.incoming.get(timeout=15)
        except queue.Empty as error:
            raise TimeoutError('R2R topic timeout; transport=' + json.dumps(dict(
                stats=self.transport.get_stats(), queues=self.transport.input_queue_stats()))) from error
        return validate(message.data, self.args.bytes)

    def call(self, sequence):
        a = self.args
        if a.case == 'service':
            result = self.rpc.call_service('echo', dict(sequence=sequence, data=payload(sequence, a.bytes))).result(15)
            require(result['sequence'] == sequence and validate(result['data'], a.bytes) == sequence,
                    'Service result mismatch')
            return
        feedback, cancel = a.case == 'action_feedback', a.case == 'action_cancel'
        goal = self.rpc.send_goal('run', dict(sequence=sequence, duration_ms=12 if feedback else 0,
                                            feedback_count=3 if feedback else 0, until_cancel=cancel))
        if cancel:
            deadline = time.monotonic() + 10
            while not goal.feedback()['feedback']:
                require(time.monotonic() < deadline, 'Action did not start')
                time.sleep(.001)
            require(goal.cancel()['accepted'], 'Cancellation rejected')
        state = goal.wait(15)
        require(state['state'] == ('CANCELED' if cancel else 'SUCCEEDED'), 'Action terminal mismatch')
        require(state['result']['sequence'] == sequence, 'Action result sequence mismatch')
        expected = 3 if feedback else 1 if cancel else 0
        updates = goal.feedback()['feedback'] if expected else []
        require(len(updates) == expected, 'Feedback count mismatch')
        for i, item in enumerate(updates, 1):
            require(item['data'] == dict(sequence=sequence, progress=i), 'Feedback data mismatch')
        require(state['result']['feedback_count'] == expected, 'Feedback result mismatch')

    def details(self):
        return dict(implementation='R2R public Python SDK + production Worker bridge',
                    rpc_transport=self.transport.rpc_transport_stats(),
                    rpc_encoding=self.rpc._encoding if self.rpc else None,
                    topic_encoding='Python SDK typed R2RM/CDR; automatic native flat-schema encode/decode', ledger='in memory; default bounded retention')

    def close(self):
        if self.args.case == 'topic' and self.args.role == 'server' and 'R2R_BENCHMARK_DIAGNOSTICS' in os.environ:
            print('TOPIC_SERVER ' + json.dumps(dict(**self.topic_progress,
                stats=self.transport.get_stats(), queues=self.transport.input_queue_stats())), flush=True)
        stopping.set()
        if self.args.case == 'topic':
            self.registry.stop_all()
        for thread in self.workers:
            thread.join(timeout=16)
            require(not thread.is_alive(), 'Business worker failed to stop')
        if self.provider:
            self.provider.close()
        if not self.worker:
            self.transport.close()


class ROS:
    def __init__(self, args):
        import rclpy
        from rclpy.action import ActionClient, ActionServer, CancelResponse, GoalResponse
        from rclpy.callback_groups import ReentrantCallbackGroup
        from rclpy.executors import SingleThreadedExecutor, MultiThreadedExecutor
        from rclpy.qos import QoSProfile, ReliabilityPolicy, DurabilityPolicy
        from std_msgs.msg import String
        from r2r_benchmark_interfaces.srv import Echo
        from r2r_benchmark_interfaces.action import Run
        self.args, self.rclpy, self.String, self.Echo, self.Run = args, rclpy, String, Echo, Run
        from rclpy.signals import SignalHandlerOptions
        rclpy.init(signal_handler_options=SignalHandlerOptions.NO)
        self.node = rclpy.create_node('python_' + args.prefix + '_' + args.role)
        self.group = ReentrantCallbackGroup()
        self.executor = (SingleThreadedExecutor() if args.threads == 1 else MultiThreadedExecutor(num_threads=args.threads))
        self.executor.add_node(self.node)
        self.incoming = queue.Queue(maxsize=32)
        self.action_server = None
        qos = QoSProfile(depth=10, reliability=ReliabilityPolicy.RELIABLE, durability=DurabilityPolicy.VOLATILE)
        root = '/' + args.prefix
        if args.case == 'topic':
            self.publisher = self.node.create_publisher(String, root + ('/out' if args.role == 'server' else '/in'), qos)
            callback = self.publisher.publish if args.role == 'server' else self.incoming.put_nowait
            self.subscriber = self.node.create_subscription(String, root + ('/in' if args.role == 'server' else '/out'),
                                                           callback, qos, callback_group=self.group)
        elif args.case == 'service':
            def echo(request, response):
                response.sequence, response.data = request.sequence, request.data
                return response
            if args.role == 'server':
                self.service = self.node.create_service(Echo, root + '/echo', echo, callback_group=self.group)
            else:
                self.service = self.node.create_client(Echo, root + '/echo', callback_group=self.group)
        elif args.role == 'server':
            self.action_server = ActionServer(self.node, Run, root + '/run', execute_callback=self.execute,
                goal_callback=lambda request: GoalResponse.ACCEPT, cancel_callback=lambda goal: CancelResponse.ACCEPT,
                handle_accepted_callback=self.accepted, callback_group=self.group)
        else:
            self.action_client = ActionClient(self.node, Run, root + '/run', callback_group=self.group)
        self.spin = threading.Thread(target=self.executor.spin, daemon=True)
        self.spin.start()
        if args.role == 'client':
            if args.case == 'topic':
                end = time.monotonic() + 15
                while self.publisher.get_subscription_count() < 1 or self.node.count_publishers(root + '/out') < 1:
                    require(time.monotonic() < end, 'ROS discovery timeout')
                    time.sleep(.01)
            elif args.case == 'service':
                require(self.service.wait_for_service(timeout_sec=15), 'ROS service unavailable')
            else:
                require(self.action_client.wait_for_server(timeout_sec=15), 'ROS action unavailable')

    def accepted(self, goal):
        goal.execute()

    async def execute(self, goal):
        request, count = goal.request, 0
        def feedback():
            nonlocal count
            count += 1
            goal.publish_feedback(self.Run.Feedback(sequence=request.sequence, progress=count))
        if request.until_cancel:
            return await self.execute_cancel(goal)
        for _ in range(request.feedback_count):
            await self.delay(request.duration_ms / max(1, request.feedback_count) / 1000)
            feedback()
        goal.succeed()
        return self.Run.Result(sequence=request.sequence, feedback_count=count)

    async def delay(self, seconds):
        from rclpy.task import Future
        future = Future(executor=self.executor)
        timer = self.node.create_timer(seconds, lambda: future.set_result(True) if not future.done() else None,
                                       callback_group=self.group)
        try:
            await future
        finally:
            self.node.destroy_timer(timer)

    async def execute_cancel(self, goal):
        await self.delay(.005)
        goal.publish_feedback(self.Run.Feedback(sequence=goal.request.sequence, progress=1))
        deadline = time.monotonic() + 10
        while not goal.is_cancel_requested and not stopping.is_set() and time.monotonic() < deadline:
            await self.delay(.001)
        require(goal.is_cancel_requested, 'Cancel not received')
        goal.canceled()
        return self.Run.Result(sequence=goal.request.sequence, feedback_count=1)

    @staticmethod
    def await_future(future, timeout=15):
        event = threading.Event()
        future.add_done_callback(lambda _: event.set())
        require(event.wait(timeout), 'ROS operation timeout')
        return future.result()

    def send_topic(self, sequence):
        self.publisher.publish(self.String(data=payload(sequence, self.args.bytes)))

    def receive_topic(self):
        return validate(self.incoming.get(timeout=15).data, self.args.bytes)

    def call(self, sequence):
        a = self.args
        if a.case == 'service':
            result = self.await_future(self.service.call_async(self.Echo.Request(sequence=sequence, data=payload(sequence, a.bytes))))
            require(result.sequence == sequence and validate(result.data, a.bytes) == sequence, 'ROS service mismatch')
            return
        feedback, cancel = a.case == 'action_feedback', a.case == 'action_cancel'
        updates, changed, complete = [], threading.Event(), threading.Event()
        expected = 3 if feedback else 1 if cancel else 0
        def update(item):
            updates.append(item.feedback)
            changed.set()
            if len(updates) >= expected:
                complete.set()
        goal = self.await_future(self.action_client.send_goal_async(self.Run.Goal(sequence=sequence,
            duration_ms=12 if feedback else 0, feedback_count=3 if feedback else 0, until_cancel=cancel), feedback_callback=update))
        require(goal.accepted, 'ROS goal rejected')
        # rclpy releases goal tracking when the result future completes.
        # Observe required feedback before requesting the terminal result.
        if feedback:
            require(complete.wait(15), 'ROS feedback missing')
        result_future = goal.get_result_async()
        if cancel:
            require(changed.wait(10), 'ROS action did not start')
            require(bool(self.await_future(goal.cancel_goal_async()).goals_canceling), 'ROS cancel rejected')
        result = self.await_future(result_future)
        from action_msgs.msg import GoalStatus
        require(result.status == (GoalStatus.STATUS_CANCELED if cancel else GoalStatus.STATUS_SUCCEEDED), 'ROS terminal mismatch')
        expected = 3 if feedback else 1 if cancel else 0
        require(result.result.sequence == sequence and result.result.feedback_count == expected, 'ROS action result mismatch')
        require(len(updates) == expected, 'ROS feedback count mismatch')
        require(all(item.sequence == sequence and item.progress == index for index, item in enumerate(updates, 1)),
                'ROS feedback data mismatch')

    def details(self):
        from rclpy.utilities import get_rmw_implementation_identifier
        return dict(implementation='rclpy', rmw=get_rmw_implementation_identifier(),
                    topic_qos='reliable/volatile/keep_last(10)')

    def close(self):
        self.executor.shutdown(timeout_sec=5)
        self.spin.join(timeout=5)
        if self.action_server:
            self.action_server.destroy()
        self.node.destroy_node()
        self.rclpy.shutdown()


def resources(peer):
    cpu, rss = 0, 0
    for pid in (os.getpid(), peer):
        if not pid:
            continue
        text = Path(f'/proc/{pid}/stat').read_text()
        fields = text[text.rfind(')')+2:].split()
        cpu += (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')
        rss += int(fields[21]) * os.sysconf('SC_PAGESIZE')
    return cpu, rss


def measure(client, a):
    for sequence in range(a.warmup):
        if a.case == 'topic':
            client.send_topic(sequence)
            require(client.receive_topic() == sequence, 'Warmup mismatch')
        else:
            client.call(sequence)
    events = [None] * a.samples
    before = resources(a.peer_pid)
    begin = time.perf_counter_ns()
    if a.case == 'topic':
        pending, sent, completed = {}, 0, 0
        def send():
            nonlocal sent
            sequence = a.warmup + sent
            sent += 1
            pending[sequence] = time.perf_counter_ns()
            client.send_topic(sequence)
        for _ in range(min(a.samples, a.window)):
            send()
        while completed < a.samples:
            try:
                sequence = client.receive_topic()
            except Exception as error:
                raise RuntimeError(f'{error}; pending={list(pending)}; sent={sent}; completed={completed}') from error
            require(sequence in pending, 'Duplicate, stale or unexpected Topic response')
            rtt = (time.perf_counter_ns() - pending.pop(sequence)) / 1000
            events[sequence-a.warmup] = dict(sequence=sequence, rtt_us=rtt)
            completed += 1
            if sent < a.samples:
                send()
    else:
        def invoke(index):
            sequence = a.warmup + index
            start = time.perf_counter_ns()
            client.call(sequence)
            events[index] = dict(sequence=sequence, rtt_us=(time.perf_counter_ns()-start)/1000)
        with concurrent.futures.ThreadPoolExecutor(max_workers=a.window) as pool:
            list(pool.map(invoke, range(a.samples)))
    elapsed = (time.perf_counter_ns() - begin) / 1e9
    after = resources(a.peer_pid)
    values = sorted(event['rtt_us'] for event in events)
    row = dict(backend=a.backend, language='python', host_encoding='auto' if a.backend == 'r2r' else 'n/a',
        topic_congestion=a.topic_congestion if a.backend == 'r2r' and a.case == 'topic' else 'n/a',
        case=a.case, payload_bytes=0 if a.case.startswith('action') else a.bytes,
        samples=a.samples, warmup=a.warmup, window=a.window, executor_threads=a.threads, business_workers=a.window,
        p50_us=values[int((len(values)-1)*.5)], p95_us=values[int((len(values)-1)*.95)], p99_us=values[int((len(values)-1)*.99)],
        min_us=values[0], max_us=values[-1], mean_us=sum(values)/len(values), completions_per_s=a.samples/elapsed,
        elapsed_s=elapsed, aggregate_cpu_core_percent=(after[0]-before[0])/elapsed*100,
        aggregate_rss_before_mib=before[1]/1048576, aggregate_rss_after_mib=after[1]/1048576,
        failures=0, events=events, path=client.details(),
        semantics=dict(latency='application-confirmed full RTT; payload construction and complete validation included',
            topic_qos_equivalent=False, security=False, disk_persistence=False, daemon_task_dispatch=False,
            action_feedback='12ms work, 3 validated updates', action_cancel='5ms startup, first feedback, cancel, terminal CANCELED'))
    if a.case in ('topic', 'service'):
        row['confirmed_payload_mib_s'] = a.samples * a.bytes / elapsed / 1048576
    return row


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('backend', 'role', 'case', 'prefix', 'endpoint', 'ready', 'out'):
        p.add_argument('--'+name, default='')
    p.add_argument('--host-encoding', choices=['auto'], default='auto')
    p.add_argument('--topic-congestion', choices=['drop', 'block'], default='block')
    for name, default in [('bytes',256), ('samples',300), ('warmup',30), ('window',1), ('threads',1), ('peer-pid',0)]:
        p.add_argument('--'+name, type=int, default=default)
    a = p.parse_args()
    require(a.backend in ('r2r','ros') and a.role in ('client','server'), 'Invalid backend/role')
    require(a.case in ('topic','service','action_short','action_feedback','action_cancel'), 'Invalid case')
    signal.signal(signal.SIGTERM, lambda *_: stopping.set())
    signal.signal(signal.SIGINT, lambda *_: stopping.set())
    client = R2R(a) if a.backend == 'r2r' else ROS(a)
    try:
        if a.role == 'server':
            Path(a.ready).write_text('ready\n')
            stopping.wait()
        else:
            result = measure(client, a)
            Path(a.out).write_text(json.dumps(result, indent=2)+'\n')
            print(json.dumps({key:result[key] for key in ('backend','language','case','p50_us','completions_per_s')}), flush=True)
    finally:
        client.close()


if __name__ == '__main__':
    main()
