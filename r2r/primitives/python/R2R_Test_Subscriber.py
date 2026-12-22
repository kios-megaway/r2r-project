"""
R2R Primitive: Test.Subscriber
Capable : test data subscriber, receive and record messages
"""
import time
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.Subscriber",
    cost=0.1,
    stream_inputs=["0"],  # Declares that the port "0" is stream input
    spec={
        "summary": "测试用订阅者",
        "args": [
            {"name": "subscriber_id", "type": "string", "default": "sub",
             "summary": "订阅者ID"},
            {"name": "duration", "type": "float", "default": 10.0,
             "summary": "接收持续时长（秒）"},
            {"name": "timeout_ms", "type": "int", "default": 100,
             "summary": "接收超时（毫秒）"},
            {"name": "output_file", "type": "string", "default": "/tmp/r2r_subscriber_output.json",
             "summary": "输出文件路径"}
        ],
        "inputs": [
            {
                "name": "0",
                "summary": "接收的消息流",
                "type": "std_msgs/msg/String",
                "required": True
            }
        ],
        "outputs": [],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_Subscriber(R2RPrimitiveBase):
    """Test the primitive of the subscriber"""

    def execute(self):
        """Receive and record messages"""
        subscriber_id = self.params.get('subscriber_id', 'sub')
        duration = self.params.get('duration', 10.0)
        timeout_ms = self.params.get('timeout_ms', 100)
        output_file = self.params.get('output_file', '/tmp/r2r_subscriber_output.json')

        print(f"[Subscriber] Starting: id={subscriber_id}, duration={duration}s")
        print(f"[Subscriber] Output file: {output_file}")

        received_messages = []
        received_count = 0
        start_time = time.time()
        last_received_time = start_time

        # Get input stream
        input_stream = None
        try:
            if hasattr(self, 'get_input_stream'):
                input_stream = self.get_input_stream("0")
                print(f"[Subscriber] Got input stream")
            else:
                print(f"[Subscriber] No get_input_stream method")
        except Exception as e:
            print(f"[Subscriber] Failed to get input stream: {e}")
            import traceback
            traceback.print_exc()

        # Loop Messages
        consecutive_none = 0
        max_idle = 3.0  # Maximum free time (sec)

        while time.time() - start_time < duration:
            if r2r.is_cancelled():
                print(f"[Subscriber] Cancelled after {received_count} messages")
                break

            # Receive Messages
            if input_stream is not None:
                try:
                    message_bytes = input_stream.read(timeout_ms)

                    if message_bytes is not None:
                        # Can not open message
                        try:
                            message_str = message_bytes.decode('utf-8')
                            message = json.loads(message_str)
                            received_count += 1
                            received_messages.append(message)
                            last_received_time = time.time()
                            consecutive_none = 0
                            print(f"[Subscriber] Received #{received_count}: id={message.get('id')}, content={message.get('content')}")
                        except (json.JSONDecodeError, UnicodeDecodeError) as e:
                            print(f"[Subscriber] Failed to parse message: {e}")
                    else:
                        consecutive_none += 1

                        # If you've received a message and there's no news for a long time, quit.
                        if len(received_messages) > 0 and time.time() - last_received_time > max_idle:
                            print(f"[Subscriber] No data for {max_idle}s, stopping (received {len(received_messages)} messages)")
                            break

                except Exception as e:
                    print(f"[Subscriber] Error receiving: {e}")
                    import traceback
                    traceback.print_exc()
            else:
                print(f"[Subscriber] No input stream available")
                break

            # Minor delay
            time.sleep(0.05)

        elapsed = time.time() - start_time
        print(f"[Subscriber] Stopped after {elapsed:.2f}s")

        # Save Results
        result = {
            "subscriber_id": subscriber_id,
            "total_received": len(received_messages),
            "total_messages": len(received_messages),  # Compatible Test Script
            "messages": received_messages,
            "elapsed_time": elapsed,
            "timestamp": time.time()
        }

        try:
            with open(output_file, 'w') as f:
                json.dump(result, f, indent=2)
            print(f"[Subscriber] Results saved to: {output_file}")
        except Exception as e:
            print(f"[Subscriber] Failed to save results: {e}")

        print(f"[Subscriber] Completed. Total received: {len(received_messages)}")

        return self.create_result(
            True,
            f"Received {len(received_messages)} messages in {elapsed:.2f}s"
        )


# Gender-compatible name of Worker
UserPrimitive = R2R_Test_Subscriber
