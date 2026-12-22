"""
R2R Primitive: Test.Relay
Function: Repeater for testing, receiving messages from input stream and forwarding them to output stream
"""
import time
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.Relay",
    cost=0.1,
    spec={
        "summary": "测试用中继器",
        "args": [
            {"name": "duration", "type": "float", "default": 10.0,
             "summary": "中继持续时长（秒）"},
            {"name": "output_file", "type": "string", "default": "/tmp/r2r_relay_output.json",
             "summary": "输出文件路径"}
        ],
        "inputs": [
            {
                "name": "0",
                "summary": "输入消息流",
                "type": "std_msgs/msg/String",
                "required": True
            }
        ],
        "outputs": [
            {
                "name": "0",
                "summary": "输出消息流",
                "type": "std_msgs/msg/String",
                "required": False
            }
        ]
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_Relay(R2RPrimitiveBase):
    """Test in repeater original"""

    def execute(self):
        """Receive messages from input stream and forward them to output stream"""
        duration = self.params.get('duration', 10.0)
        output_file = self.params.get('output_file', '/tmp/r2r_relay_output.json')

        print(f"[Relay] Starting relay, duration={duration}s")
        print(f"[Relay] Output file: {output_file}")

        received_count = 0
        forwarded_count = 0
        start_time = time.time()
        last_received_time = start_time
        max_idle = 3.0  # Maximum free time (sec)

        # Retrieving input and output streams
        input_stream = None
        output_stream = None

        try:
            if hasattr(self, 'get_input_stream'):
                input_stream = self.get_input_stream("0")
                print(f"[Relay] Got input stream")
            else:
                print(f"[Relay] No get_input_stream method")
        except Exception as e:
            print(f"[Relay] Failed to get input stream: {e}")
            import traceback
            traceback.print_exc()

        try:
            if hasattr(self, 'get_output_stream'):
                output_stream = self.get_output_stream("0")
                print(f"[Relay] Got output stream")
            else:
                print(f"[Relay] No get_output_stream method")
        except Exception as e:
            print(f"[Relay] Failed to get output stream: {e}")
            import traceback
            traceback.print_exc()

        both_ports_ok = (input_stream is not None) and (output_stream is not None)
        print(f"[Relay] Both ports OK: {both_ports_ok}")

        # Loop receiving and forwarding messages
        while time.time() - start_time < duration:
            if r2r.is_cancelled():
                print(f"[Relay] Cancelled after relaying {forwarded_count} messages")
                break

            # Receive from input stream
            if input_stream is not None:
                try:
                    message_bytes = input_stream.read(100)  # 100ms timeout

                    if message_bytes is not None:
                        received_count += 1
                        last_received_time = time.time()

                        print(f"[Relay] Received #{received_count}")

                        # Forward to Output Stream
                        if output_stream is not None:
                            try:
                                output_stream.write(message_bytes)
                                forwarded_count += 1
                                print(f"[Relay] Forwarded #{forwarded_count}")
                            except Exception as e:
                                print(f"[Relay] Failed to forward: {e}")
                        else:
                            print(f"[Relay] No output stream, message dropped")
                    else:
                        # If the message is received and no new data is available for a long time, exit
                        if received_count > 0 and time.time() - last_received_time > max_idle:
                            print(f"[Relay] No data for {max_idle}s, stopping (relayed {forwarded_count} messages)")
                            break

                except Exception as e:
                    print(f"[Relay] Error during relay: {e}")
                    import traceback
                    traceback.print_exc()
            else:
                print(f"[Relay] No input stream, exiting")
                break

            # Minor delay
            time.sleep(0.05)

        elapsed = time.time() - start_time
        print(f"[Relay] Stopped after {elapsed:.2f}s")

        # Save Results
        result = {
            "both_ports_ok": both_ports_ok,
            "received": received_count,
            "forwarded": forwarded_count,
            "elapsed_time": elapsed,
            "timestamp": time.time()
        }

        try:
            with open(output_file, 'w') as f:
                json.dump(result, f, indent=2)
            print(f"[Relay] Results saved to: {output_file}")
        except Exception as e:
            print(f"[Relay] Failed to save results: {e}")

        print(f"[Relay] Completed. Received: {received_count}, Forwarded: {forwarded_count}")

        return self.create_result(
            True,
            f"Relayed {forwarded_count}/{received_count} messages in {elapsed:.2f}s"
        )


# Gender-compatible name of Worker
UserPrimitive = R2R_Test_Relay
