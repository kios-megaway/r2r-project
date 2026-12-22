"""
- is used to test cross-node signal transtask.
"""

from r2r_python import PrimitiveBase
import time

class SignalConsumer(PrimitiveBase):
    """
    Signal consumers: Wait for and receive test signals
    """

    def execute(self, params):
        self.log_info("SignalConsumer started")

        # Get Parameters
        signal_name = params.get("signal_name", "test_signal")
        expected_count = params.get("expected_count", 1)
        timeout_ms = params.get("timeout_ms", 5000)

        self.log_info(f"Waiting for {expected_count} '{signal_name}' signals (timeout: {timeout_ms}ms)")

        received_signals = []
        start_time = time.time()

        # Waiting for reception.
        for i in range(expected_count):
            self.log_info(f"Waiting for signal {i+1}/{expected_count}...")

            signal_data = self.wait_signal(signal_name, timeout_ms)

            if signal_data is None:
                self.log_error(f"Timeout waiting for signal {i+1}/{expected_count}")
                return {
                    "success": False,
                    "error": f"Timeout after receiving {i} signals",
                    "received_count": i,
                    "expected_count": expected_count,
                    "signals": received_signals
                }

            self.log_info(f"Received signal {i+1}/{expected_count}: {signal_data}")
            received_signals.append(signal_data)

        elapsed_ms = (time.time() - start_time) * 1000

        self.log_info(f"Successfully received all {expected_count} signals in {elapsed_ms:.2f}ms")

        return {
            "success": True,
            "received_count": expected_count,
            "elapsed_ms": elapsed_ms,
            "signals": received_signals
        }
