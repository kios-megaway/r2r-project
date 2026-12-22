"""
R2R Primitive: Test.SignalConsumer
Capable : to wait and receive test signals for cross-node signal transtask verification
"""
import time
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(
    name="R2R.Test.SignalConsumer",
    cost=0.1,
    spec={
        "summary": "信号消费者 - 等待并接收测试信号",
        "args": [
            {"name": "signal_name", "type": "string", "default": "test_signal",
             "summary": "信号名称"},
            {"name": "expected_count", "type": "int", "default": 1,
             "summary": "期望接收的信号数量"},
            {"name": "timeout_ms", "type": "int", "default": 5000,
             "summary": "等待超时（毫秒）"}
        ],
        "inputs": [],
        "outputs": [],
        "waits": [
            {"name": "start", "summary": "启动信号"},
            {"name": "task_ready", "summary": "等待任务就绪信号"}
        ],
        "emits": [
            {"name": "done", "summary": "完成信号"}
        ]
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_SignalConsumer(R2RPrimitiveBase):
    """Signal consumer language"""

    def execute(self):
        """Waiting and receiving test signals"""
        signal_name = self.params.get("signal_name", "test_signal")
        expected_count = int(self.params.get("expected_count", 1))
        timeout_ms = int(self.params.get("timeout_ms", 5000))
        output_file = self.params.get("output_file", "/tmp/r2r_signal_consumer.json")
        use_async = self.params.get("use_async", False)  # Add: Whether to use a non-stop interface

        print(f"[SignalConsumer] Started: waiting for {expected_count} '{signal_name}' signals (timeout: {timeout_ms}ms, async: {use_async})", flush=True)

        received_signals = []
        start_time = time.time()

        # Waiting for reception.
        for i in range(expected_count):
            print(f"[SignalConsumer] Waiting for signal {i+1}/{expected_count}...", flush=True)

            if use_async:
                # Rotation using unblocked interfaces
                signal_data = None
                poll_count = 0
                max_polls = timeout_ms // 100  # One call per 100ms

                for _ in range(max_polls):
                    poll_count += 1
                    signal_data = self.wait_signal_async(signal_name)

                    if signal_data is not None:
                        print(f"[SignalConsumer] Async mode: received signal after {poll_count} polls", flush=True)
                        break

                    time.sleep(0.1)  # 100ms
            else:
                # Use blocking interfaces
                signal_data = self.wait_signal(signal_name, timeout_ms)

            if signal_data is None:
                error_msg = f"Timeout waiting for signal {i+1}/{expected_count}"
                print(f"[SignalConsumer] ERROR: {error_msg}", flush=True)

                # Writing Failed Results
                import json
                result_data = {
                    "success": False,
                    "signal_received": False,
                    "received_count": i,
                    "expected_count": expected_count,
                    "signals": received_signals,
                    "pid": __import__("os").getpid()
                }
                with open(output_file, "w") as f:
                    json.dump(result_data, f, indent=2)

                result = self.create_result(False, error_msg)
                result.add_data("received_count", i)
                result.add_data("expected_count", expected_count)
                result.add_data("signals", received_signals)
                return result

            print(f"[SignalConsumer] Received signal {i+1}/{expected_count}: {signal_data}", flush=True)
            received_signals.append(signal_data)

        elapsed_ms = (time.time() - start_time) * 1000

        print(f"[SignalConsumer] Successfully received all {expected_count} signals in {elapsed_ms:.2f}ms", flush=True)

        # Writing Successful Results
        import json
        result_data = {
            "success": True,
            "signal_received": True,
            "received_count": expected_count,
            "elapsed_ms": elapsed_ms,
            "signals": received_signals,
            "pid": __import__("os").getpid()
        }
        with open(output_file, "w") as f:
            json.dump(result_data, f, indent=2)
        print(f"[SignalConsumer] Wrote result to {output_file}", flush=True)

        result = self.create_result(True, f"Received {expected_count} signals in {elapsed_ms:.2f}ms")
        result.add_data("received_count", expected_count)
        result.add_data("elapsed_ms", elapsed_ms)
        result.add_data("signals", received_signals)
        return result


# Gender-compatible name of Worker
UserPrimitive = R2R_Test_SignalConsumer
