"""Async structured interpreter, detached from legacy DAG and Operation semantics."""
import asyncio
import hashlib

from .adapters import CallContext, CapabilityFailed, OutcomeUnknown
from .contracts import (bounded, canonical, clone, compile_workflow, identifier, resolve,
                        validate_value, ValidationError)
from .events import AdmissionBusy, EventInbox


class WorkflowTimeout(CapabilityFailed):
    pass


class WorkflowInterrupted(CapabilityFailed):
    pass


class LoopExhausted(CapabilityFailed):
    pass


class WorkflowRuntime:
    def __init__(self, store, adapters, *, event_capacity=1000, node_budget=10000, cancellation_grace_s=.25):
        if type(node_budget) is not int or not 1 <= node_budget <= 100000:
            raise ValueError('node_budget must be 1..100000')
        if type(cancellation_grace_s) not in (int, float) or not 0 < cancellation_grace_s <= 5:
            raise ValueError('cancellation_grace_s must be 0 < value <= 5')
        self.cancellation_grace_s = cancellation_grace_s
        self._quarantined = False
        self._abandoned = set()
        self._cancel_requested = set()
        self.store = store
        self.adapters = dict(adapters)
        self.inbox = EventInbox(store, capacity=event_capacity)
        self.node_budget = node_budget
        self._budgets = {}
        self._event_starts = {}
        self._tasks = {}
        self._closed = False
        self._user_cancelled = set()

    def validate(self, compiled):
        doc = compiled.document
        verified = compile_workflow(doc['workflows'][doc['entry']], doc['capabilities'], doc['bindings'],
                                    [w for name, w in doc['workflows'].items() if name != doc['entry']])
        if verified.payload != compiled.payload or verified.revision != compiled.revision:
            raise ValidationError('compiled', 'revision or canonical definition mismatch')
        contracts = doc['capabilities']['capabilities']
        for name, binding in doc['bindings']['capabilities'].items():
            adapter = self.adapters.get(binding['adapter'])
            if adapter is None:
                raise ValidationError('bindings.' + name, 'adapter is not registered')
            adapter.validate_binding(clone(binding['config']), clone(contracts[name]))
            if hasattr(adapter, 'check_store'):
                adapter.check_store(self.store)
            if hasattr(adapter, 'validate_execution'):
                adapter.validate_execution(clone(binding), clone(contracts[name]))
        return doc

    def _prepare(self, compiled, inputs):
        if self._closed:
            raise RuntimeError('workflow runtime is closed')
        if self._quarantined:
            raise RuntimeError('an adapter did not acknowledge cancellation; restart requires external reconciliation')
        asyncio.get_running_loop()
        doc = self.validate(compiled)
        inputs = bounded(inputs, 'input')
        validate_value(inputs, doc['workflows'][doc['entry']]['input_schema'], 'input')
        return doc, inputs

    def _schedule(self, run_id, revision, doc, inputs):
        self._budgets[run_id] = self.node_budget
        self._event_starts[run_id] = self.inbox.position()
        self.store.event(run_id, 'RUN_EVENT_WINDOW', payload={'after': self._event_starts[run_id]})
        task = asyncio.create_task(self._execute(run_id, revision, doc, inputs))
        self._tasks[run_id] = task
        def completed(done):
            self._tasks.pop(run_id, None)
            self._budgets.pop(run_id, None)
            self._event_starts.pop(run_id, None)
            self._user_cancelled.discard(run_id)
            if not done.cancelled():
                done.exception()
        task.add_done_callback(completed)

    def start(self, compiled, inputs, *, request_key):
        doc, inputs = self._prepare(compiled, inputs)
        run_id, created = self.store.create(compiled, inputs, request_key)
        if created:
            self._schedule(run_id, compiled.revision, doc, inputs)
        return run_id

    def publish_event(self, name, correlation, payload, *, event_id, ttl_s=60):
        if self._closed:
            raise RuntimeError('workflow runtime is closed')
        event, created = self.inbox.publish(name, correlation, payload, event_id=event_id, ttl_s=ttl_s)
        return {'event': event, 'duplicate': not created}

    def admit_event(self, compiled, inputs, *, event_id, trigger_id, dedup_key, max_active=1):
        """Bounded admission; callers identify a visit/job, not each detector frame.

        BUSY is an explicit rejection, never an implicit or unbounded queue.
        Unknown runs occupy capacity until a later reconciliation implementation.
        """
        identifier(trigger_id, 'trigger_id')
        if not isinstance(dedup_key, str) or not 1 <= len(dedup_key) <= 128:
            raise ValueError('dedup_key must have length 1..128')
        if type(max_active) is not int or not 1 <= max_active <= 100:
            raise ValueError('max_active must be 1..100')
        doc, inputs = self._prepare(compiled, inputs)
        event = self.inbox.get(event_id)
        schema = doc['workflows'][doc['entry']].get('events', {}).get(event['name'])
        if schema is None:
            raise ValidationError('admission.event', 'event schema must be declared by the entry workflow')
        validate_value(event['payload'], schema, 'admission.event.payload')
        key = 'event_' + hashlib.sha256(canonical([trigger_id, dedup_key]).encode()).hexdigest()[:48]
        admission = {'trigger_id': trigger_id, 'dedup_key': dedup_key,
                     'event_id': event_id, 'event_seq': event['seq'], 'correlation': event['correlation']}
        try:
            rid, created = self.store.create(compiled, inputs, key, max_active=max_active, admission=admission)
        except AdmissionBusy:
            return {'accepted': False, 'code': 'BUSY'}
        if created:
            self._schedule(rid, compiled.revision, doc, inputs)
        return {'accepted': True, 'duplicate': not created, 'run_id': rid}

    async def wait(self, run_id):
        task = self._tasks.get(run_id)
        if task is not None:
            await asyncio.shield(task)
        return self.store.get(run_id)

    async def close(self):
        self._closed = True
        active_ids = list(self._tasks)
        tasks = list(self._tasks.values())
        for task in tasks:
            if not task.done():
                task.cancel()
        if tasks:
            await asyncio.gather(*tasks, return_exceptions=True)
        for run_id in active_ids:
            if self.store.get(run_id)['state'] in ('PENDING', 'RUNNING'):
                self.store.terminal(run_id, 'NEEDS_ATTENTION', error={'code': 'COORDINATOR_STOPPED'})

    async def _execute(self, run_id, revision, doc, inputs):
        try:
            self.store.running(run_id)
            output = await self._flow(run_id, revision, doc, doc['entry'], inputs, doc['entry'])
        except asyncio.CancelledError:
            if run_id in self._user_cancelled:
                self.store.terminal(run_id, 'CANCELLED', error={'code': 'USER_CANCELLED'})
            else:
                self.store.terminal(run_id, 'NEEDS_ATTENTION', error={'code': 'COORDINATOR_STOPPED'})
            raise
        except WorkflowTimeout:
            self.store.terminal(run_id, 'FAILED', error={'code': 'WAIT_TIMEOUT'})
        except WorkflowInterrupted:
            self.store.terminal(run_id, 'FAILED', error={'code': 'SCOPE_INTERRUPTED'})
        except LoopExhausted:
            self.store.terminal(run_id, 'FAILED', error={'code': 'LOOP_EXHAUSTED'})
        except CapabilityFailed:
            self.store.terminal(run_id, 'FAILED', error={'code': 'CAPABILITY_FAILED'})
        except ValidationError as exc:
            self.store.terminal(run_id, 'FAILED', error={'code': 'CONTRACT_VIOLATION', 'path': exc.path})
        except Exception:
            self.store.terminal(run_id, 'NEEDS_ATTENTION', error={'code': 'OUTCOME_UNKNOWN'})
        else:
            self.store.terminal(run_id, 'COMPLETED', output=output)

    async def _flow(self, run_id, revision, doc, name, inputs, prefix):
        workflow = doc['workflows'][name]
        validate_value(inputs, workflow['input_schema'], prefix + '.input')
        steps = await self._sequence(run_id, revision, doc, name, workflow['steps'], inputs, {}, prefix)
        output = bounded(resolve(workflow['outputs'], inputs, steps), prefix + '.output')
        validate_value(output, workflow['output_schema'], prefix + '.output')
        return output

    async def _stop(self, tasks):
        if not tasks:
            return []
        for task in tasks:
            if not task.done() and task not in self._cancel_requested:
                self._cancel_requested.add(task)
                task.add_done_callback(self._cancel_requested.discard)
                task.cancel()
        done, pending = await asyncio.wait(tasks, timeout=self.cancellation_grace_s)
        if pending:
            self._quarantined = True
            for task in pending:
                if task not in self._abandoned:
                    self._abandoned.add(task)
                    def finished(done):
                        self._abandoned.discard(done)
                        if not done.cancelled():
                            done.exception()
                    task.add_done_callback(finished)
            raise OutcomeUnknown('adapter cancellation acknowledgement deadline exceeded')
        results = [asyncio.CancelledError() if task.cancelled() else task.exception() or task.result()
                   for task in tasks]
        if any(isinstance(result, OutcomeUnknown) for result in results):
            raise OutcomeUnknown('interrupted action outcome is unknown')
        return results

    async def _deadline(self, coroutine, timeout_s):
        task = asyncio.create_task(coroutine)
        try:
            done, _ = await asyncio.wait({task}, timeout=timeout_s)
            if not done:
                await self._stop([task])
                raise WorkflowTimeout('scope or event wait deadline exceeded')
            return task.result()
        except BaseException:
            await self._stop([task])
            raise

    async def _confirm_cancel(self, adapter, context, config):
        if not hasattr(adapter, 'cancel_confirmed'):
            return getattr(adapter, 'cancellation_safe', False)
        proof = asyncio.create_task(adapter.cancel_confirmed(context, clone(config)))
        done, _ = await asyncio.wait({proof}, timeout=self.cancellation_grace_s)
        if not done:
            await self._stop([proof])
            return False
        try:
            return proof.result() is True
        except asyncio.CancelledError:
            return False
        except Exception:
            return False

    async def _invoke(self, adapter, context, config, payload):
        task = asyncio.create_task(adapter.invoke(context, clone(config), clone(payload)))
        try:
            done, _ = await asyncio.wait({task}, timeout=context.timeout_s)
            if not done:
                await self._stop([task])
                if hasattr(adapter, 'cancel_confirmed') and await self._confirm_cancel(adapter, context, config):
                    raise WorkflowTimeout('managed action timed out and confirmed stopped')
                raise OutcomeUnknown('capability observation timed out')
            return task.result()
        except asyncio.CancelledError:
            await self._stop([task])
            if not await self._confirm_cancel(adapter, context, config):
                raise OutcomeUnknown('action interrupted without confirmed cancellation')
            raise
        except CapabilityFailed:
            await self._stop([task])
            raise
        except Exception as exc:
            await self._stop([task])
            raise OutcomeUnknown('capability transport or execution result is unknown') from exc

    async def cancel(self, run_id):
        """Cancel exactly one run; never issue the daemon's global cancel command."""
        snapshot = self.store.get(run_id)
        task = self._tasks.get(run_id)
        if task is None:
            if snapshot['state'] == 'NEEDS_ATTENTION':
                return await self.reconcile(run_id, cancel=True)
            return snapshot
        if task.done():
            return self.store.get(run_id)
        self._user_cancelled.add(run_id)
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
        if self.store.get(run_id)['state'] == 'PENDING':
            self.store.terminal(run_id, 'CANCELLED', error={'code': 'USER_CANCELLED_BEFORE_DISPATCH'})
        return self.store.get(run_id)

    async def reconcile(self, run_id, *, cancel=False):
        """Query saved invocations; close a stopped run without resubmission or continuation."""
        run = self.store.get(run_id)
        if run['state'] != 'NEEDS_ATTENTION' or run_id in self._tasks:
            return run
        unresolved = []
        calls = self.store.calls(run_id)
        # Runs produced by older stores only have CALL_ISSUED events: fail closed.
        recorded = {call['invocation_id'] for call in calls}
        after = 0
        while True:
            page = self.store.events(run_id, after=after, limit=1000)
            if not page:
                break
            for event in page:
                if event['kind'] == 'CALL_ISSUED' and event['payload']['invocation_id'] not in recorded:
                    unresolved.append(event['payload']['invocation_id'])
            after = page[-1]['seq']
        for call in calls:
            if call['state'] in ('COMPLETED', 'FAILED', 'CANCELLED'):
                continue
            request = call['request']
            adapter = self.adapters.get(request['adapter'])
            context = CallContext.from_dict(request['context'])
            action = None
            if adapter is not None and hasattr(adapter, 'reconcile'):
                try:
                    if cancel and hasattr(adapter, 'cancel_confirmed'):
                        await self._confirm_cancel(adapter, context, request['config'])
                    action = await adapter.reconcile(context, request['config'])
                except Exception:
                    pass
            if action and action.get('stopped') and action.get('state') in ('COMPLETED', 'FAILED', 'CANCELLED'):
                self.store.finish_call(call['invocation_id'], action['state'], (action.get('receipt') or {}).get('output'))
            else:
                unresolved.append(call['invocation_id'])
        self.store.event(run_id, 'RUN_RECONCILED', payload={'unresolved': unresolved, 'cancel_requested': cancel})
        if not unresolved:
            return self.store.resolve_run(run_id, 'CANCELLED' if cancel else 'FAILED',
                                          'RECONCILED_CANCELLED' if cancel else 'RECONCILED_STOPPED')
        return self.store.get(run_id)

    async def _sequence(self, run_id, revision, doc, name, nodes, inputs, inherited, prefix, local=None):
        steps = dict(inherited)
        for node in nodes:
            # Bound nested loop expansion and give timers/events a scheduling point.
            await asyncio.sleep(0)
            self._budgets[run_id] -= 1
            if self._budgets[run_id] < 0:
                raise CapabilityFailed('workflow node budget exceeded')
            path = prefix + '/' + node['id']
            self.store.event(run_id, 'NODE_STARTED', path, {'type': node['type']})
            try:
                output = await self._node(run_id, revision, doc, name, node, inputs, steps, path, local)
                if node['type'] != 'switch':
                    steps[node['id']] = bounded(output, path + '.output')
                self.store.event(run_id, 'NODE_COMPLETED', path, {'output': output})
            except (Exception, asyncio.CancelledError) as exc:
                known = isinstance(exc, (CapabilityFailed, ValidationError))
                state = 'NODE_INTERRUPTED' if isinstance(exc, asyncio.CancelledError) else (
                    'NODE_FAILED' if known else 'NODE_NEEDS_ATTENTION')
                self.store.event(run_id, state, path,
                                 {'code': type(exc).__name__})
                raise
        return steps

    async def _node(self, run_id, revision, doc, name, node, inputs, steps, path, local):
        def value(template):
            return resolve(template, inputs, steps, local)
        async def sequence(nodes, prefix=path, loop=local):
            return await self._sequence(run_id, revision, doc, name, nodes, inputs, steps, prefix, loop)
        async def block(container, prefix=path, loop=local):
            children = await sequence(container['steps'], prefix, loop)
            output = bounded(resolve(container['outputs'], inputs, children, loop), prefix + '.output')
            if 'output_schema' in container:
                validate_value(output, container['output_schema'], prefix + '.output')
            return output
        kind = node['type']
        if kind == 'switch':
            selector = value(node['value'])
            selected = next((i for i, case in enumerate(node['cases'])
                             if canonical(selector) == canonical(case['equals'])), None)
            branch = node['default'] if selected is None else node['cases'][selected]['steps']
            self.store.event(run_id, 'BRANCH_SELECTED', path,
                             {'case': 'default' if selected is None else selected, 'value': selector})
            await sequence(branch)
            return None
        if kind == 'wait_event':
            correlation = value(node['correlation'])
            schema = doc['workflows'][name]['events'][node['event']]
            def ready(cursor):
                self.store.event(run_id, 'EVENT_WAITING', path,
                                 {'event': node['event'], 'correlation': correlation,
                                  'after': cursor, 'timeout_s': node['timeout_s']})
            after = self._event_starts[run_id] if node.get('since') == 'run_start' else None
            event = await self._deadline(self.inbox.wait(node['event'], correlation, schema, on_ready=ready, after=after),
                                         node['timeout_s'])
            self.store.event(run_id, 'EVENT_RECEIVED', path,
                             {'event_id': event['event_id'], 'event_seq': event['seq']})
            return event['payload']
        if kind == 'scope':
            async def guarded():
                if 'interrupt' not in node:
                    return await block(node)
                interrupt = node['interrupt']
                correlation = value(interrupt['correlation'])
                schema = doc['workflows'][name]['events'][interrupt['event']]
                def ready(cursor):
                    self.store.event(run_id, 'INTERRUPT_WAITING', path,
                                     {'event': interrupt['event'], 'correlation': correlation, 'after': cursor})
                watcher = asyncio.create_task(self.inbox.wait(interrupt['event'], correlation, schema, on_ready=ready))
                body = asyncio.create_task(block(node))
                tasks = [watcher, body]
                try:
                    done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
                    if body in done:
                        # An unknown body result must not be hidden by an interrupt.
                        body.result()
                    if watcher in done:
                        event = watcher.result()
                        self.store.event(run_id, 'SCOPE_INTERRUPT_RECEIVED', path,
                                         {'event_id': event['event_id'], 'event_seq': event['seq']})
                        await self._stop([body])
                        raise WorkflowInterrupted('scope interrupted by correlated event')
                    return body.result()
                finally:
                    await self._stop(tasks)
            try:
                return await self._deadline(guarded(), node['timeout_s'])
            except WorkflowTimeout:
                handler = 'on_timeout'
                if handler not in node:
                    raise
            except WorkflowInterrupted:
                handler = 'on_interrupt'
                if handler not in node:
                    raise
            except CapabilityFailed:
                handler = 'on_error'
                if handler not in node:
                    raise
            self.store.event(run_id, 'SCOPE_HANDLED', path, {'handler': handler})
            output = await block(node[handler], path + '/' + handler)
            validate_value(output, node['output_schema'], path + '.output')
            return output
        if kind == 'parallel':
            branches = node['branches']
            tasks = [asyncio.create_task(block(branch, path + '/' + branch['id'])) for branch in branches]
            try:
                done, pending = await asyncio.wait(tasks, return_when=(
                    asyncio.FIRST_EXCEPTION if node['mode'] == 'all' else asyncio.FIRST_COMPLETED))
                # Unknown outcomes have priority even when several tasks finish together.
                for task in tasks:
                    if task in done and not task.cancelled() and isinstance(task.exception(), OutcomeUnknown):
                        raise task.exception()
                if node['mode'] == 'all':
                    for task in tasks:
                        if task in done:
                            task.result()
                    results = [task.result() for task in tasks]
                    return {branch['id']: result for branch, result in zip(branches, results)}
                index = next(i for i, task in enumerate(tasks) if task in done)
                result = tasks[index].result()
                await self._stop([task for task in tasks if task in pending])
                self.store.event(run_id, 'PARALLEL_SELECTED', path, {'branch': branches[index]['id']})
                return {'branch': branches[index]['id'], 'result': result}
            finally:
                await self._stop(tasks)
        if kind in ('foreach', 'repeat'):
            items = value(node['items']) if kind == 'foreach' else [None] * node['count']
            if len(items) > node.get('max_items', 100):
                raise CapabilityFailed('foreach input exceeds max_items')
            results = []
            for index, item in enumerate(items):
                loop = {'index': index, **({'item': item} if kind == 'foreach' else {})}
                prefix = path + '/' + str(index)
                children = await sequence(node['steps'], prefix, loop)
                output = bounded(resolve(node['outputs'], inputs, children, loop), prefix + '.output')
                validate_value(output, node['output_schema'], prefix + '.output')
                results.append(output)
                bounded(results, path + '.output')
                self.store.event(run_id, 'LOOP_ITERATION', prefix, {'index': index, 'output': output})
                if 'until' in node:
                    condition = node['until']
                    matches = canonical(resolve(condition['value'], inputs, children, loop)) == canonical(
                        resolve(condition['equals'], inputs, children, loop))
                    if matches != condition.get('negate', False):
                        return output if node.get('collect') == 'last' else results
            if 'until' in node:
                raise LoopExhausted('repeat condition not met within count')
            return results[-1] if node.get('collect') == 'last' else results
        payload = bounded(value(node['inputs']), path + '.input')
        if kind == 'subflow':
            return await self._flow(run_id, revision, doc, node['workflow'], payload, path)
        binding = doc['bindings']['capabilities'][node['capability']]
        contract = doc['capabilities']['capabilities'][node['capability']]
        validate_value(payload, contract['input_schema'], path + '.input')
        invocation_id = 'wf_' + hashlib.sha256((run_id + ':' + path).encode()).hexdigest()[:48]
        context = CallContext(run_id, revision, path, invocation_id, node.get('timeout_s', 60),
                              tuple(binding.get('devices', [])), canonical(binding.get('resources', {})))
        self.store.begin_call(context, binding['adapter'], binding['config'], payload, node['capability'])
        try:
            output = await self._invoke(self.adapters[binding['adapter']], context, binding['config'], payload)
            output = bounded(output, path + '.output')
            validate_value(output, contract['output_schema'], path + '.output')
        except (asyncio.CancelledError, WorkflowTimeout):
            self.store.finish_call(invocation_id, 'CANCELLED')
            raise
        except (CapabilityFailed, ValidationError):
            self.store.finish_call(invocation_id, 'FAILED')
            raise
        except BaseException:
            self.store.finish_call(invocation_id, 'UNKNOWN')
            raise
        self.store.finish_call(invocation_id, 'COMPLETED', output)
        return output
