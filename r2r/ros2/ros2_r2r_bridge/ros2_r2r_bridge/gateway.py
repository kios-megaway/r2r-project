"""Bidirectional Service/Action gateway and managed topic RPC server."""
import concurrent.futures
import copy
import json
import threading
import time
import uuid

from r2r.ros import RosBridgeClient
from r2r.ros_protocol import result_wait_ms
from r2r.ros_contracts import interface_hash
from .ledger import Ledger, ProtocolError, TERMINAL, encode
from .spacetime import SpaceTime
from .topics import ManagedTopic

_NO_RESPONSE = object()


class Gateway:
    def __init__(self, node, zenoh, options, mappings):
        self.node, self.zenoh, self.options = node, zenoh, options
        rpc = options.get('rpc') or {}
        self.key = 'r2r/ros2/' + rpc.get('endpoint', 'default') + '/rpc'
        self.secret = rpc.get('secret_file', '')
        self.ledger = Ledger(rpc.get('ledger', ''), rpc.get('max_records', 4096),
                             rpc.get('retention_s', 3600), rpc.get('max_bytes', 64*1024*1024))
        self.rpc_key = self.key[:-3]+"instances/"+self.ledger.epoch+"/rpc"
        self.lock = threading.RLock()
        self.stopped = threading.Event()
        self.entries, self.goals, self.futures, self.providers = {}, {}, {}, {}
        self.reverse_cancels = set()
        self.topics = {}
        self.spacetime = None
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=8, thread_name_prefix='ROS bridge RPC')
        self.provider_pool = concurrent.futures.ThreadPoolExecutor(max_workers=16, thread_name_prefix='ROS provider')
        self.slots = threading.BoundedSemaphore(64)
        self.wait_slots = threading.BoundedSemaphore(4)
        self.background_slots = threading.BoundedSemaphore(64)
        self._started = False
        try:
            self.spacetime = SpaceTime(node, options)
            self._configure(options)
            for mapping in mappings:
                if mapping['transport'] == 'managed':
                    self.topics[mapping['r2r']] = ManagedTopic(node, mapping, self.spacetime)
            zenoh.declare_rpc(self.key, self.secret, 64)
            self._started = True
            zenoh.declare_rpc(self.rpc_key, self.secret, 64)
            self.receiver = [threading.Thread(target=self._receive, args=(key,), name='ROS bridge requests', daemon=True)
                             for key in (self.key, self.rpc_key)]
            for thread in self.receiver:
                thread.start()
            from rclpy.clock import Clock, ClockType
            self.timer = node.create_timer(.02, self._maintain, clock=Clock(clock_type=ClockType.STEADY_TIME))
        except BaseException:
            self.close()
            raise

    def _configure(self, options):
        from rclpy.action import ActionClient, ActionServer, GoalResponse, CancelResponse
        from rclpy.callback_groups import ReentrantCallbackGroup
        from rosidl_runtime_py.utilities import get_service, get_action
        from ament_index_python.packages import get_package_share_directory
        from .qos import request_qos
        group = ReentrantCallbackGroup()
        for kind in ('service', 'action'):
            for spec in options.get(kind+'s') or []:
                spec = dict(spec)
                type_class = (get_service if kind == 'service' else get_action)(spec['type'])
                source_hash = interface_hash(spec['type'])
                ros_hash = interface_hash(spec['type'], roots=[], share_dir_of=get_package_share_directory)
                if source_hash != ros_hash:
                    raise ValueError('ROS/R2R interface structure mismatch: ' + spec['type'])
                entry = dict(spec=spec, type=type_class, interface_hash=source_hash,
                             direction=spec.get('direction', 'r2r_to_ros'), goal_slots=threading.BoundedSemaphore(spec.get('max_pending',16)))
                self.entries[kind, spec['r2r']] = entry
                qos_options = request_qos(kind, spec, 'client' if entry['direction']=='r2r_to_ros' else 'server')
                if entry['direction'] == 'r2r_to_ros':
                    entry['client'] = (self.node.create_client(type_class, spec['ros'], callback_group=group, **qos_options)
                                       if kind == 'service' else ActionClient(self.node, type_class, spec['ros'], callback_group=group, **qos_options))
                elif kind == 'service':
                    async def serve(request, response, current=entry):
                        try:
                            result = await self._background(lambda: self._provider_call(current, 'service', request))
                            from rosidl_runtime_py.set_message import set_message_fields
                            set_message_fields(response, result)
                            return response
                        except Exception as error:
                            self.node.get_logger().error('R2R service returned no response: %s' % error)
                            return _NO_RESPONSE
                    service = self.node.create_service(type_class, spec['ros'], serve, callback_group=group, **qos_options)
                    send_response = service.send_response
                    def send(response, header, original=send_response):
                        if response is not _NO_RESPONSE:
                            return original(response, header)
                    service.send_response = send
                    entry['server'] = service
                else:
                    def goal_callback(goal, current=entry):
                        if current['goal_slots'].acquire(blocking=False):
                            return GoalResponse.ACCEPT
                        return GoalResponse.REJECT
                    async def cancel_callback(goal, current=entry):
                        ident = bytes(goal.goal_id.uuid).hex()
                        with self.lock:
                            self.reverse_cancels.add(ident)
                        try:
                            reply = await self._background(lambda: self._provider(current).call('cancel', request_id=ident))
                            return CancelResponse.ACCEPT if reply.get('accepted') else CancelResponse.REJECT
                        except Exception:
                            # Admission may still be in flight. The execute path
                            # forwards this cancellation after the provider accepts.
                            return CancelResponse.ACCEPT
                    async def execute(goal, current=entry):
                        from rosidl_runtime_py.set_message import set_message_fields
                        try:
                            result = await self._background(lambda: self._provider_call(current, 'action', goal.request, goal))
                            response = current['type'].Result()
                            set_message_fields(response, result['result'] or {})
                            state = result['state']
                            if state == 'SUCCEEDED':
                                goal.succeed()
                            elif state == 'CANCELED' and goal.is_cancel_requested:
                                goal.canceled()
                            else:
                                goal.abort()
                            return response
                        except Exception as error:
                            self.node.get_logger().error('R2R action failed: %s' % error)
                            goal.abort()
                            return current['type'].Result()
                        finally:
                            with self.lock:
                                self.reverse_cancels.discard(bytes(goal.goal_id.uuid).hex())
                            current['goal_slots'].release()
                    entry['server'] = ActionServer(self.node, type_class, spec['ros'], execute,
                                                   goal_callback=goal_callback, cancel_callback=cancel_callback,
                                                   callback_group=group, **qos_options)

    def _background(self, function):
        from rclpy.task import Future
        if not self.background_slots.acquire(blocking=False):
            raise RuntimeError("provider request capacity reached")
        future = Future(executor=self.node.executor)
        def run():
            try:
                value = function()
                future.set_result(value)
            except BaseException as error:
                future.set_exception(error)
            finally:
                self.background_slots.release()
        self.provider_pool.submit(run)
        return future

    def _provider(self, entry):
        endpoint = entry['spec']['provider']
        with self.lock:
            if endpoint not in self.providers:
                client = RosBridgeClient(endpoint, secret_file=self.secret, transport=self.zenoh, timeout_ms=1000)
                client.describe()
                self.providers[endpoint] = client
            return self.providers[endpoint]

    def _provider_call(self, entry, kind, message, goal=None):
        from rosidl_runtime_py.convert import message_to_ordereddict
        spec = entry['spec']
        provider = self._provider(entry)
        description = provider.describe()
        target = description.get(kind+'s', {}).get(spec['r2r'])
        if target is None or target['interface_hash'] != entry['interface_hash']:
            raise RuntimeError('provider interface differs from configured ROS interface')
        ident = bytes(goal.goal_id.uuid).hex() if goal is not None else uuid.uuid4().hex
        payload = message_to_ordereddict(message)
        record, fresh = self.ledger.submit(ident, spec['r2r'], payload, kind, max_pending=spec.get('max_pending',16),
                                           metadata={'direction':'ros_to_r2r', 'provider':spec['provider']})
        if fresh:
            try:
                provider.call('submit', kind=kind, target=spec['r2r'], request_id=ident, payload=payload,
                              interface_hash=entry['interface_hash'])
            except Exception:
                self.ledger.update(ident, state='UNKNOWN', message='provider admission outcome unknown')
                raise
        with self.lock:
            cancel_pending = ident in self.reverse_cancels
        if cancel_pending:
            provider.call('cancel', request_id=ident)
        deadline = time.monotonic()+spec.get('timeout_ms',30000)/1000
        cursor = 0
        from rosidl_runtime_py.set_message import set_message_fields
        while not self.stopped.is_set():
            if kind == 'action':
                feedback = provider.call('feedback', request_id=ident, after=cursor)
                for item in feedback['feedback']:
                    value = entry['type'].Feedback()
                    set_message_fields(value, item['data'])
                    goal.publish_feedback(value)
                    cursor = item['sequence']
            state = provider.call('status', request_id=ident)
            if state['state'] in TERMINAL:
                self.ledger.update(ident, state=state['state'], result=state['result'], message=state.get('message',''))
                if kind == 'action':
                    return state
                if state['state'] != 'SUCCEEDED':
                    raise RuntimeError('R2R service ended with ' + state['state'])
                return state['result']
            if time.monotonic() >= deadline:
                self.ledger.update(ident, state='UNKNOWN', message='provider deadline elapsed; no automatic retry')
                raise TimeoutError('R2R provider outcome unknown')
            self.stopped.wait(.01)
        raise RuntimeError('bridge is stopping')

    def describe(self):
        result = dict(epoch=self.ledger.epoch, rpc_key=self.rpc_key, protocol='r2r.ros.v1', topics={name:dict(type=t.spec['type'],
                      direction=t.spec['direction'], type_hash=t.type_hash, qos=t.history.qos.to_dict()) for name,t in self.topics.items()},
                      time=bool(self.options.get('time')), tf=bool(self.options.get('tf')))
        for kind in ('service','action'):
            result[kind+'s'] = {name:dict(type=e['spec']['type'],interface_hash=e['interface_hash'], direction=e['direction'])
                                for (category,name),e in self.entries.items() if category==kind and e['direction']=='r2r_to_ros'}
        return result

    def dispatch(self, request):
        operation = request['operation']
        if operation == 'describe':
            return self.describe()
        if request.get('epoch') != self.ledger.epoch and operation not in ('status','feedback','wait','clock','lookup_transform'):
            raise ProtocolError('STALE_EPOCH', 'bridge restarted; refresh capabilities before a new request')
        if operation == 'clock':
            if not self.options.get('time'):
                raise ProtocolError('UNAVAILABLE','ROS time is not enabled')
            return self.spacetime.clock()
        if operation == 'lookup_transform':
            return self.spacetime.lookup(request)
        if operation.startswith('topic_'):
            topic = self.topics.get(request.get('topic'))
            if topic is None:
                raise ProtocolError('UNKNOWN_TOPIC','topic is not a managed mapping')
            if operation == 'topic_read':
                if not self.wait_slots.acquire(blocking=False):
                    request = dict(request, wait_ms=0)
                    return topic.dispatch(operation, request)
                try:
                    return topic.dispatch(operation, request)
                finally:
                    self.wait_slots.release()
            return topic.dispatch(operation, request)
        ident = request.get('request_id')
        if operation == 'submit':
            wait_ms = result_wait_ms(request)
            key = request.get('kind'), request.get('target')
            entry = self.entries.get(key)
            if not entry or entry['direction'] != 'r2r_to_ros':
                raise ProtocolError('UNKNOWN_TARGET', 'unknown ROS request target')
            if request.get('interface_hash') != entry['interface_hash']:
                raise ProtocolError('TYPE_MISMATCH','request interface differs')
            record,fresh = self.ledger.submit(ident, key[1], request['payload'], key[0],
                                            max_pending=entry['spec'].get('max_pending',16))
            if fresh:
                self._submit(entry, key[0], ident, request['payload'])
            record = self.ledger.get(ident)
            if wait_ms and record['state'] not in TERMINAL and self.wait_slots.acquire(blocking=False):
                try:
                    return self.ledger.wait(ident, wait_ms)
                finally:
                    self.wait_slots.release()
            return record
        record = self.ledger.get(ident)
        if operation == 'status':
            return record
        if operation == 'wait':
            if not self.wait_slots.acquire(blocking=False):
                return record
            try:
                return self.ledger.wait(ident, request.get('timeout_ms',1000))
            finally:
                self.wait_slots.release()
        if operation == 'feedback':
            after = request.get('after',0)
            values = [f for f in record['feedback'] if f['sequence'] > after]
            return dict(feedback=values,gap=bool(values and values[0]['sequence']>after+1),sequence=record['feedback_sequence'])
        if operation == 'cancel':
            if record['kind'] == 'service':
                return dict(accepted=False,state=record['state'],message='ROS Service has no cancellation protocol')
            if record['state'] in TERMINAL:
                return dict(accepted=False,state=record['state'])
            self.ledger.update(ident,cancel_requested=True)
            with self.lock:
                goal = self.goals.get(ident)
            if goal:
                self._cancel_goal(ident, goal)
            return dict(accepted=None,state=self.ledger.get(ident)['state'],message='cancel requested; query cancel_accepted')
        raise ProtocolError('UNKNOWN_OPERATION',operation)

    def _submit(self, entry, kind, ident, payload):
        from rosidl_runtime_py.set_message import set_message_fields
        from rosidl_runtime_py.convert import message_to_ordereddict
        client = entry['client']
        try:
            request = (entry['type'].Request() if kind=='service' else entry['type'].Goal())
            set_message_fields(request,payload)
        except Exception as error:
            self.ledger.update(ident,state='REJECTED',message='invalid ROS request: '+str(error))
            return
        try:
            ready = client.service_is_ready() if kind=='service' else client.server_is_ready()
            if not ready:
                self.ledger.update(ident,state='REJECTED',message='ROS server unavailable')
                return
            if kind=='service':
                future = client.call_async(request)
                self.ledger.update(ident,state='EXECUTING')
                def complete(value):
                    try:
                        self.ledger.resolve(ident,state='SUCCEEDED',result=message_to_ordereddict(value.result()))
                    except Exception as error:
                        self.ledger.update(ident,state='UNKNOWN',message=str(error))
                    finally:
                        with self.lock:self.futures.pop(ident,None)
                with self.lock:self.futures[ident]=(future,time.monotonic()+entry['spec'].get('timeout_ms',30000)/1000)
                future.add_done_callback(complete)
            else:
                from unique_identifier_msgs.msg import UUID
                goal_id = UUID(uuid=list(bytes.fromhex(ident)))
                def feedback(message):
                    self.ledger.feedback(ident,message_to_ordereddict(message.feedback))
                future = client.send_goal_async(request,goal_uuid=goal_id,feedback_callback=feedback)
                with self.lock:self.futures[ident]=(future,time.monotonic()+entry['spec'].get('timeout_ms',30000)/1000)
                def accepted(value):
                    try:
                        goal = value.result()
                        if not goal.accepted:
                            self.ledger.update(ident,state='REJECTED',message='ROS action goal rejected')
                            with self.lock:self.futures.pop(ident,None)
                            return
                        with self.lock:self.goals[ident]=goal
                        self.ledger.update(ident,state='EXECUTING')
                        if self.ledger.get(ident)['cancel_requested']:
                            self._cancel_goal(ident,goal)
                        result = goal.get_result_async()
                        def completed(value):
                            try:
                                response = value.result()
                                state = {4:'SUCCEEDED',5:'CANCELED',6:'ABORTED'}.get(response.status,'UNKNOWN')
                                self.ledger.resolve(ident,state=state,result=message_to_ordereddict(response.result))
                            except Exception as error:
                                self.ledger.update(ident,state='UNKNOWN',message=str(error))
                            finally:
                                with self.lock:
                                    self.futures.pop(ident,None);self.goals.pop(ident,None)
                        result.add_done_callback(completed)
                    except Exception as error:
                        self.ledger.update(ident,state='UNKNOWN',message=str(error))
                future.add_done_callback(accepted)
        except Exception as error:
            self.ledger.update(ident,state='UNKNOWN',message='ROS dispatch outcome unknown: '+str(error))

    def _cancel_goal(self, ident, goal):
        def done(value):
            try:
                response=value.result()
                accepted=any(bytes(g.goal_id.uuid).hex()==ident for g in response.goals_canceling)
                self.ledger.update(ident,cancel_accepted=accepted,**({'state':'CANCELING'} if accepted else {}))
            except Exception as error:
                self.node.get_logger().warning('ROS cancellation outcome unknown: %s'%error)
        goal.cancel_goal_async().add_done_callback(done)

    def _receive(self, key):
        while not self.stopped.is_set():
            value=self.zenoh.receive_rpc(key,100)
            if value is None:continue
            if not self.slots.acquire(blocking=False):
                self.zenoh.reply_rpc(key,value[0],encode(dict(protocol='r2r.ros.v1',ok=False,code='OVERLOADED',message='RPC capacity reached')))
                continue
            self.pool.submit(self._answer,value,key)

    def _answer(self,value,key):
        ident,raw=value
        try:
            request=json.loads(raw)
            if request.get('protocol')!='r2r.ros.v1':raise ProtocolError('PROTOCOL_MISMATCH','expected r2r.ros.v1')
            if key == self.key and request.get('operation') != 'describe':
                raise ProtocolError('ENDPOINT_BINDING_REQUIRED','bind an instance before sending requests')
            response=dict(protocol='r2r.ros.v1',ok=True,data=self.dispatch(request))
        except ProtocolError as error:
            response=dict(protocol='r2r.ros.v1',ok=False,code=error.code,message=str(error))
        except Exception as error:
            response=dict(protocol='r2r.ros.v1',ok=False,code='INVALID_REQUEST',message=str(error))
        try:self.zenoh.reply_rpc(key,ident,encode(response))
        finally:self.slots.release()

    def _maintain(self):
        with self.lock:
            expired=[ident for ident,(_,end) in self.futures.items() if time.monotonic()>=end]
        for ident in expired:
            self.ledger.update(ident,state='UNKNOWN',message='ROS request deadline elapsed; execution may continue')
            with self.lock:self.futures.pop(ident,None)
        for topic in self.topics.values():topic.maintain()

    def close(self):
        self.stopped.set()
        for thread in getattr(self,'receiver',[]):thread.join()
        if self._started:
            self.zenoh.undeclare_rpc(self.key)
            self.zenoh.undeclare_rpc(self.rpc_key)
        if getattr(self,'timer',None):self.node.destroy_timer(self.timer)
        self.pool.shutdown(wait=True)
        self.provider_pool.shutdown(wait=True)
        for topic in self.topics.values():topic.close()
        for (kind,_),entry in self.entries.items():
            if 'server' in entry:
                if kind=='service':self.node.destroy_service(entry['server'])
                else:entry['server'].destroy()
            if 'client' in entry:
                if kind=='service':self.node.destroy_client(entry['client'])
                else:entry['client'].destroy()
        if self.spacetime:self.spacetime.close()
        self.ledger.close()
