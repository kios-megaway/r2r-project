"""Persistent invocation ledger and exclusive device grants; no lease expiry unlock."""
import json
import re

from .adapters import CapabilityFailed, OutcomeUnknown
from .contracts import canonical

DEVICE_ID = re.compile(r'^[A-Za-z][A-Za-z0-9_.:/-]{0,127}$')
TERMINAL = {'COMPLETED', 'FAILED', 'CANCELLED'}


class DeviceBusy(CapabilityFailed):
    pass


class DeviceAuthority:
    def __init__(self, store):
        if getattr(store, '_device_authority', None) is not None:
            raise ValueError('reuse the device authority already attached to this store')
        self.store = store
        with store.db:
            store.db.executescript('''
                CREATE TABLE IF NOT EXISTS workflow_authority (
                    id INTEGER PRIMARY KEY CHECK(id=1), generation INTEGER NOT NULL, serial INTEGER NOT NULL);
                INSERT OR IGNORE INTO workflow_authority VALUES(1,0,0);
                CREATE TABLE IF NOT EXISTS workflow_devices (
                    device TEXT PRIMARY KEY, invocation_id TEXT NOT NULL, generation INTEGER NOT NULL,
                    fence INTEGER NOT NULL);
                CREATE TABLE IF NOT EXISTS workflow_actions (
                    invocation_id TEXT PRIMARY KEY, request TEXT NOT NULL, state TEXT NOT NULL,
                    stopped INTEGER NOT NULL DEFAULT 0, receipt TEXT, cancel_requested INTEGER NOT NULL DEFAULT 0);
            ''')
            store.db.execute('UPDATE workflow_authority SET generation=generation+1 WHERE id=1')
            self.generation = store.db.execute('SELECT generation FROM workflow_authority WHERE id=1').fetchone()[0]
            store.db.execute("UPDATE workflow_actions SET state='UNKNOWN' WHERE stopped=0")
        store._device_authority = self

    def acquire(self, invocation_id, devices):
        if any(not isinstance(d, str) or not DEVICE_ID.fullmatch(d) for d in devices):
            raise ValueError('invalid device identifier')
        with self.store.db:
            for device in devices:
                if self.store.db.execute('SELECT 1 FROM workflow_devices WHERE device=?', (device,)).fetchone():
                    raise DeviceBusy('device is occupied: ' + device)
            self.store.db.execute('UPDATE workflow_authority SET serial=serial+1 WHERE id=1')
            fence = self.store.db.execute('SELECT serial FROM workflow_authority WHERE id=1').fetchone()[0]
            grants = []
            for device in sorted(devices):
                self.store.db.execute('INSERT INTO workflow_devices VALUES(?,?,?,?)',
                                      (device, invocation_id, self.generation, fence))
                grants.append({'device': device, 'invocation_id': invocation_id,
                               'generation': self.generation, 'fence': fence})
            return grants

    def verify(self, invocation_id, grants, devices):
        if {g.get('device') for g in grants} != set(devices) or len(grants) != len(devices):
            raise OutcomeUnknown('device grants do not match the action')
        for grant in grants:
            row = self.store.db.execute('SELECT * FROM workflow_devices WHERE device=?',
                                        (grant['device'],)).fetchone()
            if (row is None or dict(row) != grant or grant['invocation_id'] != invocation_id
                    or grant['generation'] != self.generation):
                raise OutcomeUnknown('device grant is stale or belongs to another invocation')

    def release(self, invocation_id):
        # Only the authoritative controller calls this after a terminal stopped receipt.
        row = self.action(invocation_id)
        if row is None or not row['stopped'] or row['state'] not in TERMINAL:
            raise OutcomeUnknown('device release requires a confirmed terminal stopped receipt')
        with self.store.db:
            self.store.db.execute('DELETE FROM workflow_devices WHERE invocation_id=?', (invocation_id,))

    def held(self):
        return [dict(row) for row in self.store.db.execute('SELECT * FROM workflow_devices ORDER BY device')]

    def begin(self, invocation_id, request):
        encoded = canonical(request)
        with self.store.db:
            old = self.store.db.execute('SELECT * FROM workflow_actions WHERE invocation_id=?',
                                        (invocation_id,)).fetchone()
            if old is not None:
                if old['request'] != encoded:
                    raise ValueError('invocation ID already exists with a different request')
                return False
            self.store.db.execute("INSERT INTO workflow_actions(invocation_id,request,state) VALUES(?,?,'PREPARING')",
                                  (invocation_id, encoded))
        return True

    def action(self, invocation_id):
        row = self.store.db.execute('SELECT * FROM workflow_actions WHERE invocation_id=?',
                                    (invocation_id,)).fetchone()
        if row is None:
            return None
        result = dict(row)
        result['request'] = json.loads(result['request'])
        result['receipt'] = json.loads(result['receipt']) if result['receipt'] else None
        result['stopped'] = bool(result['stopped'])
        return result

    def update(self, invocation_id, state, receipt=None):
        with self.store.db:
            old = self.action(invocation_id)
            if old is None:
                raise KeyError(invocation_id)
            if old['stopped']:
                return old
            stopped = receipt is not None and receipt['stopped'] and state in TERMINAL
            self.store.db.execute('UPDATE workflow_actions SET state=?,stopped=?,receipt=? WHERE invocation_id=?',
                                  (state, int(stopped), canonical(receipt), invocation_id))
        return self.action(invocation_id)

    def settle(self, invocation_id, result):
        """Receipt and unlock commit together; a crash cannot leave an acknowledged orphan claim."""
        with self.store.db:
            old = self.action(invocation_id)
            if old is None:
                raise KeyError(invocation_id)
            if old['stopped']:
                return old
            stopped = result['stopped'] and result['status'] in TERMINAL
            self.store.db.execute('UPDATE workflow_actions SET state=?,stopped=?,receipt=? WHERE invocation_id=?',
                                  (result['status'], int(stopped), canonical(result), invocation_id))
            if stopped:
                self.store.db.execute('DELETE FROM workflow_devices WHERE invocation_id=?', (invocation_id,))
            ctx = old['request']['context']
            self.store._event(ctx['run_id'], 'ACTION_RECEIPT', ctx['node_path'],
                              {'invocation_id': invocation_id, 'receipt': result})
        return self.action(invocation_id)

    def request_cancel(self, invocation_id):
        with self.store.db:
            self.store.db.execute('UPDATE workflow_actions SET cancel_requested=1 WHERE invocation_id=?',
                                  (invocation_id,))
