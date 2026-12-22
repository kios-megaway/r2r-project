import threading
from concurrent.futures import ThreadPoolExecutor

import pytest

from r2r.ros_protocol import ProtocolError
from ros2_r2r_bridge.topics import ManagedTopic, TopicHistory


def test_history_wait_does_not_hold_maintenance_lock():
    class History(TopicHistory):
        def read(self, *args):
            reading.set()
            return super().read(*args)

    reading = threading.Event()
    topic = ManagedTopic.__new__(ManagedTopic)
    topic.lock = threading.RLock()
    topic.writers = {}
    topic.history = History({})
    topic.history.open('reader', {})
    result = []
    worker = threading.Thread(target=lambda: result.append(topic.dispatch(
        'topic_read', dict(reader_id='reader', after=0, wait_ms=1000))))
    worker.start()
    assert reading.wait(1)
    try:
        assert topic.lock.acquire(timeout=.05)
        topic.lock.release()
        topic.maintain()
        topic.history.append(dict(data='ready'))
        worker.join(timeout=.2)
        assert not worker.is_alive()
        assert result[0]['samples'][0]['message'] == dict(data='ready')
    finally:
        worker.join(timeout=2)


def test_closing_reader_wakes_pending_read(monkeypatch):
    history = TopicHistory({})
    history.open('reader', {})
    waiting = threading.Event()
    wait_for = history.changed.wait_for

    def marked_wait(*args):
        waiting.set()
        return wait_for(*args)

    monkeypatch.setattr(history.changed, 'wait_for', marked_wait)
    with ThreadPoolExecutor(max_workers=1) as executor:
        pending = executor.submit(history.read, 'reader', 0, 1000)
        assert waiting.wait(1)
        history.close_reader('reader')
        with pytest.raises(ProtocolError) as error:
            pending.result(timeout=.2)
        assert error.value.code == 'UNKNOWN_READER'
