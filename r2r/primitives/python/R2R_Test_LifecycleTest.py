"""
Test primitive life cycle management

Function:
- Simulates the time-consuming initialization process (e.g. loading of models)
- authentication instance reuse
- Validation of health check-ups
- Validation Resource Cleaning
"""

import time
import logging
from r2r.base import R2RPrimitiveBase
import r2r

logger = logging.getLogger(__name__)


@r2r.primitive(
    name="R2R.Test.LifecycleTest",
    cost=0.1,
    spec={
        "summary": "测试原语生命周期管理",
        "args": [
            {"name": "value", "type": "int", "default": 0, "summary": "测试值"}
        ],
        "inputs": [],
        "outputs": [
            {"name": "result", "type": "std_msgs/msg/Int64", "summary": "计算结果"}
        ]
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_LifecycleTest(R2RPrimitiveBase):
    """Test the primitive life cycle"""

    def __init__(self):
        super().__init__()
        self.logger = logging.getLogger(__name__)
        self.model = None
        self.init_count = 0
        self.execute_count = 0
        self.cleanup_count = 0
        self.healthy = True

    def init(self, config):
        """
        Initialization: Simulation Model Loading

        Args:
            config: Initialise Configuration
                -load_time: Simulate loading time (sec)
                -Model_name: Model name
        """
        load_time = config.get('load_time', 2.0)
        model_name = config.get('model_name', 'test-model')

        log_msg = f"[Lifecycle] Initializing with model={model_name}, load_time={load_time}s"
        self.logger.info(log_msg)
        print(log_msg, flush=True)

        # Simulate time-consuming model load
        time.sleep(load_time)

        # Simulate the loaded model.
        self.model = {
            'name': model_name,
            'loaded_at': time.time(),
            'multiplier': config.get('multiplier', 10)
        }

        self.init_count += 1
        log_msg = f"[Lifecycle] Initialized successfully (init_count={self.init_count})"
        self.logger.info(log_msg)
        print(log_msg, flush=True)

        return {
            "success": True,
            "message": f"Model {model_name} loaded",
            "metadata": {
                "init_count": self.init_count,
                "load_time": load_time
            }
        }

    def execute(self, params):
        """
        Implementation: use of loaded models

        Args:
            params:
                -value: Enter value
        """
        if self.model is None:
            raise RuntimeError("Model not initialized")

        value = params.get('value', 0)

        # Calculate using "models"
        result = value * self.model['multiplier']

        self.execute_count += 1
        log_msg = f"[Lifecycle] Execute: {value} * {self.model['multiplier']} = {result} (execute_count={self.execute_count})"
        self.logger.info(log_msg)
        print(log_msg, flush=True)

        return {
            "success": True,
            "data": {
                "result": result,
                "model_name": self.model['name'],
                "execute_count": self.execute_count,
                "init_count": self.init_count
            }
        }

    def cleanup(self):
        """Cleaning up resources"""
        self.logger.info(f"[Lifecycle] Cleaning up model {self.model['name'] if self.model else 'None'}")

        if self.model:
            del self.model
            self.model = None

        self.cleanup_count += 1
        self.logger.info(f"[Lifecycle] Cleanup complete (cleanup_count={self.cleanup_count})")

    def health_check(self):
        """Health screening"""
        # Check if the model still exists.
        is_healthy = self.model is not None and self.healthy

        if not is_healthy:
            self.logger.warning("[Lifecycle] Health check failed")

        return is_healthy


# Test entrance.
UserPrimitive = R2R_Test_LifecycleTest
