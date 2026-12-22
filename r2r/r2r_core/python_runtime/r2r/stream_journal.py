"""Durable admitted-frame ledger for a logical replicated Stream.

Transactions precede dispatch and publication. Publication is at-least-once:
transport delivery and a SQLite commit cannot form one atomic transaction.
"""
import hashlib
import json
import os
import sqlite3
import tempfile
import uuid
from pathlib import Path


class StreamJournal:
    def __init__(self, directory, identity):
        root = Path(directory)
        root.mkdir(mode=0o700, parents=True, exist_ok=True)
        name = hashlib.sha256(identity.encode()).hexdigest() + '.sqlite3'
        path = root / name
        fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o600)
        try:
            os.fchmod(fd, 0o600)
        finally:
            os.close(fd)
        self.db = sqlite3.connect(str(path), check_same_thread=False)
        self.db.execute('PRAGMA journal_mode=WAL')
        self.db.execute('PRAGMA synchronous=FULL')
        self.db.executescript('''
            CREATE TABLE IF NOT EXISTS meta (id INTEGER PRIMARY KEY CHECK(id=1), value TEXT NOT NULL);
            CREATE TABLE IF NOT EXISTS frames (seq INTEGER PRIMARY KEY, item TEXT NOT NULL,
                                               input BLOB NOT NULL, terminal BLOB);
            CREATE TABLE IF NOT EXISTS changes (revision INTEGER PRIMARY KEY, record BLOB NOT NULL);
            CREATE TABLE IF NOT EXISTS progress (id INTEGER PRIMARY KEY CHECK(id=1), revision INTEGER NOT NULL);
        ''')
        with self.db:
            self.db.execute('INSERT OR IGNORE INTO progress VALUES (1,?)',
                            (self.db.execute('PRAGMA user_version').fetchone()[0],))
        self.revision = int(self.db.execute('SELECT revision FROM progress WHERE id=1').fetchone()[0])
        self.directory = root
        self.incoming = None
        self.installed_seed = None

    def append(self, record, keep_change=True):
        self.apply(self.revision + 1, record, keep_change=keep_change)
        return self.revision

    def apply(self, revision, record, keep_change=True):
        from .replica_stream import unpack
        if revision <= self.revision:
            return
        if revision != self.revision + 1:
            raise ValueError('Stream journal revision gap')
        header, payloads = unpack(record)
        if header.get('meta_payload') is True:
            if not payloads:
                raise ValueError('missing Stream journal metadata')
            meta, payloads = json.loads(payloads[0]), payloads[1:]
        else:
            meta = header['meta']
        with self.db:
            kind = header['kind']
            if kind == 'accept':
                self.db.execute('INSERT INTO frames VALUES (?,?,?,NULL)',
                                (header['item']['sequence'], json.dumps(header['item']), payloads[0]))
            elif kind == 'settle':
                self.db.execute('UPDATE frames SET terminal=? WHERE seq=?', (payloads[0], header['sequence']))
            elif kind == 'emit':
                self.db.execute('DELETE FROM frames WHERE seq=?', (header['sequence'],))
            elif kind != 'meta':
                raise ValueError('unknown Stream journal record')
            self.db.execute('INSERT OR REPLACE INTO meta VALUES (1,?)', (json.dumps(meta),))
            if keep_change:
                self.db.execute('INSERT INTO changes VALUES (?,?)', (revision, record))
            self.db.execute('UPDATE progress SET revision=? WHERE id=1', (revision,))
        self.revision = revision

    def read(self):
        row = self.db.execute('SELECT value FROM meta WHERE id=1').fetchone()
        meta = json.loads(row[0]) if row else None
        frames = [(json.loads(item), bytes(raw), bytes(terminal) if terminal is not None else None)
                  for item, raw, terminal in self.db.execute('SELECT item,input,terminal FROM frames ORDER BY seq')]
        return meta, frames

    def changes(self, after, limit=8):
        return [(int(rev), bytes(raw)) for rev, raw in self.db.execute(
            'SELECT revision,record FROM changes WHERE revision>? ORDER BY revision LIMIT ?', (after, limit))]

    def prune(self, acknowledged):
        with self.db:
            self.db.execute('DELETE FROM changes WHERE revision<=?', (acknowledged,))

    def checkpoint(self):
        return JournalCheckpoint(self)

    def reset_transfer(self):
        if self.incoming is not None:
            self.incoming['file'].close()
            self.incoming['temporary'].cleanup()
            self.incoming = None
        self.installed_seed = None

    def receive_checkpoint(self, header, payload):
        seed, index, size = header['seed'], header['chunk'], header['bytes']
        revision = header['revision']
        if (not isinstance(seed, str) or len(seed) != 32 or type(index) is not int or index < 0
                or type(size) is not int or not 0 < size <= 8 * 1024**3
                or type(revision) is not int or revision < 0):
            raise ValueError('invalid Stream checkpoint chunk')
        count = (size + JournalCheckpoint.CHUNK_BYTES - 1) // JournalCheckpoint.CHUNK_BYTES
        if index >= count or len(payload) != min(JournalCheckpoint.CHUNK_BYTES, size-index*JournalCheckpoint.CHUNK_BYTES):
            raise ValueError('invalid Stream checkpoint chunk size')
        identity = (seed, revision, size)
        if self.installed_seed == identity:
            return count, True
        if self.incoming is None or self.incoming['identity'] != identity:
            if index != 0:
                return 0, False
            self.reset_transfer()
            temporary = tempfile.TemporaryDirectory(prefix='.checkpoint-', dir=self.directory)
            self.incoming = dict(identity=identity, next=0, temporary=temporary,
                                 file=open(Path(temporary.name) / 'seed.sqlite3', 'w+b'))
        incoming = self.incoming
        if index != incoming['next']:
            return incoming['next'], False
        incoming['file'].write(payload)
        incoming['next'] += 1
        if incoming['next'] < count:
            return incoming['next'], False
        incoming['file'].flush()
        os.fsync(incoming['file'].fileno())
        # Install all tables in one transaction; incomplete transfers never alter live state.
        self.db.execute('ATTACH DATABASE ? AS seed', (incoming['file'].name,))
        try:
            if self.db.execute('PRAGMA seed.quick_check').fetchone()[0] != 'ok':
                raise ValueError('corrupt Stream checkpoint')
            if self.db.execute('SELECT revision FROM seed.progress WHERE id=1').fetchone()[0] != revision:
                raise ValueError('Stream checkpoint revision mismatch')
            with self.db:
                self.db.execute('DELETE FROM frames')
                self.db.execute('DELETE FROM meta')
                self.db.execute('DELETE FROM changes')
                self.db.execute('INSERT INTO frames SELECT * FROM seed.frames')
                self.db.execute('INSERT INTO meta SELECT * FROM seed.meta')
                self.db.execute('UPDATE progress SET revision=? WHERE id=1', (revision,))
            self.revision = revision
        finally:
            self.db.execute('DETACH DATABASE seed')
            self.reset_transfer()
        self.installed_seed = identity
        return count, True

    def close(self):
        self.reset_transfer()
        self.db.close()


