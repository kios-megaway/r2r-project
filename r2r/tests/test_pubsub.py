#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Free topic Launch / Subscribe (pub/sub) Module Test

daemon, not even real Zenoh: Replace r2r_worker_stream with a fake _zenoh bridge
Modular level _zenoh, verify the logic of pure Python:
  Load Encoding for - publish (dict -> JSON / bytes Direct / str -> utf-8)
  - subscribe's back-stage line pick + callback trigger + decode
  - unsubscribe / stop_all will be able to stop the backstage and withdraw the bottom subscription (no leak)

Hypothetical _zenoh Simulate Zenoh's pub/ sub:publish Go
Queue, read takes from Queue, declare_* / undeclare records call to assert.
"""

import os
import sys
import time
import queue
import json
import threading
import unittest

# Allows import r2r_worker_stream to parse (python_runtime under r2r_core at the root of the warehouse)
_HERE = os.path.dirname(os.path.abspath(__file__))
_RUNTIME = os.path.abspath(os.path.join(_HERE, "..", "r2r_core", "python_runtime"))
if _RUNTIME not in sys.path:
    sys.path.insert(0, _RUNTIME)


class FakeZenoh:
    """Process Zenoh Bridge: Queue by public - > subscriber each by Zenoh key.

    The main points of the simulation semantics:
    Only after the release of - declare_subscriber was it received (fire-and-forget, no history).
    -, a key can have multiple subscriber (radio), each in a separate line.
    - read blockes to overtime and returns to None (consistent with C++ read).
    - undeclare after the queue of the sid no longer receives new messages.
    """

    def __init__(self):
        self._lock = threading.Lock()
        self._subs = {}   # sid -> (key, Queue)
        self._pubs = {}   # sid -> key
        self.declare_pub_calls = []
        self.declare_sub_calls = []
        self.undeclare_calls = []

    def is_open(self):
        return True

    def declare_publisher(self, sid, topic, transport="zenoh", expected_consumers=None):
        with self._lock:
            self._pubs[sid] = topic
        self.declare_pub_calls.append((sid, topic))
        return True

    def declare_subscriber(self, sid, topic, transport="zenoh", *args, **queue_options):
        with self._lock:
            self._subs[sid] = (topic, queue.Queue())
        self.declare_sub_calls.append((sid, topic))
        return True

    def publish(self, sid, payload):
        with self._lock:
            key = self._pubs.get(sid)
            if key is None:
                return False
            targets = [q for (k, q) in self._subs.values() if k == key]
        for q in targets:
            q.put(payload)
        return True

    def read(self, sid, timeout_ms=1000):
        with self._lock:
            entry = self._subs.get(sid)
        if entry is None:
            return None
        _, q = entry
        try:
            return q.get(timeout=timeout_ms / 1000.0)
        except queue.Empty:
            return None

    def undeclare(self, sid):
        self.undeclare_calls.append(sid)
        with self._lock:
            in_sub = self._subs.pop(sid, None) is not None
            in_pub = self._pubs.pop(sid, None) is not None
        return in_sub or in_pub


class PubSubTestBase(unittest.TestCase):
    def setUp(self):
        import r2r_worker_stream as ws
        self.ws = ws
        self.fake = FakeZenoh()
        self._orig = ws._zenoh
        ws._zenoh = self.fake

    def tearDown(self):
        self.ws._zenoh = self._orig


class TestPublishEncoding(PubSubTestBase):
    def test_managed_stream_forwards_consumer_ids_to_worker_bridge(self):
        pub, sub = [], []
        original_pub, original_sub = self.fake.declare_publisher, self.fake.declare_subscriber
        def publisher(*args):
            pub.append(args)
            return original_pub(*args)
        def subscriber(*args):
            sub.append(args)
            return original_sub(*args)
        self.fake.declare_publisher = publisher
        self.fake.declare_subscriber = subscriber
        try:
            self.assertTrue(self.ws.apply_stream_context(
                'session', 'step', {'out': 'stream/out'}, {'in': 'stream/in'},
                {'out': 'zenoh'}, {'in': 'zenoh'},
                {'out': ['consumer-a', 'consumer-b']}, {'in': 'consumer-self'}))
            self.assertEqual(pub, [('out', 'stream/out', 'zenoh', ['consumer-a', 'consumer-b'])])
            self.assertEqual(sub, [('in', 'stream/in', 'zenoh', 0, 0, '', 'consumer-self')])
        finally:
            self.ws.get_worker_context().reset()

    def test_dict_is_json_encoded(self):
        # Create a key subscriber to capture publish bytes
        sid_sub = "__pubsub_sub__:t1"
        self.fake.declare_subscriber(sid_sub, self.ws._pubsub_topic_key("t1"))
        self.assertTrue(self.ws.publish("t1", {"x": 1, "y": "hi"}))
        payload = self.fake.read(sid_sub, 500)
        self.assertIsNotNone(payload)
        self.assertEqual(json.loads(payload.decode("utf-8")), {"x": 1, "y": "hi"})

    def test_bytes_passthrough(self):
        sid_sub = "__pubsub_sub__:t2"
        self.fake.declare_subscriber(sid_sub, self.ws._pubsub_topic_key("t2"))
        raw = bytes([0, 1, 2, 255, 10])
        self.assertTrue(self.ws.publish("t2", raw))
        payload = self.fake.read(sid_sub, 500)
        self.assertEqual(payload, raw)

    def test_str_utf8(self):
        sid_sub = "__pubsub_sub__:t3"
        self.fake.declare_subscriber(sid_sub, self.ws._pubsub_topic_key("t3"))
        self.assertTrue(self.ws.publish("t3", "héllo"))
        payload = self.fake.read(sid_sub, 500)
        self.assertEqual(payload.decode("utf-8"), "héllo")

    def test_publish_uses_pubsub_namespace(self):
        self.ws.publish("ns/check", {"a": 1})
        self.assertIn(("__pubsub_pub__:ns/check", "r2r/pubsub/ns/check"),
                      self.fake.declare_pub_calls)


class TestDecode(PubSubTestBase):
    def test_json_roundtrip(self):
        self.assertEqual(self.ws._pubsub_decode(b'{"a": [1, 2]}'), {"a": [1, 2]})

    def test_non_json_returns_bytes(self):
        raw = bytes([200, 201, 202])
        self.assertEqual(self.ws._pubsub_decode(raw), raw)

    def test_none(self):
        self.assertIsNone(self.ws._pubsub_decode(None))


class TestSubscribeCallback(PubSubTestBase):
    def test_callback_receives_decoded_dict(self):
        reg = self.ws.SubscriptionRegistry()
        got = queue.Queue()
        reg.subscribe("telemetry/pose", lambda d: got.put(d))
        # Subscriptions will be issued when they have been created (fire-and-forget, not received late)
        time.sleep(0.05)
        self.assertTrue(self.ws.publish("telemetry/pose", {"x": 1.5, "yaw": 0.2}))
        received = got.get(timeout=2.0)
        self.assertEqual(received, {"x": 1.5, "yaw": 0.2})
        reg.stop_all()

    def test_multiple_subscribers_all_receive(self):
        # Radio semantics: topic should be received by both subscribers.
        reg1 = self.ws.SubscriptionRegistry()
        reg2 = self.ws.SubscriptionRegistry()
        g1, g2 = queue.Queue(), queue.Queue()
        # The internal sid of the two subscribers is the same (both __pubsub_sub__:<topic>) and covers each other.
        # FakeZenoh's _subs. For example, a test certificate broadcast, a separate registry, +, is used here.
        # Two different sid subscriptions that simulate two examples of the primitive (the sid namespace is isolated within the process).
        # Simplified: Not with two different topic suffixes -- broadcast requirements are identical to key. So it is directly on fake
        # Manually build two different sid, subscriptions to key, and read from each start.
        key = self.ws._pubsub_topic_key("events/tick")
        self.fake.declare_subscriber("__pubsub_sub__:events/tick#a", key)
        self.fake.declare_subscriber("__pubsub_sub__:events/tick#b", key)

        stop = threading.Event()

        def poll(sid, out):
            while not stop.is_set():
                p = self.fake.read(sid, 200)
                if p is not None:
                    out.put(self.ws._pubsub_decode(p))

        t1 = threading.Thread(target=poll, args=("__pubsub_sub__:events/tick#a", g1), daemon=True)
        t2 = threading.Thread(target=poll, args=("__pubsub_sub__:events/tick#b", g2), daemon=True)
        t1.start(); t2.start()
        time.sleep(0.05)
        self.ws.publish("events/tick", {"n": 42})
        self.assertEqual(g1.get(timeout=2.0), {"n": 42})
        self.assertEqual(g2.get(timeout=2.0), {"n": 42})
        stop.set(); t1.join(2); t2.join(2)


class TestLifecycle(PubSubTestBase):
    def test_unsubscribe_stops_thread_and_undeclares(self):
        reg = self.ws.SubscriptionRegistry()
        reg.subscribe("topicA", lambda d: None)
        sub = reg._subs["topicA"]
        self.assertTrue(sub._thread.is_alive())
        self.assertTrue(reg.unsubscribe("topicA"))
        # Threads should have stopped
        sub._thread.join(timeout=2.0)
        self.assertFalse(sub._thread.is_alive())
        # C++ Side Subscription should be withdrawn
        self.assertIn("__pubsub_sub__:topicA", self.fake.undeclare_calls)
        # No active subscription
        self.assertNotIn("topicA", reg._subs)

    def test_unsubscribe_unknown_returns_false(self):
        reg = self.ws.SubscriptionRegistry()
        self.assertFalse(reg.unsubscribe("never"))

    def test_stop_all_cleans_every_subscription(self):
        reg = self.ws.SubscriptionRegistry()
        reg.subscribe("a", lambda d: None)
        reg.subscribe("b", lambda d: None)
        threads = [reg._subs["a"]._thread, reg._subs["b"]._thread]
        reg.stop_all()
        for t in threads:
            t.join(timeout=2.0)
            self.assertFalse(t.is_alive())
        self.assertEqual(len(reg._subs), 0)
        self.assertIn("__pubsub_sub__:a", self.fake.undeclare_calls)
        self.assertIn("__pubsub_sub__:b", self.fake.undeclare_calls)

    def test_resubscribe_replaces_old(self):
        reg = self.ws.SubscriptionRegistry()
        reg.subscribe("dup", lambda d: None)
        first = reg._subs["dup"]
        reg.subscribe("dup", lambda d: None)  # Same as topic reset: old should be replaced
        second = reg._subs["dup"]
        self.assertIsNot(first, second)
        first._thread.join(timeout=2.0)
        self.assertFalse(first._thread.is_alive())  # Old thread stopped
        self.assertTrue(second._thread.is_alive())
        reg.stop_all()

    def test_queue_options_are_forwarded_to_bridge(self):
        reg = self.ws.SubscriptionRegistry()
        seen = []
        original = self.fake.declare_subscriber
        def capture(sid, topic, transport="zenoh", **options):
            seen.append(options)
            return original(sid, topic, transport, **options)
        self.fake.declare_subscriber = capture
        reg.subscribe("camera", lambda frame: None, queue_max_messages=1,
                      queue_max_bytes=4096, overflow_policy="latest")
        self.assertEqual(seen, [{"queue_max_messages": 1,
                                 "queue_max_bytes": 4096, "overflow_policy": "latest"}])
        reg.stop_all()

    def test_callback_exception_does_not_kill_thread(self):
        reg = self.ws.SubscriptionRegistry()
        hits = queue.Queue()

        def cb(d):
            hits.put(d)
            raise ValueError("boom")  # The first one is off the grid.

        reg.subscribe("resilient", cb)
        time.sleep(0.05)
        self.ws.publish("resilient", {"i": 1})
        self.ws.publish("resilient", {"i": 2})
        # Both should be handled by callback.
        self.assertEqual(hits.get(timeout=2.0), {"i": 1})
        self.assertEqual(hits.get(timeout=2.0), {"i": 2})
        reg.stop_all()


if __name__ == "__main__":
    unittest.main(verbosity=2)
