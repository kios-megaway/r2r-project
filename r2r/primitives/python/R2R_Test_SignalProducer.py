"""
R2R Primitive: Test.SignalProducer
Function : sends a test signal for cross-point signal transtask verification
"""
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.SignalProducer",
    cost=0.1,
    spec={
        "summary": "信号生产者 - 发出测试信号",
        "args": [
            {"name": "signal_name", "type": "string", "default": "test_signal",
             "summary": "信号名称"},
            {"name": "count", "type": "int", "default": 1,
             "summary": "发出信号的数量"},
            {"name": "delay_ms", "type": "int", "default": 100,
             "summary": "信号间延迟（毫秒）"}
        ],
        "inputs": [],
        "outputs": [],
        "waits": [],
        "emits": [
            {"name": "done", "summary": "任务完成信号"},
            {"name": "task_ready", "summary": "任务就绪信号"}
        ]
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_SignalProducer(R2RPrimitiveBase):
    """Signal producer's primitive"""

    def execute(self):
        """Send a test signal."""
        signal_name = self.params.get("signal_name", "test_signal")
        signal_count = int(self.params.get("count", 1))
        delay_ms = int(self.params.get("delay_ms", 100))
        output_file = self.params.get("output_file", "/tmp/r2r_signal_producer.json")

        print(f"[SignalProducer] Started: will emit {signal_count} '{signal_name}' signals with {delay_ms}ms delay", flush=True)

        # Sending multiple signals.
        emitted_signals = []
        for i in range(signal_count):
            signal_data = {
                "index": i,
                "timestamp": time.time(),
                "message": f"Signal {i+1}/{signal_count}"
            }

            print(f"[SignalProducer] Emitting signal {i+1}/{signal_count}: {signal_name}", flush=True)
            self.emit_signal(signal_name, signal_data)
            emitted_signals.append(signal_data)

            if i < signal_count - 1:
                time.sleep(delay_ms / 1000.0)

        # Waiting for signal to spread to other Worker (delayed transtask of Zenoh network)
        time.sleep(0.2)  # 200ms, make sure the signal reaches all subscribers.
        print(f"[SignalProducer] Waited 200ms for signal propagation", flush=True)

        print(f"[SignalProducer] Successfully emitted {signal_count} signals", flush=True)

        # Inclusion in the outcome document
        import json
        result_data = {
            "success": True,
            "signals_emitted": signal_count,
            "signal_name": signal_name,
            "signal_data": emitted_signals,
            "pid": __import__("os").getpid()
        }
        with open(output_file, "w") as f:
            json.dump(result_data, f, indent=2)
        print(f"[SignalProducer] Wrote result to {output_file}", flush=True)

        result = self.create_result(True, f"Emitted {signal_count} '{signal_name}' signals")
        result.add_data("signals_emitted", signal_count)
        result.add_data("signal_name", signal_name)
        return result


# Gender-compatible name of Worker
UserPrimitive = R2R_Test_SignalProducer
