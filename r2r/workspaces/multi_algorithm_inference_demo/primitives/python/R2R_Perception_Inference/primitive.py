"""Resident YOLOv8 inference with explicit simulated, ONNX and RKNN modes."""
import r2r
from r2r import R2RPrimitiveBase
from r2r.operations import OperationEndpoint

from .simulator import InferenceCancelled, InferenceEngine, InferenceInputError


@r2r.primitive(
    name="R2R.Perception.Inference",
    version="0.3.0",
    author="R2R Example",
    cost=0.1,
    spec={
        "resident": True,
        "operation_protocol": "r2r.operation.v1",
        "summary": "常驻推理：支持 YOLOv8 ONNX CPU 和 RK3588 RKNN，模拟后端用于协议回归",
        "args": [
            {"name": "backend", "type": "string", "default": "SIMULATED", "summary": "SIMULATED, YOLOV8_ONNX or YOLOV8_MULTI; trusted runtime only"},
            {"name": "algorithms", "type": "array", "required": True,
             "summary": "算法对象列表：id/description/version/input_format/output_format/weights_asset"},
            {"name": "simulation_delay_ms", "type": "int", "default": 30,
             "summary": "单算法模拟耗时，0..5000 毫秒"},
        ],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
    },
)
class MultiAlgorithmInference(R2RPrimitiveBase):
    def execute(self):
        engine = None
        backend = self.params.get("backend", "SIMULATED")
        simulated = backend == "SIMULATED"
        try:
            # Use the existing endpoint while preserving an explicit owner loop.
            # Its context manager reports initialization/transport faults.
            with OperationEndpoint(self) as ops:
                if backend not in ("SIMULATED", "YOLOV8_ONNX", "YOLOV8_MULTI"):
                    raise ValueError("Unsupported inference backend")
                if not simulated:
                    from .yolov8 import YoloV8Engine, VisionInputError
                    Engine = YoloV8Engine
                else:
                    Engine = InferenceEngine
                    VisionInputError = InferenceInputError
                engine = Engine(
                    self.package_dir, self.params.get("algorithms"),
                    self.params.get("simulation_delay_ms", 30), r2r.is_cancelled,
                )
                self.logger.info("模拟模型已全部加载" if simulated else "YOLOv8 模型已实际加载", algorithm_ids=list(engine.models),
                                 load_id=engine.load_id)
                ops.ready()
                while not r2r.is_cancelled():
                    request = ops.next_request()
                    if request is None:
                        continue
                    try:
                        data = engine.invoke(request["payload"])
                    except (InferenceInputError, VisionInputError) as exc:
                        # An expected validation rejection leaves the loaded resource
                        # usable. Current OperationPipeline poisons a chain on FAIL;
                        # report a completed validation with an explicit application error.
                        ops.complete(request, message="inference input rejected", data={
                            "schema_version": "r2r.inference_response.v1", "ok": False,
                            "simulated": simulated, "error": {"code": "INVALID_INPUT", "message": str(exc)},
                            "runtime": engine.snapshot(),
                        })
                    except InferenceCancelled:
                        ops.fail(request, message="inference cancelled",
                                 data={"simulated": simulated, "error_code": "CANCELLED"})
                        break
                    else:
                        # Detection of an anomaly is successful inference.
                        ops.complete(request, data=data, message="simulated inference completed" if simulated else "YOLOv8 inference completed")
            return self.create_result(True, "inference service stopped")
        except InferenceCancelled:
            return self.create_result(True, "cancelled before resource readiness")
        finally:
            if engine is not None:
                engine.close()


UserPrimitive = MultiAlgorithmInference
