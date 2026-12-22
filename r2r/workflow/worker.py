"""Resident Python managed-action Worker, isolated from legacy Task Workers."""
import argparse
import asyncio
import fcntl
import json
import os
import sqlite3

from .adapters import CallContext
from .contracts import bounded, canonical, validate_value
from .deployment import Deployment
from .local_rpc import request, request_sync, serve_connection
from .managed_actions import receipt
from .managed_store import TERMINAL


class WorkerContext:
    def __init__(self, deployment, value, leases, facts):
        self.call = CallContext.from_dict(value['context'])
        self.invocation_id = self.call.invocation_id
        self.grants = value['grants']
        self.resource_facts = facts
        self._leases, self._authority = leases, deployment.authority_socket

    def resource(self, alias):
        return self._leases[alias].value

    def verify_authority(self):
        request_sync(self._authority, 'verify', {'invocation_id': self.invocation_id,
                     'grants': self.grants, 'devices': list(self.call.devices)})


class ActionWorker:
    def __init__(self, deployment, target):
        self.deployment, self.target = deployment, target
        self.entry = deployment.target(target)
        self.identity = deployment.worker_identity(target)
        self.path = deployment.worker_socket(target)
        self.lock = open(str(self.path) + '.lock', 'a+b')
        fcntl.flock(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.db = sqlite3.connect(str(self.path) + '.sqlite')
        os.chmod(str(self.path) + '.sqlite', 0o600)
        self.db.row_factory = sqlite3.Row
        self.db.executescript('''PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;
            CREATE TABLE IF NOT EXISTS calls(id TEXT PRIMARY KEY, request TEXT NOT NULL, receipt TEXT NOT NULL);
            CREATE TABLE IF NOT EXISTS conflicts(id TEXT, receipt TEXT NOT NULL);
        ''')
        self.manager, self.catalog = deployment.resource_catalog()
        self.backend = deployment.factory(self.entry['factory'])(self.entry.get('options', {}))
        for name in ('execute', 'query', 'cancel'):
            if not asyncio.iscoroutinefunction(getattr(self.backend, name, None)):
                raise ValueError('managed primitive requires async execute/query/cancel')
        self.jobs, self.leases, self.preparing, self.cancelled = {}, {}, set(), set()
        self.stopping = asyncio.Event()
        self.closing = False

    def current(self, aid):
        row = self.db.execute('SELECT * FROM calls WHERE id=?', (aid,)).fetchone()
        return dict(row) if row else None

    def checked(self, aid, value):
        value = bounded(value, 'worker.receipt')
        if (not isinstance(value, dict) or set(value) != {'schema_version', 'invocation_id', 'status', 'output', 'stopped'}
                or value['schema_version'] != 'r2r.action.receipt.v1' or value['invocation_id'] != aid
                or value['status'] not in TERMINAL | {'UNKNOWN', 'RUNNING'}
                or type(value['stopped']) is not bool or value['stopped'] != (value['status'] in TERMINAL)):
            raise ValueError('invalid or uncorrelated worker receipt')
        if value['status'] == 'COMPLETED':
            validate_value(value['output'], self.entry['output_schema'], 'worker.output')
        return value

    def settle(self, aid, value):
        value = self.checked(aid, value)
        old = json.loads(self.current(aid)['receipt'])
        if old['stopped']:
            if old != value:
                with self.db:
                    self.db.execute('INSERT INTO conflicts VALUES(?,?)', (aid, canonical(value)))
            return old
        with self.db:
            self.db.execute('UPDATE calls SET receipt=? WHERE id=?', (canonical(value), aid))
        if value['stopped']:
            for lease in self.leases.pop(aid, {}).values():
                lease.close()
        return value

    async def perform(self, aid, value):
        dispatched = False
        try:
            self.preparing.add(aid)
            leases, facts = await asyncio.to_thread(self.catalog.acquire, value['context'].get('resources', {}))
            self.leases[aid] = leases
            self.preparing.discard(aid)
            if aid in self.cancelled:
                return self.settle(aid, receipt(aid, 'CANCELLED', stopped=True))
            if facts != value['resource_facts']:
                raise ValueError('Worker resources differ from coordinator pins or loader versions')
            context = WorkerContext(self.deployment, value, leases, facts)
            # Always confirm immediately before entering developer code.
            await request(self.deployment.authority_socket, 'verify', {'invocation_id': aid,
                          'grants': value['grants'], 'devices': list(context.call.devices)})
            dispatched = True
            result = await self.backend.execute(context, value['inputs'])
            return self.settle(aid, result)
        except asyncio.CancelledError:
            raise
        except Exception:
            return self.settle(aid, receipt(aid, 'UNKNOWN' if dispatched else 'FAILED', stopped=not dispatched))
        finally:
            self.preparing.discard(aid)

    async def stop_or_query(self, aid, cancel):
        row = self.current(aid)
        if row is None:
            return receipt(aid, 'UNKNOWN')
        if json.loads(row['request']).get('identity') != self.identity:
            return receipt(aid, 'UNKNOWN')
        old = json.loads(row['receipt'])
        if old['stopped']:
            return old
        if aid in self.preparing:
            if cancel:
                self.cancelled.add(aid)
            return old
        value = self.checked(aid, await (self.backend.cancel(aid) if cancel else self.backend.query(aid)))
        job = self.jobs.get(aid)
        if value['stopped'] and job is not None and not job.done():
            job.cancel()
            done, _ = await asyncio.wait({job}, timeout=.2)
            if not done:
                return receipt(aid, 'UNKNOWN')
        return self.settle(aid, value)

    async def dispatch(self, method, value):
        if method == 'ping':
            return {'identity': self.identity, 'target': self.target, 'pid': os.getpid(), 'version': self.entry['version']}
        if method == 'shutdown':
            self.closing = True
            unresolved = [r['id'] for r in self.db.execute('SELECT * FROM calls') if not json.loads(r['receipt'])['stopped']]
            if unresolved:
                self.closing = False
                return {'unresolved': unresolved}
            self.stopping.set()
            return {'unresolved': []}
        aid = value.get('invocation_id')
        if not isinstance(aid, str) or not 1 <= len(aid) <= 256:
            raise ValueError('invocation_id is required')
        if method in ('query', 'cancel'):
            return await self.stop_or_query(aid, method == 'cancel')
        if method != 'execute' or self.closing:
            raise ValueError('unsupported method or Worker is closing')
        if value.get('identity') != self.identity or value.get('target') != self.target:
            raise ValueError('Worker implementation identity mismatch')
        validate_value(value['inputs'], self.entry['input_schema'], 'worker.input')
        if value['context']['invocation_id'] != aid or set(value['context']['devices']) != set(self.entry.get('devices', [])):
            raise ValueError('Worker call identity or device set mismatch')
        if set(value['context']['resources']) != set(self.entry.get('resources', [])):
            raise ValueError('Worker resource aliases mismatch')
        row = self.current(aid)
        if row:
            if row['request'] != canonical(value):
                raise ValueError('invocation ID request conflict')
            # Durable adtask is never replayed after a process crash.
            job = self.jobs.get(aid)
            return await asyncio.shield(job) if job else json.loads(row['receipt'])
        # No await between this adtask and registering the independent action job.
        with self.db:
            self.db.execute('INSERT INTO calls VALUES(?,?,?)', (aid, canonical(value), canonical(receipt(aid, 'UNKNOWN'))))
        job = asyncio.create_task(self.perform(aid, value))
        self.jobs[aid] = job
        def completed(task):
            self.jobs.pop(aid, None)
            self.cancelled.discard(aid)
            if not task.cancelled():
                task.exception()
        job.add_done_callback(completed)
        return await asyncio.shield(job)

    async def run(self):
        self.path.unlink(missing_ok=True)
        server = await asyncio.start_unix_server(
            lambda r, w: serve_connection(r, w, self.dispatch), path=str(self.path), limit=2 * 1048576)
        os.chmod(self.path, 0o600)
        try:
            async with server:
                await self.stopping.wait()
                await asyncio.sleep(.05)  # Allow the shutdown acknowledgement to drain.
        finally:
            self.path.unlink(missing_ok=True)
            self.manager.close()
            self.db.close()
            self.lock.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--config', required=True)
    parser.add_argument('--target', required=True)
    args = parser.parse_args()
    os.umask(0o077)
    # Developer stdout is never a protocol stream.
    asyncio.run(ActionWorker(Deployment(args.config), args.target).run())


if __name__ == '__main__':
    main()
