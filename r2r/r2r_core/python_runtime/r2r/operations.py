"""Opt-in resident operation lifecycle, separate from one-shot DAG step signals.

One service instance loads resources once, reports READY, and handles one request
at a time. Pipeline advances on correlated OPERATION_COMPLETED, then optional
Milestone verdict, never on execute() return or background START.

Control transport is existing session-scoped pub/sub; image data stays Stream.
No automatic retransmission, durable queue, or hardware exactly-once claim.
"""
import copy
import hashlib
import json
import queue
import re
import time
import uuid

MAX_BYTES = 65536
MAX_HISTORY = 256
MAX_OPERATIONS = 4096
_UNSET = object()
OPERATION_TERMINALS = frozenset({'OPERATION_COMPLETED', 'OPERATION_FAILED',
                                  'OPERATION_CANCELLED', 'REJECTED'})
REQUEST_TERMINALS = frozenset({'COMPLETED', 'FAILED', 'CANCELLED', 'UNKNOWN', 'REJECTED'})


def clone(value):
    raw = json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(',', ':'), allow_nan=False)
    if len(raw.encode()) > MAX_BYTES:
        raise ValueError('operation message exceeds limit')
    return json.loads(raw)


def fingerprint(value):
    return hashlib.sha256(json.dumps(value,sort_keys=True,separators=(',', ':'),ensure_ascii=False).encode()).hexdigest()


def identifier(value):
    if not isinstance(value,str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,128}',value):
        raise ValueError('invalid operation identifier')
    return value


def root_topic(session_id, channel):
    return 'operations/'+identifier(session_id)+'/'+identifier(channel)


def result_event(session_id, status, scope, **fields):
    """Stable identity of a result, not a new operation on every delivery.

    UNKNOWN is terminal for an observer/request only, never proof that hardware
    stopped. Duplicate/late delivery annotations are added after identity creation.
    """
    event = clone(dict(schema_version='r2r.operation.v1', session_id=session_id,
                       status=status, scope=scope, **fields))
    event['terminal'] = (status in OPERATION_TERMINALS if scope == 'operation' else
                         status in REQUEST_TERMINALS if scope == 'request' else
                         status in {'STEP_COMPLETED', 'STEP_FAILED', 'STEP_CANCELLED', 'STEP_UNKNOWN'}
                         if scope == 'step' else False)
    event['event_id'] = fingerprint(event)
    return event


