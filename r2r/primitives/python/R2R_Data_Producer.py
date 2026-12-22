"""
R2R Primitive: Data.Producer
Function : generates data and sends it through the output port
"""
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Data.Producer",
    cost=0.1,
    spec={
        "summary": "数据生产者",
        "args": [
            {"name": "count", "type": "int", "default": 5,
             "summary": "生成数据的数量"},
            {"name": "prefix", "type": "string", "default": "data",
             "summary": "数据前缀"},
            {"name": "duration", "type": "float", "default": 10.0,
             "summary": "持续发送时长（秒）"}
        ],
        "inputs": [],
        "outputs": [
            {
                "name": "data",
                "summary": "生成的数据流",
                "type": "std_msgs/msg/String",
                "required": False
            }
        ]
    }, version="0.1.0", author="R2R Team"
)
class R2R_Data_Producer(R2RPrimitiveBase):
    """Primitive of the data producer"""

    def execute(self):
        """Generate data and send it"""
        count = self.params.get('count', 5)
        prefix = self.params.get('prefix', 'data')
        duration = self.params.get('duration', 10.0)  # Duration of dispatch (sec)

        log_file = "/tmp/r2r_producer_debug.log"

        def log(msg):
            with open(log_file, 'a') as f:
                f.write(f"[{time.time()}] {msg}\n")
            print(msg)

        log(f"[Producer] Starting producer with {count} items, prefix '{prefix}'")
        log(f"[Producer] Will run for {duration} seconds")
        log(f"[Producer] Available attributes: {dir(self)}")

        produced_items = []
        start_time = time.time()

        # Try to fetch output stream
        output_stream = None
        try:
            if hasattr(self, 'get_output_stream'):
                output_stream = self.get_output_stream('data')
                log(f"[Producer] Got output stream: {output_stream}")
                log(f"[Producer] Output stream methods: {dir(output_stream)}")
            else:
                log(f"[Producer] No get_output_stream method")
        except Exception as e:
            log(f"[Producer] Failed to get output stream: {e}")

        # Send data continuously until timeout
        while time.time() - start_time < duration:
            for i in range(count):
                # Generate Data
                data_item = f"{prefix}_{i}"
                produced_items.append(data_item)

                log(f"[Producer] Generated: {data_item}")

                # Send data through output stream
                if output_stream is not None:
                    try:
                        output_stream.send(data_item)
                        log(f"[Producer] Sent to output stream: {data_item}")
                    except Exception as e:
                        log(f"[Producer] Failed to send: {e}")
                        import traceback
                        log(traceback.format_exc())
                else:
                    log(f"[Producer] No output stream available")

                # Small delay simulation data generation
                time.sleep(0.2)

                # Check for timeout
                if time.time() - start_time >= duration:
                    break

        elapsed = time.time() - start_time
        log(f"[Producer] Completed after {elapsed:.2f}s. Total items: {len(produced_items)}")

        return self.create_result(
            True,
            f"Produced {len(produced_items)} items in {elapsed:.2f}s"
        )


# Gender-compatible name of Worker
UserPrimitive = R2R_Data_Producer
