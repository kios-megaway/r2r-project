"""
R2R Primitive: Test.PubSubPublisher
The function : is permanent in the primitive, which is used for periodic free topic pub/sub distribution until it is cancelled.
     For validation of self.publish(topic, data) - no DAG connection, nodes.

It does not declare any emits/outputs:pub/sub as a running-time mechanism for zero DAG declarations.
"""
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.PubSubPublisher",
    cost=0.05,
    spec={
        "summary": "pub/sub 验证用发布者：周期 publish 到自由 topic，直到取消",
        "args": [
            {"name": "topic", "type": "string", "default": "test/pubsub",
             "summary": "发布的 topic 名"},
            {"name": "interval_ms", "type": "int", "default": 500,
             "summary": "发布间隔（毫秒）"}
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_PubSubPublisher(R2RPrimitiveBase):
    def execute(self):
        topic = str(self.params.get("topic", "test/pubsub"))
        interval_ms = int(self.params.get("interval_ms", 500))
        self.logger.info(f"PubSubPublisher started, topic={topic}")
        n = 0
        while not r2r.is_cancelled():
            n += 1
            ok = self.publish(topic, {"seq": n, "ts_us": self.time_us(), "msg": f"hello #{n}"})
            self.logger.info(f"published seq={n} ok={ok}")
            time.sleep(interval_ms / 1000.0)
        self.logger.info(f"PubSubPublisher cancelled after {n} messages")
        return self.create_result(True, f"published {n} messages")


UserPrimitive = R2R_Test_PubSubPublisher