class OperationEndpoint:
    """Explicit operation I/O for a primitive-owned execute()/while loop.

    Use ``with OperationEndpoint(self, channel) as ops``; initialize resources,
    call ready(), then next_request()/complete() in the SAME owner thread. Only
    receive() is a transport-thread callback. No extra thread, robot executor,
    automatic retry or durable/exactly-once guarantee is introduced.
    """
    _REQUEST_FIELDS = frozenset({'schema_version', 'session_id', 'service_id',
                                'instance_id', 'operation_id', 'request_id', 'payload'})

    def __init__(self, primitive, channel=None, cancelled=None, clock=time.monotonic):
        self.primitive = primitive
        self.session_id = identifier(primitive._session_id)
        self.service_id = identifier(primitive._step_id)
        self.epoch = uuid.uuid4().hex
        if channel is None:
            channel = primitive.params.get('channel')
        self.root = root_topic(self.session_id, channel)
        if cancelled is None:
            import r2r
            cancelled = r2r.is_cancelled
        self.cancelled = cancelled
        self.clock = clock
        self.inbox = queue.Queue(maxsize=1)
        self.state = 'NEW'
        self.history = {}
        self.history_limit = primitive.params.get("__arbitration_history_limit", MAX_HISTORY)
        if type(self.history_limit) is not int or not 1 <= self.history_limit <= 65536:
            raise ValueError("invalid resident request history limit")
        self.last_ready = 0
        self._subscribed = False
        self._fault_reported = False
        self._active = None

    def _publish(self, event):
        try:
            if not self.primitive.publish(self.root + '/events', clone(event)):
                raise RuntimeError('operation event publish failed')
        except Exception:
            # Delivery may have happened. Never accept another action on this
            # instance after an ambiguous transport failure.
            self.state = 'FAULT'
            raise

    def emit(self, status, **fields):
        if self.primitive.params.get('__debug_trace', False):
            lifecycle = getattr(self.primitive, '_step_lifecycle', None)
            if lifecycle is not None:
                fields['generation'] = lifecycle.generation
        import os
        event = dict(schema_version='r2r.operation.v1', session_id=self.session_id,
                     service_id=self.service_id, instance_id=self.epoch,
                     node_uid=os.environ.get('R2R_NODE_UUID', ''), status=status, **fields)
        self._publish(event)
        return event

    def start(self):
        """Subscribe and report INITIALIZING. This does not assert resource READY."""
        if self.state != 'NEW':
            raise RuntimeError('operation endpoint already started or closed')
        self.state = 'INITIALIZING'
        # Attempt cleanup even if an adapter partly subscribes and then raises.
        self._subscribed = True
        try:
            if self.primitive.subscribe(self.root + '/command/' + self.service_id, self.receive) is False:
                raise RuntimeError('operation command subscription failed')
            self.emit('INITIALIZING')
        except BaseException:
            self.state = 'FAULT'
            try:
                self.close()
            except Exception:
                pass
            raise
        return self

    def __enter__(self):
        return self.start()

    def __exit__(self, exc_type, exc, traceback):
        if exc_type is not None:
            # Never publish exception text (it may contain device credentials).
            try:
                self.fault('resident loop raised ' + exc_type.__name__)
            except Exception:
                pass
            try:
                self.close()
            except Exception:
                pass
        else:
            self.close()
        return False

    def receive(self, message):
        """Transport callback: bounded enqueue only; never runs application code."""
        if self.state not in {'READY', 'BUSY'}:
            return
        try:
            message = clone(message)
            if (not isinstance(message, dict) or message.get('session_id') != self.session_id
                    or message.get('service_id') != self.service_id
                    or message.get('instance_id') != self.epoch):
                return
            self.inbox.put_nowait(message)
        except (ValueError, TypeError, queue.Full):
            pass  # No action executed on overflow; coordinator may observe UNKNOWN.

    def ready(self, **fields):
        """Call only after initialization. Idle heartbeats never assert BUSY ready."""
        if self.state not in {'INITIALIZING', 'READY'} or self._active is not None:
            raise RuntimeError('cannot report READY in current operation state')
        if self.cancelled():
            return False
        self.state = 'READY'
        self.emit('READY', operation_protocol='r2r.operation.v1', **fields)
        self.last_ready = self.clock()
        return True

    def _request(self, request):
        try:
            request = clone(request)
            if (not isinstance(request, dict) or set(request) != self._REQUEST_FIELDS
                    or request['schema_version'] != 'r2r.operation.v1'
                    or request['session_id'] != self.session_id
                    or request['service_id'] != self.service_id
                    or request['instance_id'] != self.epoch):
                return None
            identifier(request['operation_id'])
            identifier(request['request_id'])
            return request
        except (ValueError, TypeError):
            return None

    def _begin(self, request):
        if self.state != 'READY' or self._active is not None:
            raise RuntimeError('finish the active operation before receiving another')
        if self.cancelled():
            return None
        request = self._request(request)
        if request is None:
            return None
        op, request_digest = request['operation_id'], fingerprint(request)
        if op in self.history:
            previous, event = self.history[op]
            if previous == request_digest:
                self._publish(event)
            return None  # Same ID/different input never runs or overwrites history.
        if len(self.history) >= self.history_limit:
            self.emit('REJECTED', operation_id=op, request_id=request['request_id'],
                      message='instance history full; restart after draining')
            return None
        self._active = (request_digest, request)
        self.state = 'BUSY'
        self.emit('OPERATION_STARTED', operation_id=op, request_id=request['request_id'])
        if self.cancelled():
            # Cancel arrived during STARTED publication, before handing off work.
            self.complete(request, success=False, message='cancelled before action')
            return None
        return copy.deepcopy(request)

    def next_request(self, timeout_ms=100):
        """Return a validated new request, or None on timeout/cancellation/replay.

        Idle polling emits READY heartbeats. A long blocking custom idle routine
        must call this method or ready() often enough (coordinator expiry is 3s).
        Busy work has its own operation deadline, not an idle READY heartbeat.
        """
        if type(timeout_ms) is not int or not 0 <= timeout_ms <= 30000:
            raise ValueError('timeout_ms must be an integer in 0..30000')
        if self.state != 'READY' or self._active is not None:
            raise RuntimeError('endpoint must be READY before next_request')
        # Monotonic wall deadline cannot be extended by malformed/duplicate traffic.
        deadline = time.monotonic() + timeout_ms / 1000
        while not self.cancelled():
            if self.clock() - self.last_ready >= .25:
                provider = getattr(self, '_ready_metadata_provider', None)
                self.ready(**(provider() if provider else {}))
            remaining = max(0, deadline - time.monotonic())
            try:
                request = self.inbox.get(timeout=min(.1, remaining))
            except queue.Empty:
                if time.monotonic() >= deadline:
                    return None
                continue
            return self._begin(request)
        return None

    @staticmethod
    def _result(result):
        if not isinstance(result, dict) or type(result.get('success')) is not bool:
            raise ValueError('operation must return an explicit success boolean')
        if set(result) - {'success', 'data', 'message', 'checkpoint'} or not isinstance(result.get('message', ''), str):
            raise ValueError('invalid operation result')
        return clone(result)

    def complete(self, request, *, success=True, data=_UNSET, message='', checkpoint=None):
        """Report one action outcome. Does NOT end the primitive or claim a stop.

        request is the unmodified value returned by next_request(). Cancellation
        wins over success, as in OperationService. Cache is committed before send;
        identical explicit completions can replay, conflicting outcomes are errors.
        """
        if self.state not in {'BUSY', 'READY'}:
            raise RuntimeError('operation endpoint is not accepting completions')
        result = self._result(dict(success=success, data={} if data is _UNSET else data, message=message))
        request = self._request(request)
        if request is None:
            raise ValueError('invalid completion request')
        if checkpoint is not None and not isinstance(checkpoint, dict):
            raise ValueError('checkpoint must be an object')
        op, request_digest = request['operation_id'], fingerprint(request)
        previous = self.history.get(op)
        if previous is not None:
            prior_digest, event = previous
            # A repeated completion cannot override an operation active meanwhile.
            if self._active is not None or prior_digest != request_digest:
                raise ValueError('completion does not match active operation')
            intended = 'OPERATION_COMPLETED' if success else 'OPERATION_FAILED'
            # Ignore a later task cancellation when replaying a settled result.
            expected = dict(event, status=intended, data=result['data'], message=message)
            if event['status'] == 'OPERATION_CANCELLED':
                expected['status'] = event['status']
            if checkpoint is not None:
                expected['checkpoint'] = clone(checkpoint)
            if expected != event:
                raise ValueError('conflicting completion')
            self._publish(event)
            return clone(event)
        if self._active is None or self._active[0] != request_digest:
            raise ValueError('completion does not match active operation')
        status = 'OPERATION_CANCELLED' if self.cancelled() else 'OPERATION_COMPLETED' if success else 'OPERATION_FAILED'
        event = clone(dict(schema_version='r2r.operation.v1', session_id=self.session_id,
                           service_id=self.service_id, instance_id=self.epoch, status=status,
                           operation_id=op, request_id=request['request_id'],
                           data=result['data'], message=message))
        if checkpoint is not None:
            event['checkpoint'] = clone(checkpoint)
        # Atomically from the owner's perspective: subsequent calls can't rerun.
        self.history[op] = (request_digest, event)
        self._active = None
        self._publish(event)
        self.state = 'READY'
        if not self.cancelled():
            self.ready()
        return clone(event)

    def fail(self, request, *, message='operation failed', data=_UNSET):
        return self.complete(request, success=False, data=data, message=message)

    def fault(self, message='resident service unavailable'):
        """Invalidate resource readiness; pending work remains physically unknown."""
        if self.state == 'STOPPED' or self._fault_reported:
            return
        if not isinstance(message, str):
            raise ValueError('fault message must be a string')
        self.state = 'FAULT'
        self.emit('FAULT', message=message)
        self._fault_reported = True

    def close(self):
        """Idempotent unsubscribe. Never invent completion for abandoned work."""
        if self.state == 'STOPPED':
            return
        try:
            if self._active is not None or (self.state in {'READY', 'INITIALIZING'} and not self.cancelled()):
                self.fault('resident endpoint closed; unfinished work requires reconciliation')
        finally:
            self.state = 'STOPPED'
            try:
                if self._subscribed:
                    self._subscribed = False
                    self.primitive.unsubscribe(self.root + '/command/' + self.service_id)
            finally:
                while True:
                    try:
                        self.inbox.get_nowait()
                    except queue.Empty:
                        break


