"""Bounded, correlated, future-event waits on a persistent signal inbox."""
import asyncio
import time

from .contracts import bounded, canonical, identifier, validate_value


class EventInboxFull(RuntimeError):
    pass


class AdmissionBusy(RuntimeError):
    pass


class EventInbox:
    def __init__(self, store, *, capacity=1000, clock=time.time):
        if type(capacity) is not int or not 1 <= capacity <= 10000:
            raise ValueError('event capacity must be 1..10000')
        self.store, self.capacity, self.clock = store, capacity, clock
        self._waiters = set()

    def publish(self, name, correlation, payload, *, event_id, ttl_s=60):
        identifier(name, 'event.name')
        identifier(event_id, 'event.event_id')
        if not isinstance(correlation, str) or not 1 <= len(correlation) <= 128:
            raise ValueError('event correlation must be a string of length 1..128')
        if type(ttl_s) not in (int, float) or not 0 < ttl_s <= 3600:
            raise ValueError('event TTL must be 0 < ttl_s <= 3600')
        payload = bounded(payload, 'event.payload')
        now = self.clock()
        with self.store.db:
            self.store.db.execute('DELETE FROM signals WHERE expires<=?', (now,))
            old = self.store.db.execute('SELECT * FROM signals WHERE event_id=?', (event_id,)).fetchone()
            if old is not None:
                if (old['name'], old['correlation'], old['payload']) != (name, correlation, canonical(payload)):
                    raise ValueError('event_id already exists with different content')
                # A duplicate never extends TTL or wakes a future-only waiter.
                return self._decode(old), False
            count = self.store.db.execute('SELECT count(*) FROM signals').fetchone()[0]
            if count >= self.capacity:
                raise EventInboxFull('event inbox capacity exceeded; event was not accepted')
            seq = self.store.db.execute(
                'INSERT INTO signals(event_id,name,correlation,payload,expires) VALUES (?,?,?,?,?)',
                (event_id, name, correlation, canonical(payload), now + ttl_s)).lastrowid
            row = self.store.db.execute('SELECT * FROM signals WHERE seq=?', (seq,)).fetchone()
        for waiter in self._waiters:
            waiter.set()
        return self._decode(row), True

    @staticmethod
    def _decode(row):
        import json
        value = dict(row)
        value['payload'] = json.loads(value['payload'])
        return value

    def get(self, event_id):
        row = self.store.db.execute('SELECT * FROM signals WHERE event_id=? AND expires>?',
                                    (event_id, self.clock())).fetchone()
        if row is None:
            raise ValueError('event does not exist or has expired')
        return self._decode(row)

    def position(self):
        return self.store.db.execute('SELECT coalesce(max(seq),0) FROM signals').fetchone()[0]

    async def wait(self, name, correlation, schema, *, on_ready, after=None):
        """Broadcast to current matching waits; never consume another visitor's event."""
        if not isinstance(correlation, str) or not 1 <= len(correlation) <= 128:
            raise ValueError('event correlation must be a string of length 1..128')
        cursor = self.position() if after is None else after
        wake = asyncio.Event()
        self._waiters.add(wake)
        try:
            on_ready(cursor)
            while True:
                # clear/query/wait contain no await between clear and query.
                wake.clear()
                row = self.store.db.execute(
                    'SELECT * FROM signals WHERE seq>? AND name=? AND correlation=? AND expires>? '
                    'ORDER BY seq LIMIT 1', (cursor, name, correlation, self.clock())).fetchone()
                if row is not None:
                    event = self._decode(row)
                    validate_value(event['payload'], schema, 'event.' + name + '.payload')
                    return event
                await wake.wait()
        finally:
            self._waiters.discard(wake)
