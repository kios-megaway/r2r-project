#!/usr/bin/env python3
"""
Stream Model Test: Publisher Primitive
Use the new stream self-described syntax
"""

from r2r import r2r, R2RPrimitiveBase
import time
import json

@r2r.primitive(
    name="R2R.Test.StreamPublisher",
    cost=0.3,
    stream_outputs=["data"]  # Declare stream output port , version="0.1.0", author="R2R Team"
)
class StreamPublisher(R2RPrimitiveBase):
    def execute(self):
        # Get stream Output Channel
        stream = self.get_output_stream("data")

        if stream is None:
            return self.create_result(False, "Failed to get output stream")

        # Get Parameters
        frequency = self.params.get("frequency", 10)
        duration = self.params.get("duration", 5)
        message_prefix = self.params.get("message_prefix", "MSG")

        count = 0
        interval = 1.0 / frequency
        end_time = time.time() + duration

        self.log_info(f"StreamPublisher starting: {frequency}Hz for {duration}s")

        # Can not open message
        while time.time() < end_time:
            if self.is_cancelled():
                self.log_info("StreamPublisher cancelled")
                break

            # Construct Message
            message = {
                "seq": count,
                "timestamp": time.time(),
                "data": f"{message_prefix}_{count}"
            }

            # Write to stream
            payload = json.dumps(message).encode('utf-8')
            stream.write(payload)

            count += 1
            time.sleep(interval)

        self.log_info(f"StreamPublisher completed: sent {count} messages")

        # RPC returned value
        return self.create_result(True, f"Published {count} messages", {
            "total_messages": count,
            "frequency": frequency,
            "duration": duration
        })