class OperationService(OperationEndpoint):
    """Optional callback convenience loop built on the explicit endpoint protocol.

    Existing initialize/execute/cleanup signatures are unchanged. Manual primitives
    use OperationEndpoint directly and keep their own execute()/while loop.
    """
    def __init__(self, primitive, channel, initialize, execute, cleanup=lambda _: None,
                 cancelled=None, clock=time.monotonic):
        super().__init__(primitive, channel, cancelled=cancelled, clock=clock)
        self.initialize = initialize
        self.execute = execute
        self.cleanup = cleanup

    def _execute_request(self, resources, request):
        if self.cancelled():
            self.complete(request, success=False, message='cancelled before action')
            return
        try:
            result = self._result(self.execute(resources, request))
        except Exception as exc:
            result = {'success': False, 'data': {}, 'message': 'operation failed: ' + type(exc).__name__}
        # The application callback may mutate its private request. Finish with the
        # internal immutable identity, not that mutable copy.
        original = copy.deepcopy(self._active[1])
        self.complete(original, success=result['success'], data=result.get('data', {}),
                      message=result.get('message', ''))

    def process(self, resources, request):
        """Legacy owner-thread helper, valid only after start()/ready()."""
        admitted = self._begin(request)
        if admitted is not None:
            self._execute_request(resources, admitted)

    def run(self):
        resources = None
        initialized = False
        try:
            with self:
                try:
                    resources = self.initialize()
                    initialized = True
                    if self.cancelled():
                        return
                    self.ready()
                    while not self.cancelled():
                        request = self.next_request()
                        if request is not None:
                            self._execute_request(resources, request)
                finally:
                    if initialized:
                        self.cleanup(resources)
        except Exception:
            # Context manager already emitted a sanitized FAULT and unsubscribed.
            # Keep the historical run() behavior (no exception text in results).
            pass

