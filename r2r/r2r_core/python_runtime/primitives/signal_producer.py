"""
- is used to test the transtask of signals across the nodes.
"""

from r2r_python import PrimitiveBase
import time

class SignalProducer(PrimitiveBase):
    """
    Signal producer: send a test signal
    """

    @staticmethod
    def metadata():
        return {
            "primitive_name": "R2R.Test.SignalProducer",
            "version": "1.0.0",
            "description": "发出测试信号用于跨节点信号传递验证",
            "tags": ["test", "signal", "producer"],
            "input_schema": {
                "type": "object",
                "properties": {
                    "signal_name": {
                        "type": "string",
                        "description": "信号名称",
                        "default": "test_signal"
                    },
                    "count": {
                        "type": "integer",
                        "description": "发出信号的数量",
                        "default": 1
                    },
                    "delay_ms": {
                        "type": "integer",
                        "description": "信号间延迟（毫秒）",
                        "default": 100
                    }
                }
            },
            "output_schema": {
                "type": "object",
                "properties": {
                    "success": {"type": "boolean"},
                    "signals_emitted": {"type": "integer"},
                    "signal_name": {"type": "string"}
                }
            }
        }

    def execute(self, params):
        self.log_info("SignalProducer started")

        # Get Parameters
        signal_name = params.get("signal_name", "test_signal")
        signal_count = params.get("count", 1)
        delay_ms = params.get("delay_ms", 100)

        self.log_info(f"Will emit {signal_count} '{signal_name}' signals with {delay_ms}ms delay")

        # Sending multiple signals.
        for i in range(signal_count):
            signal_data = {
                "index": i,
                "timestamp": time.time(),
                "message": f"Signal {i+1}/{signal_count}"
            }

            self.log_info(f"Emitting signal {i+1}/{signal_count}: {signal_name}")
            self.emit_signal(signal_name, signal_data)

            if i < signal_count - 1:
                time.sleep(delay_ms / 1000.0)

        self.log_info(f"Successfully emitted {signal_count} signals")

        return {
            "success": True,
            "signals_emitted": signal_count,
            "signal_name": signal_name
        }
