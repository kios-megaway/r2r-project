"""
R2R Primitive: Data.Consumer
Function : Receives data and processes it
"""
import time
import json
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Data.Consumer",
    cost=0.1,
    spec={
        "summary": "数据消费者",
        "args": [
            {"name": "output_file", "type": "string", "default": "/tmp/r2r_consumer_output.json",
             "summary": "输出文件路径"}
        ],
        "inputs": [
            {
                "name": "data",
                "summary": "接收的数据流",
                "type": "std_msgs/msg/String",
                "required": True
            }
        ],
        "outputs": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Data_Consumer(R2RPrimitiveBase):
    """Primitive of data consumer"""

    def execute(self):
        """Receive and process data"""
        output_file = self.params.get('output_file', '/tmp/r2r_consumer_output.json')
        timeout = self.params.get('timeout', 15.0)  # Maximum waiting time
        max_idle = self.params.get('max_idle', 3.0)  # Maximum free time (sec)

        log_file = "/tmp/r2r_consumer_debug.log"

        def log(msg):
            with open(log_file, 'a') as f:
                f.write(f"[{time.time()}] {msg}\n")
            print(msg)

        log(f"[Consumer] Starting to consume data")
        log(f"[Consumer] Output file: {output_file}")
        log(f"[Consumer] Timeout: {timeout}s, Max idle: {max_idle}s")
        log(f"[Consumer] Available attributes: {dir(self)}")

        received_items = []
        count = 0
        start_time = time.time()
        last_received_time = start_time
        consecutive_none = 0

        # Try to get input stream
        input_stream = None
        try:
            if hasattr(self, 'get_input_stream'):
                input_stream = self.get_input_stream('data')
                log(f"[Consumer] Got input stream: {input_stream}")
                log(f"[Consumer] Input stream methods: {dir(input_stream)}")
            else:
                log(f"[Consumer] No get_input_stream method")
        except Exception as e:
            log(f"[Consumer] Failed to get input stream: {e}")
            import traceback
            log(traceback.format_exc())

        # Loop receiving data until they are out of time or for long periods
        while time.time() - start_time < timeout:
            # Receive data from input stream
            if input_stream is not None:
                try:
                    data_item = input_stream.receive()

                    if data_item is not None:
                        # Received Data
                        count += 1
                        received_items.append(data_item)
                        log(f"[Consumer] Received #{count}: {data_item}")
                        last_received_time = time.time()
                        consecutive_none = 0
                    else:
                        # No data
                        consecutive_none += 1

                        # If data are received and no new data is available for a long time, exit
                        if len(received_items) > 0 and time.time() - last_received_time > max_idle:
                            log(f"[Consumer] No data for {max_idle}s, stopping (received {len(received_items)} items)")
                            break

                        # If there's no data from the beginning, wait a while.
                        if consecutive_none > 100 and len(received_items) == 0:
                            log(f"[Consumer] Waited for data but got nothing after {consecutive_none} attempts")
                            # Keep waiting, don't quit.
                except Exception as e:
                    log(f"[Consumer] Error receiving data: {e}")
                    import traceback
                    log(traceback.format_exc())
                    break
            else:
                log(f"[Consumer] No input stream available, exiting")
                break

            # Minor delay
            time.sleep(0.05)

        elapsed = time.time() - start_time
        log(f"[Consumer] Stopped after {elapsed:.2f}s")

        # Save received data to file
        result = {
            "total_received": len(received_items),
            "items": received_items,
            "timestamp": time.time()
        }

        with open(output_file, 'w') as f:
            json.dump(result, f, indent=2)

        log(f"[Consumer] Completed. Total received: {len(received_items)}")
        log(f"[Consumer] Results saved to: {output_file}")

        return self.create_result(
            True,
            f"Consumed {len(received_items)} items in {elapsed:.2f}s"
        )


# Gender-compatible name of Worker
UserPrimitive = R2R_Data_Consumer