class OperationPipeline:
    """Single-owner state machine. Owner serializes calls to handle/submit/tick.

    Steps are service IDs, optionally {'step_id': ..., 'milestone': verifier_id}.
    A verifier returns successful execution with data.verdict PASS/FAIL/UNCERTAIN.
    OPERATION_COMPLETED means action completed; STEP_COMPLETED means check passed.
    This doesn't change normal DAG waits/background completion semantics.
    """
    def __init__(self, session_id, steps, send, record, timeout_s=30, clock=time.monotonic, require_protocol=False):
        self.session_id=identifier(session_id)
        self.require_protocol=require_protocol
        if not isinstance(steps,list) or not steps:raise ValueError('nonempty pipeline required')
        self.steps=[]
        for s in steps:
            if isinstance(s,str):s={'step_id':s}
            if not isinstance(s,dict) or set(s)-{'step_id','milestone'}:raise ValueError('invalid pipeline step')
            s=dict(s);identifier(s['step_id'])
            if 'milestone' in s:identifier(s['milestone'])
            self.steps.append(s)
        if len({s['step_id'] for s in self.steps})!=len(self.steps):raise ValueError('duplicate pipeline step')
        if not isinstance(timeout_s,(int,float)) or not 0<timeout_s<=300:raise ValueError('invalid timeout')
        self.required={x for s in self.steps for x in (s['step_id'],s.get('milestone')) if x}
        self.send=send;self.record=record;self.clock=clock;self.timeout_s=timeout_s
        self.ready={};self.ready_seen={};self.active=None;self.results={};self.poisoned=False
        self.issued={};self.observed={}

    def report(self,status,scope=None,**fields):
        if scope is None:
            scope = ('operation' if status.startswith('OPERATION_') else
                     'step' if status.startswith('STEP_') else
                     'resource' if status.startswith('RESOURCE_') else 'request')
        event=result_event(self.session_id,status,scope,**fields)
        self.record(clone(event))
        return event

    def available(self):
        return (not self.poisoned and self.required<=set(self.ready)
                and all(self.clock()-self.ready_seen[s]<3 for s in self.required))

    def submit(self,request_id,payload):
        identifier(request_id);payload=clone(payload);digest=fingerprint(payload)
        if request_id in self.results:
            previous,result=self.results[request_id]
            if previous!=digest:raise ValueError('request_id conflict')
            return copy.deepcopy(result)
        if self.active:
            if self.active['request_id']==request_id and self.active['digest']==digest:
                return {'status':'ACCEPTED','request_id':request_id}
            raise RuntimeError('busy or conflicting request')
        if not self.available():raise RuntimeError('resources not READY or pipeline requires recovery')
        if len(self.results)>=MAX_HISTORY:raise RuntimeError('request history full; restart after draining')
        budget=sum(1+int('milestone' in step) for step in self.steps)
        if len(self.issued)+budget>MAX_OPERATIONS:raise RuntimeError('operation history full; restart after draining')
        self.active={'request_id':request_id,'payload':payload,'digest':digest,'index':0,'phase':'action'}
        self.report('ACCEPTED',request_id=request_id)
        self.dispatch()
        return {'status':'ACCEPTED','request_id':request_id}

    def dispatch(self):
        a=self.active;s=self.steps[a['index']]
        service=s['step_id'] if a['phase']=='action' else s['milestone']
        payload=a['payload'] if a['phase']=='action' else {'request':a['payload'],'action_result':a['action_result'],'step_id':s['step_id'],
             'action_operation_id':a['action_operation_id'],'action_instance_id':a['action_instance_id']}
        if service not in self.ready or self.clock()-self.ready_seen[service]>=3:
            self.finish('UNKNOWN','service READY expired before dispatch',poison=True);return
        operation_id=uuid.uuid4().hex
        a.update(operation_id=operation_id,service_id=service,instance_id=self.ready[service],deadline=self.clock()+self.timeout_s)
        command={'schema_version':'r2r.operation.v1','session_id':self.session_id,'service_id':service,
                 'instance_id':a['instance_id'],'operation_id':operation_id,'request_id':a['request_id'],'payload':payload}
        self.issued[operation_id]=dict(request_id=a['request_id'],service_id=service,
            instance_id=a['instance_id'],step_id=s['step_id'],phase=a['phase'],deadline=a['deadline'])
        self.report('OPERATION_DISPATCHED',request_id=a['request_id'],operation_id=operation_id,service_id=service,instance_id=a['instance_id'],phase=a['phase'])
        if not self.send(service,clone(command)):self.finish('UNKNOWN','command delivery not confirmed',poison=True)

    def finish(self,status,message='',poison=False,cause=None):
        if self.active is None:return
        a=self.active;self.active=None;self.poisoned|=poison
        context={k:a[k] for k in ('operation_id','service_id','instance_id','phase') if k in a}
        context['step_id']=self.steps[min(a['index'],len(self.steps)-1)]['step_id']
        if cause is not None:
            context['cause_event_id']=cause['event_id']
            context['operation_status']=cause['status']
            context['data']=clone(cause.get('data',{}))
        if status in ('FAILED','CANCELLED','UNKNOWN'):
            self.report('STEP_'+status,request_id=a['request_id'],message=message,**context)
        result=self.report(status,scope='request',request_id=a['request_id'],message=message,**context)
        self.results[a['request_id']]=(a['digest'],clone(result))

    def observe_result(self,event,issued,is_active):
        """Publish every correlated result, regardless of whether it may advance.

        Unissued/wrong-session/wrong-instance messages never reach this function.
        The first received result identity is immutable; later contradictory results
        are observable conflicts, not a new terminal transition.
        """
        result=result_event(self.session_id,event['status'],'operation',
            request_id=event['request_id'],operation_id=event['operation_id'],
            service_id=event['service_id'],instance_id=event['instance_id'],
            step_id=issued['step_id'],phase=issued['phase'],
            data=event.get('data',{}),message=event.get('message',''))
        previous=self.observed.get(event['operation_id'])
        duplicate=previous is not None and previous['event_id']==result['event_id']
        conflict=previous is not None and not duplicate
        late=(not is_active or self.clock()>=issued['deadline']) if previous is None else previous['late']
        disposition='conflict' if conflict else 'duplicate' if duplicate else 'late' if late else 'applied'
        result.update(disposition=disposition,duplicate=duplicate,late=late,conflict=conflict)
        if previous is None:self.observed[event['operation_id']]=clone(result)
        self.record(clone(result))
        return result

    def handle(self,event):
        try:event=clone(event)
        except (ValueError,TypeError):return
        if not isinstance(event,dict) or event.get('schema_version')!='r2r.operation.v1' or event.get('session_id')!=self.session_id:return
        service=event.get('service_id');epoch=event.get('instance_id');status=event.get('status')
        if not isinstance(service,str) or service not in self.required or not isinstance(status,str):return
        try:identifier(epoch)
        except ValueError:return
        if status=='READY':
            if self.require_protocol and event.get('operation_protocol')!='r2r.operation.v1':
                self.poisoned=True
                self.report('RESOURCE_FAULT',service_id=service,instance_id=epoch,message='operation protocol mismatch')
                self.finish('UNKNOWN','operation protocol mismatch',poison=True)
                return
            previous=self.ready.get(service)
            if previous is not None and previous!=epoch:
                self.poisoned=True;self.finish('UNKNOWN','service instance changed',poison=True)
            if previous is None or previous!=epoch:
                self.report('RESOURCE_READY',service_id=service,instance_id=epoch)
            self.ready[service]=epoch;self.ready_seen[service]=self.clock()
            return
        if status=='INITIALIZING':
            self.report('RESOURCE_INITIALIZING',service_id=service,instance_id=epoch)
            return
        if status=='FAULT':
            if service in self.ready and self.ready[service]!=epoch:return
            self.report('RESOURCE_FAULT',service_id=service,instance_id=epoch)
            self.ready.pop(service,None);self.poisoned=True
            self.finish('UNKNOWN','resident service fault',poison=True)
            return
        operation_id=event.get('operation_id')
        if not isinstance(operation_id,str):return
        issued=self.issued.get(operation_id)
        if issued is None or any(event.get(k)!=issued[k] for k in ('request_id','service_id','instance_id')):return
        a=self.active
        is_active=bool(a and operation_id==a.get('operation_id'))
        if status=='OPERATION_STARTED':
            if is_active and self.clock()<a['deadline']:
                self.report(status,request_id=event['request_id'],operation_id=operation_id,
                            service_id=service,instance_id=epoch)
            return
        if status not in OPERATION_TERMINALS or not isinstance(event.get('message',''),str):return
        result=self.observe_result(event,issued,is_active)
        if result['disposition']!='applied':
            if result['late'] and is_active:
                self.finish('UNKNOWN','operation deadline exceeded',poison=True,cause=result)
            return
        if status!='OPERATION_COMPLETED':
            self.finish('CANCELLED' if status=='OPERATION_CANCELLED' else 'FAILED',
                        event.get('message',''),poison=True,cause=result);return
        step=self.steps[a['index']]
        if a['phase']=='action' and 'milestone' in step:
            a['action_result']=clone(event.get('data',{}))
            a['action_operation_id']=a['operation_id'];a['action_instance_id']=a['instance_id']
            a['phase']='milestone';self.dispatch();return
        if a['phase']=='milestone':
            data=event.get('data')
            if not isinstance(data,dict) or data.get('verdict')!='PASS':
                self.finish('FAILED','Milestone did not PASS',poison=True,cause=result);return
        self.report('STEP_COMPLETED',request_id=a['request_id'],step_id=step['step_id'])
        a['index']+=1
        if a['index']==len(self.steps):self.finish('COMPLETED')
        else:a['phase']='action';self.dispatch()

    def tick(self):
        if self.active and self.clock()>=self.active['deadline']:
            self.finish('UNKNOWN','operation deadline exceeded',poison=True)

    def cancel(self):
        # Controller cancellation blocks continuation, but does not claim that the
        # device stopped. Caller must invoke task/hardware cancellation separately.
        self.poisoned=True;self.finish('CANCELLED','explicit request cancellation',poison=True)
