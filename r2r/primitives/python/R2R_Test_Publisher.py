"""
R2R Primitive: Test.Publisher
Function: Data publisher for testing, send the message at the specified frequency
"""
import time
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.Publisher",
    cost=0.1,
    stream_outputs=["0"],  # Declares that the port "0" is a stream output
    spec={
        "summary": "测试用发布者",
        "args": [
            {"name": "topic", "type": "string", "default": "test_topic",
             "summary": "主题名称"},
            {"name": "rate", "type": "float", "default": 1.0,
             "summary": "发送频率 (Hz)"},
            {"name": "duration", "type": "float", "default": 10.0,
             "summary": "持续发送时长（秒）"},
            {"name": "message_prefix", "type": "string", "default": "msg",
             "summary": "消息前缀"}
        ],
        "inputs": [],
        "outputs": [
            {
                "name": "0",
                "summary": "发布的消息流",
                "type": "std_msgs/msg/String",
                "required": False
            }
        ],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_Publisher(R2RPrimitiveBase):
    """Test Publisher Original Language"""

    def execute(self):
        """Send messages by the specified frequency"""
        topic = self.params.get('topic', 'test_topic')
        rate = self.params.get('rate', 1.0)
        duration = self.params.get('duration', 10.0)
        message_prefix = self.params.get('message_prefix', 'msg')

        interval = 1.0 / rate if rate > 0 else 1.0

        print(f"[Publisher] Starting: topic={topic}, rate={rate}Hz, duration={duration}s")

        sent_count = 0
        start_time = time.time()

        # Get Output Stream
        output_stream = None
        try:
            if hasattr(self, 'get_output_stream'):
                output_stream = self.get_output_stream("0")
                print(f"[Publisher] Got output stream")
            else:
                print(f"[Publisher] No get_output_stream method")
        except Exception as e:
            print(f"[Publisher] Failed to get output stream: {e}")

        # Can not open message
        while time.time() - start_time < duration:
            if r2r.is_cancelled():
                print(f"[Publisher] Cancelled after {sent_count} messages")
                break

            # Construct Message
            message = {
                "id": sent_count,
                "topic": topic,
                "prefix": message_prefix,
                "content": f"{message_prefix}_{sent_count}",
                "timestamp": time.time()
            }

            # Send Message
            if output_stream is not None:
                try:
                    output_stream.write(json.dumps(message))
                    sent_count += 1
                    print(f"[Publisher] Sent #{sent_count}: {message['content']}")
                except Exception as e:
                    print(f"[Publisher] Failed to send: {e}")
            else:
                print(f"[Publisher] No output stream, message lost")

            # Waiting for the next delivery cycle
            time.sleep(interval)

        elapsed = time.time() - start_time
        print(f"[Publisher] Completed. Sent {sent_count} messages in {elapsed:.2f}s")

        return self.create_result(
            True,
            f"Published {sent_count} messages in {elapsed:.2f}s"
        )


# Gender-compatible name of Worker
UserPrimitive = R2R_Test_Publisher
