"""Byte-bounded queues for bridge forwarding workers."""
import collections
import threading


class ForwardQueue:
    def __init__(self, max_messages=256, max_bytes=64 * 1024 * 1024, policy="drop_oldest"):
        self.max_messages = max_messages
        self.max_bytes = max_bytes
        self.policy = policy
        self._items = collections.deque()
        self._bytes = 0
        self._closed = False
        self._changed = threading.Condition()
        self.dropped = 0

    def put(self, data):
        with self._changed:
            if self._closed:
                return False
            if len(data) > self.max_bytes:
                self.dropped += 1
                return False
            if self.policy == "latest":
                self.dropped += len(self._items)
                self._items.clear()
                self._bytes = 0
            while self._items and (len(self._items) >= self.max_messages or
                                   self._bytes + len(data) > self.max_bytes):
                if self.policy == "drop_newest":
                    self.dropped += 1
                    return False
                self._bytes -= len(self._items.popleft())
                self.dropped += 1
            self._items.append(data)
            self._bytes += len(data)
            self._changed.notify()
            return True

    def get(self):
        with self._changed:
            self._changed.wait_for(lambda: self._closed or self._items)
            if self._closed:
                return None
            value = self._items.popleft()
            self._bytes -= len(value)
            return value

    def close(self):
        with self._changed:
            self._closed = True
            self.dropped += len(self._items)
            self._items.clear()
            self._bytes = 0
            self._changed.notify_all()

    def snapshot(self):
        with self._changed:
            return dict(queued_messages=len(self._items), queued_bytes=self._bytes,
                        queue_dropped=self.dropped)
