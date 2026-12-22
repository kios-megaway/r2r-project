#!/usr/bin/env python3
"""
Stream Model Test: Subscriber Primitive
Use the new stream self-described syntax
"""

from r2r import r2r, R2RPrimitiveBase
import json

@r2r.primitive(
    name="R2R.Test.StreamSubscriber",
    cost=0.3,
    stream_inputs=["input"]  # Declare stream input port , version="0.1.0", author="R2R Team"
)
class StreamSubscriber(R2RPrimitiveBase):
    def execute(self):
        # Getstream input channel
        stream = self.get_input_stream("input")

        if stream is None:
            return self.create_result(False, "Failed to get input stream")

        # Get Parameters
        timeout_ms = self.params.get("timeout_ms", 1000)
        max_messages = self.params.get("max_messages", 100)
        output_file = self.params.get("output_file", "/tmp/stream_subscriber_result.json")

        messages = []

        self.log_info(f"StreamSubscriber starting: max {max_messages} messages")

        # Can not open message
        while len(messages) < max_messages:
            if self.is_cancelled():
                self.log_info("StreamSubscriber cancelled")
                break

            # Read from stream
            data = stream.read(timeout_ms)

            if data is None or len(data) == 0:
                # Timeout, continue to wait or quit.
                self.log_debug("Stream read timeout, no more data")
                break

            # Can not open message
            try:
                message = json.loads(data.decode('utf-8'))
                messages.append(message)
                self.log_debug(f"Received message {message.get('seq')}")
            except Exception as e:
                self.log_error(f"Failed to parse message: {e}")

        self.log_info(f"StreamSubscriber completed: received {len(messages)} messages")

        # Save Results
        result_data = {
            "total_messages": len(messages),
            "messages": messages,
            "all_ok": len(messages) > 0
        }

        try:
            with open(output_file, 'w') as f:
                json.dump(result_data, f, indent=2)
            self.log_info(f"Results saved to {output_file}")
        except Exception as e:
            self.log_error(f"Failed to save results: {e}")

        # RPC returned value
        return self.create_result(
            True,
            f"Received {len(messages)} messages",
            {
                "total_messages": len(messages),
                "output_file": output_file
            }
        )
