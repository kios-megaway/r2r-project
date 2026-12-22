"""
R2R Primitive: Test.PubSubSubscriber
The function : is based in the primitive and subscribes to a free topic, adding every message you receive to the tag file until it is cancelled.
     Self.subscribe (topic, callback) - accept without DAG connection.

The tag file method (evidence priority): callback was called backstage and the document was written as hard evidence to verify ex post facto.
Do not rely on the component to describe itself. Only one counter is shared with the main route, which is protected by a lock.
"""
import os
import json
import threading
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.PubSubSubscriber",
    cost=0.05,
    spec={
        "summary": "pub/sub 验证用订阅者：订阅 topic 并把收到的消息写标记文件，直到取消",
        "args": [
            {"name": "topic", "type": "string", "default": "test/pubsub",
             "summary": "订阅的 topic 名"},
            {"name": "marker_file", "type": "string", "default": "/tmp/r2r_pubsub_received.jsonl",
             "summary": "收到消息追加写入的标记文件路径"}
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_PubSubSubscriber(R2RPrimitiveBase):
    def execute(self):
        topic = str(self.params.get("topic", "test/pubsub"))
        marker = str(self.params.get("marker_file", "/tmp/r2r_pubsub_received.jsonl"))
        self.logger.info(f"PubSubSubscriber started, topic={topic}, marker={marker}")

        # Start emptied tag file to avoid residual contamination from last run
        try:
            with open(marker, "w") as f:
                f.write("")
        except Exception as e:
            self.logger.warning(f"could not truncate marker file: {e}")

        self._count = 0
        self._lock = threading.Lock()

        def on_message(data):
            # callback Runs in the back: Writes the file + Count (counts shared with main threads, locks)
            try:
                line = json.dumps({"data": data}) + "\n"
                with open(marker, "a") as f:
                    f.write(line)
                    f.flush()
                    os.fsync(f.fileno())
            except Exception as e:
                self.logger.error(f"on_message write failed: {e}")
                return
            with self._lock:
                self._count += 1

        self.subscribe(topic, on_message)

        # Permanent: Cancel the call and cyclically log the collected numbers (for probe observations)
        import time
        while not r2r.is_cancelled():
            with self._lock:
                c = self._count
            self.logger.info(f"received so far: {c}")
            time.sleep(1.0)

        with self._lock:
            total = self._count
        self.logger.info(f"PubSubSubscriber cancelled, total received={total}")
        # Subscriptions to end automatic cleanup with steps; here pretenses once to overwrite the path
        self.unsubscribe(topic)
        return self.create_result(True, f"received {total} messages")


UserPrimitive = R2R_Test_PubSubSubscriber
