"""Daemon-owned workflow service. Trusted deployments register code, workflows register data."""
import argparse
import asyncio
import json
import os
from pathlib import Path
import sys

from . import (ActionController, ManagedActionAdapter, ManagedTarget, RunStore,
               WorkflowRuntime, compile_workflow)
from .__main__ import load
from .deployment import Deployment
from .contracts import object_fields
from .local_rpc import MAX_FRAME, VERSION, encode, read, request, serve_connection, reply_bytes


class WorkerProxy:
    def __init__(self, deployment, target):
        self.deployment, self.target = deployment, target
        self.path = deployment.worker_socket(target)
        self.identity = deployment.worker_identity(target)
        self.process = None
        self._launch_lock = asyncio.Lock()

    async def ready(self):
        async with self._launch_lock:
            return await self._ready()

    async def _ready(self):
        try:
            info = await request(self.path, 'ping', timeout=.5)
        except (OSError, asyncio.TimeoutError):
            log = open(str(self.path) + '.log', 'ab', buffering=0)
            root = str(Path(__file__).resolve().parents[1])
            env = dict(os.environ)
            env['PYTHONPATH'] = root + os.pathsep + env.get('PYTHONPATH', '')
            try:
                self.process = await asyncio.create_subprocess_exec(
                    sys.executable, '-m', 'workflow.worker', '--config', str(self.deployment.path), '--target', self.target,
                    stdin=asyncio.subprocess.DEVNULL, stdout=log, stderr=log, env=env,
                    start_new_session=True)
            finally:
                log.close()
            for _ in range(100):
                if self.process.returncode is not None:
                    raise RuntimeError('managed Worker failed; inspect ' + str(self.path) + '.log')
                try:
                    info = await request(self.path, 'ping', timeout=.2)
                    break
                except (OSError, asyncio.TimeoutError):
                    await asyncio.sleep(.02)
            else:
                raise RuntimeError('managed Worker startup timed out')
        if info['identity'] != self.identity:
            raise RuntimeError('resident Worker deployment/code differs; stop and resolve its actions before upgrading')
        return info

    async def execute(self, context, inputs):
        return await request(self.path, 'execute', {'invocation_id': context.invocation_id,
                             'target': self.target, 'identity': self.identity, 'inputs': inputs,
                             'context': context.call.to_dict(), 'grants': context.grants,
                             'resource_facts': context.resource_facts}, timeout=None)

    async def _control(self, method, invocation_id):
        try:
            return await request(self.path, method, {'invocation_id': invocation_id})
        except OSError:
            # Recreate the query endpoint, never resend execute after a lost connection.
            await self.ready()
            return await request(self.path, method, {'invocation_id': invocation_id})

    async def query(self, invocation_id):
        return await self._control('query', invocation_id)

    async def cancel(self, invocation_id):
        return await self._control('cancel', invocation_id)

    async def close(self):
        try:
            info = await request(self.path, 'ping', timeout=.5)
            if info['identity'] != self.identity:
                return {'unresolved': ['WORKER_IDENTITY_MISMATCH']}
            result = await request(self.path, 'shutdown', timeout=2)
            if not result['unresolved'] and self.process:
                await asyncio.wait_for(self.process.wait(), 2)
            return result
        except (OSError, RuntimeError, asyncio.TimeoutError):
            return {'unresolved': ['WORKER_UNREACHABLE']}