class JournalCheckpoint:
    """Disk-backed SQLite snapshot with one bounded chunk in flight."""
    CHUNK_BYTES = 512 * 1024

    def __init__(self, journal):
        self.temporary = tempfile.TemporaryDirectory(prefix='.checkpoint-', dir=journal.directory)
        path = Path(self.temporary.name) / 'seed.sqlite3'
        snapshot = sqlite3.connect(str(path))
        try:
            journal.db.backup(snapshot)
            snapshot.execute('DELETE FROM changes')
            snapshot.commit()
            snapshot.execute('VACUUM')
        finally:
            snapshot.close()
        self.file = open(path, 'rb')
        self.size = path.stat().st_size
        self.revision = journal.revision
        self.id = uuid.uuid4().hex
        self.index = 0
        self.count = (self.size + self.CHUNK_BYTES - 1) // self.CHUNK_BYTES

    def chunk(self):
        self.file.seek(self.index * self.CHUNK_BYTES)
        return self.file.read(self.CHUNK_BYTES)

    def close(self):
        self.file.close()
        self.temporary.cleanup()


def default_directory():
    return os.environ.get('R2R_STREAM_JOURNAL_DIR', str(Path(os.environ.get(
        'XDG_STATE_HOME', str(Path.home() / '.local' / 'state'))) / 'r2r' / 'stream'))