class WorkflowService:
    def __init__(self, config):
        self.deployment = Deployment(config)
        self.store = RunStore(self.deployment.state / 'runs.sqlite')
        self.manager = self.controller = self.runtime = self.server = None
        self.workers, self.definitions = {}, {}
        self.closing = False
        self.ready = False

    async def open(self):
        try:
            self.manager, catalog = self.deployment.resource_catalog(metadata_only=True)
            targets = {}
            for name in self.deployment.doc['targets']:
                entry = self.deployment.target(name)
                worker = WorkerProxy(self.deployment, name)
                self.workers[name] = worker
                targets[name] = ManagedTarget(worker, entry['input_schema'], entry['output_schema'],
                                             tuple(entry.get('devices', [])), tuple(entry.get('resources', [])), entry['version'])
            self.controller = ActionController(self.store, targets, resources=catalog,
                                stop_timeout_s=self.deployment.doc.get('stop_timeout_s', 1))
            self.runtime = WorkflowRuntime(self.store, {'managed_action': ManagedActionAdapter(self.controller)})
            for name, entry in self.deployment.doc['workflows'].items():
                object_fields(entry, {'workflow', 'capabilities', 'bindings'}, {'subflows'}, 'deployment.workflow')
                compiled = compile_workflow(load(self.deployment.file(entry['workflow'])),
                                           load(self.deployment.file(entry['capabilities'])),
                                           load(self.deployment.file(entry['bindings'])),
                                           [load(self.deployment.file(p)) for p in entry.get('subflows', [])])
                self.runtime.validate(compiled)
                self.definitions[name] = compiled
            path = self.deployment.authority_socket
            path.unlink(missing_ok=True)  # RunStore's exclusive lock proves no live coordinator owns this directory.
            self.server = await asyncio.start_unix_server(
                lambda r, w: serve_connection(r, w, self.dispatch), path=str(path), limit=MAX_FRAME)
            os.chmod(path, 0o600)
            for worker in self.workers.values():
                await worker.ready()
            self.ready = True
            return self
        except BaseException:
            await self.close()
            raise

    async def dispatch(self, method, params):
        contracts = {
            'verify': ({'invocation_id', 'grants', 'devices'}, set()),
            'definitions': (set(), set()), 'devices': (set(), set()),
            'start': ({'workflow', 'input', 'request_key'}, set()),
            'get': ({'run_id'}, set()), 'list': (set(), {'limit'}),
            'cancel': ({'run_id'}, set()), 'reconcile': ({'run_id'}, {'cancel'}),
            'publish': ({'event', 'correlation', 'payload', 'event_id'}, {'ttl_s'}),
            'events': ({'run_id'}, {'after', 'limit'}), 'calls': ({'run_id'}, set()),
        }
        if method not in contracts:
            raise ValueError('unknown workflow service method')
        required, optional = contracts[method]
        object_fields(params, required, optional, 'workflow.' + method)
        if method == 'reconcile' and type(params.get('cancel', False)) is not bool:
            raise ValueError('reconcile.cancel must be boolean')
        if method == 'verify':
            if self.closing:
                raise RuntimeError('coordinator is closing')
            action = self.controller.authority.action(params['invocation_id'])
            if action is None or action['state'] != 'RUNNING' or action['stopped'] or action['cancel_requested']:
                raise RuntimeError('action is not authorized to issue device commands')
            if set(params['devices']) != set(action['request']['context']['devices']):
                raise RuntimeError('device list differs from admitted action')
            self.controller.authority.verify(params['invocation_id'], params['grants'], params['devices'])
            return {'valid': True}
        if self.closing or not self.ready:
            raise RuntimeError('workflow service is closing or starting')
        if method == 'definitions':
            return [{'id': name, 'revision': doc.revision} for name, doc in self.definitions.items()]
        if method == 'start':
            rid = self.runtime.start(self.definitions[params['workflow']], params['input'], request_key=params['request_key'])
            return self.store.get(rid)
        if method == 'get':
            return self.store.get(params['run_id'])
        if method == 'list':
            return self.store.list(params.get('limit', 50))
        if method == 'cancel':
            return await self.runtime.cancel(params['run_id'])
        if method == 'reconcile':
            return await self.runtime.reconcile(params['run_id'], cancel=params.get('cancel', False))
        if method == 'publish':
            return self.runtime.publish_event(params['event'], params['correlation'], params['payload'],
                        event_id=params['event_id'], ttl_s=params.get('ttl_s', 60))
        if method == 'events':
            cursor = params.get('after', 0)
            items = self.store.events(params['run_id'], after=cursor, limit=params.get('limit', 50))
            return {'events': items, 'next_cursor': items[-1]['seq'] if items else cursor}
        if method == 'calls':
            return self.store.calls(params['run_id'])
        if method == 'devices':
            return self.controller.authority.held()
        raise ValueError('unknown workflow service method')

    async def close(self):
        if self.closing:
            return {'unresolved': []}
        self.closing = True
        if self.runtime:
            await self.runtime.close()
        result = await self.controller.close() if self.controller else {'unresolved': []}
        for worker in self.workers.values():
            await worker.close()
        if self.server:
            self.server.close()
            await self.server.wait_closed()
            self.deployment.authority_socket.unlink(missing_ok=True)
        # Process exit retains unresolved durable claims. No worker is killed to infer a stop.
        if self.controller:
            jobs = list(self.controller._jobs.values())
            for job in jobs:
                job.cancel()  # Detach RPC observers; this does not assert device stop.
            if jobs:
                await asyncio.gather(*jobs, return_exceptions=True)
        if self.manager:
            self.manager.close()
        self.store.close()
        return result


async def stdio(config, output):
    service = await WorkflowService(config).open()
    reader = asyncio.StreamReader(limit=MAX_FRAME)
    protocol = asyncio.StreamReaderProtocol(reader)
    await asyncio.get_running_loop().connect_read_pipe(lambda: protocol, sys.stdin.buffer)
    output.write(encode({'success': True, 'data': {'ready': True}}))
    output.flush()
    try:
        while True:
            try:
                message = await read(reader)
            except ValueError:
                break
            try:
                if message.get('schema_version') != VERSION:
                    raise ValueError('invalid workflow RPC version')
                if message['method'] == 'shutdown':
                    reply = {'success': True, 'data': await service.close()}
                    output.write(reply_bytes(reply))
                    output.flush()
                    break
                result = await service.dispatch(message['method'], message['params'])
                reply = {'success': True, 'data': result}
            except Exception as exc:
                reply = {'success': False, 'error': str(exc)}
            output.write(reply_bytes(reply))
            output.flush()
    finally:
        if not service.closing:
            await service.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--config', required=True)
    args = parser.parse_args()
    os.umask(0o077)
    output = os.fdopen(os.dup(sys.stdout.fileno()), 'wb', buffering=0)
    sys.stdout = sys.stderr
    try:
        asyncio.run(stdio(args.config, output))
    except Exception as exc:
        output.write(encode({'success': False, 'error': str(exc)}))
        raise


if __name__ == '__main__':
    main()
