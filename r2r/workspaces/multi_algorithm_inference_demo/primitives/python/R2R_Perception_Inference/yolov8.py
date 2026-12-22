"""CPU YOLOv8 ONNX detector with bounded, hash-bound inline image input.

No network, filesystem image paths, pickle loading, shell, ROS or motion calls.
The ONNX file comes from a verified, immutable algorithm release directory.
"""

from __future__ import annotations

import base64
import hashlib
import io
import math
import os
from pathlib import Path
import time
import uuid

import numpy as np
from .analytics import VisualAnalytics
from .contract import capabilities, scene

INPUT_SCHEMA = "linconav.image-inline.v1"
MAX_IMAGE_BYTES = 24 * 1024
MAX_PIXELS = 16 * 1024 * 1024


class VisionConfigError(ValueError):
    pass


class VisionInputError(ValueError):
    pass


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def decode_image(observation):
    from PIL import Image, UnidentifiedImageError

    if (
        not isinstance(observation, dict)
        or observation.get("schema_version") != INPUT_SCHEMA
    ):
        raise VisionInputError("Expected " + INPUT_SCHEMA)
    if set(observation) != {"schema_version", "mime", "image_base64", "sha256"}:
        raise VisionInputError("Unsupported image input fields")
    encoded = observation.get("image_base64")
    if not isinstance(encoded, str) or not 0 < len(encoded) <= 4 * (
        (MAX_IMAGE_BYTES + 2) // 3
    ):
        raise VisionInputError("Image exceeds 24 KiB operation input budget")
    try:
        raw = base64.b64decode(encoded, validate=True)
    except (ValueError, TypeError):
        raise VisionInputError("Invalid base64 image") from None
    if not raw or len(raw) > MAX_IMAGE_BYTES:
        raise VisionInputError("Invalid image size")
    digest = hashlib.sha256(raw).hexdigest()
    if observation.get("sha256") != digest:
        raise VisionInputError("Image SHA256 mismatch")
    if observation.get("mime") not in {"image/jpeg", "image/png"}:
        raise VisionInputError("Only JPEG and PNG are accepted")
    try:
        with Image.open(io.BytesIO(raw)) as image:
            if (image.format, observation["mime"]) not in {
                ("JPEG", "image/jpeg"),
                ("PNG", "image/png"),
            }:
                raise VisionInputError("Image MIME mismatch")
            width, height = image.size
            if (
                not 0 < width * height <= MAX_PIXELS
                or getattr(image, "n_frames", 1) != 1
            ):
                raise VisionInputError("Image dimensions or frame count not supported")
            image.load()
            return np.asarray(image.convert("RGB")), digest
    except (UnidentifiedImageError, OSError, Image.DecompressionBombError):
        raise VisionInputError("Image cannot be decoded") from None


def preprocess(image, size):
    from PIL import Image

    height, width = image.shape[:2]
    ratio = min(size / height, size / width)
    resized_width, resized_height = round(width * ratio), round(height * ratio)
    left = round((size - resized_width) / 2 - 0.1)
    top = round((size - resized_height) / 2 - 0.1)
    canvas = Image.new("RGB", (size, size), (114, 114, 114))
    canvas.paste(
        Image.fromarray(image).resize(
            (resized_width, resized_height), Image.Resampling.BILINEAR
        ),
        (left, top),
    )
    tensor = np.asarray(canvas, dtype=np.float32).transpose(2, 0, 1)[None] / 255.0
    return np.ascontiguousarray(tensor), ratio, left, top


def nms(boxes, scores, classes, threshold, limit):
    order = np.argsort(-scores, kind="stable")[:3000]
    chosen = []
    while len(order) and len(chosen) < limit:
        first = int(order[0])
        chosen.append(first)
        rest = order[1:]
        if not len(rest):
            break
        low = np.maximum(boxes[first, :2], boxes[rest, :2])
        high = np.minimum(boxes[first, 2:], boxes[rest, 2:])
        overlap = np.maximum(high - low, 0).prod(axis=1)
        areas = np.maximum(boxes[:, 2:] - boxes[:, :2], 0).prod(axis=1)
        iou = overlap / np.maximum(areas[first] + areas[rest] - overlap, 1e-9)
        order = rest[(classes[rest] != classes[first]) | (iou <= threshold)]
    return chosen


def external_tensor_data(message, onnx):
    """Reject external reads, including nested graph and Constant attributes."""
    if isinstance(message, onnx.TensorProto):
        return message.data_location == onnx.TensorProto.EXTERNAL or bool(
            message.external_data
        )
    for field, value in message.ListFields():
        if field.type != field.TYPE_MESSAGE:
            continue
        if field.label == field.LABEL_REPEATED:
            if any(external_tensor_data(item, onnx) for item in value):
                return True
        elif external_tensor_data(value, onnx):
            return True
    return False


class YoloV8Engine:
    """One ONNX session per distinct verified weights file, reused across requests."""

    def __init__(self, package_dir, descriptors, delay_ms=0, cancelled=lambda: False):
        import onnxruntime as ort
        import onnx

        if not isinstance(descriptors, list) or not 1 <= len(descriptors) <= 8:
            raise VisionConfigError("Expected 1..8 algorithms")
        self.cancelled = cancelled
        self.models = {}
        self.analytics = VisualAnalytics()
        self.load_id = uuid.uuid4().hex
        self.loaded_at = time.time_ns() // 1000000
        sessions = {}
        for descriptor in descriptors:
            required = {
                "id",
                "version",
                "input_format",
                "output_format",
                "weights_sha256",
                "labels",
                "classes",
                "confidence",
                "iou",
                "input_size",
            }
            if not isinstance(descriptor, dict) or required - descriptor.keys():
                raise VisionConfigError("Incomplete trusted model descriptor")
            algorithm_id = descriptor["id"]
            if (
                not isinstance(algorithm_id, str)
                or not algorithm_id
                or algorithm_id in self.models
            ):
                raise VisionConfigError("Invalid/duplicate algorithm id")
            if descriptor["input_format"] != INPUT_SCHEMA or descriptor[
                "output_format"
            ] not in ("linconav.detection.v1", "linconav.vision.v2"):
                raise VisionConfigError("Unsupported vision IO schema")
            if "weights_asset" in descriptor and "weights_path" not in descriptor:
                relative = Path(descriptor["weights_asset"])
                base = Path(package_dir).resolve()
                if relative.is_absolute() or ".." in relative.parts:
                    raise VisionConfigError(
                        "Package weights must stay inside the primitive"
                    )
                path = (base / relative).resolve(strict=True)
                if base not in path.parents:
                    raise VisionConfigError("Package weights escape the primitive")
            else:
                path = Path(descriptor.get("weights_path", ""))
            if not path.is_absolute() or path.is_symlink() or not path.is_file():
                raise VisionConfigError(
                    "Trusted weights must be an absolute regular file"
                )
            if sha256(path) != descriptor["weights_sha256"]:
                raise VisionConfigError("Weights SHA256 mismatch")
            visual = descriptor.get("vision")
            if descriptor["output_format"] == "linconav.vision.v2":
                capabilities(visual)
            elif visual is not None:
                raise VisionConfigError("Visual modules require v2 output")
            labels = descriptor["labels"]
            classes = descriptor["classes"]
            if (
                not isinstance(labels, list)
                or not 1 <= len(labels) <= 1000
                or any(not isinstance(v, str) or not v for v in labels)
            ):
                raise VisionConfigError("Invalid labels")
            if (
                not isinstance(classes, list)
                or not classes
                or any(type(v) is not int or not 0 <= v < len(labels) for v in classes)
            ):
                raise VisionConfigError("Invalid class filter")
            if descriptor["input_size"] not in {320, 640}:
                raise VisionConfigError("Input size must be 320 or 640")
            for key in ("confidence", "iou"):
                value = descriptor[key]
                if (
                    type(value) not in {int, float}
                    or not math.isfinite(value)
                    or not 0 < value <= 1
                ):
                    raise VisionConfigError("Invalid detection threshold")
            if self.cancelled():
                raise VisionInputError("Cancelled while loading model")
            if path not in sessions:
                graph = onnx.load(str(path), load_external_data=False)
                if external_tensor_data(graph, onnx):
                    raise VisionConfigError("External ONNX assets are not supported")
                onnx.checker.check_model(graph)
                options = ort.SessionOptions()
                options.intra_op_num_threads = 2
                options.inter_op_num_threads = 1
                options.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
                session = ort.InferenceSession(
                    str(path), sess_options=options, providers=["CPUExecutionProvider"]
                )
                inputs, outputs = session.get_inputs(), session.get_outputs()
                expected_shape = [
                    1,
                    3,
                    descriptor["input_size"],
                    descriptor["input_size"],
                ]
                if (
                    len(inputs) != 1
                    or inputs[0].shape != expected_shape
                    or inputs[0].type != "tensor(float)"
                    or len(outputs) not in (1, 2)
                ):
                    raise VisionConfigError("Unsupported ONNX input/output contract")
                sessions[path] = session
            expected_outputs = (
                2 if visual and visual["mode"] == "INSTANCE_SEGMENT" else 1
            )
            if len(sessions[path].get_outputs()) != expected_outputs:
                raise VisionConfigError(
                    "ONNX outputs do not match selected visual adapter"
                )
            self.models[algorithm_id] = {
                "descriptor": dict(descriptor),
                "session": sessions[path],
                "count": 0,
            }

    def snapshot(self):
        return {
            "load_id": self.load_id,
            "load_count": 1,
            "worker_pid": os.getpid(),
            "loaded_at_unix_ms": self.loaded_at,
            "backend": "onnxruntime-cpu",
            "primitive_id": "R2R.Perception.Inference",
            "primitive_version": "0.3.0",
            "r2r_api": getattr(
                __import__("sys").modules.get("r2r"), "__version__", None
            ),
        }

    def invoke(self, payload):
        from copy import deepcopy

        prior = deepcopy(self.analytics.streams)
        try:
            result = self._invoke(payload)
            import json

            if (
                len(json.dumps(result, separators=(",", ":"), allow_nan=False).encode())
                > 60000
            ):
                raise VisionInputError(
                    "Inference result exceeds operation transport budget"
                )
            return result
        except Exception:
            self.analytics.streams = prior
            raise

    def _invoke(self, payload):
        if not isinstance(payload, dict):
            raise VisionInputError("Operation payload must be an object")
        action = payload.get("action", "infer")
        if action == "list_algorithms":
            return {
                "ok": True,
                "simulated": False,
                "algorithms": [
                    {
                        "id": key,
                        "version": model["descriptor"]["version"],
                        "weights_sha256": model["descriptor"]["weights_sha256"],
                        "simulated": False,
                        "inference_count": model["count"],
                        **(
                            {"vision": model["descriptor"]["vision"]}
                            if model["descriptor"].get("vision")
                            else {}
                        ),
                    }
                    for key, model in self.models.items()
                ],
                "runtime": self.snapshot(),
            }
        if action == "reset_stream":
            sid = payload.get("streamId")
            from .contract import identity

            if not identity(sid):
                raise VisionInputError("Invalid stream id")
            self.analytics.reset(sid)
            return {"ok": True, "simulated": False, "runtime": self.snapshot()}
        if action != "infer":
            raise VisionInputError("Unsupported action")
        ids = payload.get("algorithm_ids", list(self.models))
        if (
            not isinstance(ids, list)
            or not ids
            or len(ids) > 8
            or any(not isinstance(k, str) or k not in self.models for k in ids)
            or len(set(ids)) != len(ids)
        ):
            raise VisionInputError("Invalid algorithm selection")
        for key in ids:
            visual = self.models[key]["descriptor"].get("vision")
            if visual:
                if not isinstance(payload.get("analysis"), dict):
                    raise VisionInputError(
                        "Visual v2 requires a structured analysis request"
                    )
                try:
                    scene((payload.get("analysis") or {}).get("scene"), visual)
                except ValueError as exc:
                    raise VisionInputError(str(exc)) from exc
        image, image_sha = decode_image(payload.get("observation"))
        height, width = image.shape[:2]
        results, predictions = [], {}
        for algorithm_id in ids:
            if self.cancelled():
                raise VisionInputError("Inference cancelled")
            model = self.models[algorithm_id]
            spec, session = model["descriptor"], model["session"]
            cache_key = (id(session), spec["input_size"])
            if cache_key not in predictions:
                tensor, ratio, left, top = preprocess(image, spec["input_size"])
                outputs = session.run(None, {session.get_inputs()[0].name: tensor})
                raw = np.asarray(outputs[0])
                proto = np.asarray(outputs[1]) if len(outputs) == 2 else None
                channels = (
                    proto.shape[1] if proto is not None and proto.ndim == 4 else 0
                )
                if (
                    raw.ndim != 3
                    or raw.shape[0] != 1
                    or raw.shape[1] != 4 + len(spec["labels"]) + channels
                    or not np.isfinite(raw).all()
                    or (
                        proto is not None
                        and (
                            proto.ndim != 4
                            or proto.shape[0] != 1
                            or channels != 32
                            or not np.isfinite(proto).all()
                        )
                    )
                ):
                    raise VisionConfigError(
                        "Unexpected YOLOv8 detection/segmentation output"
                    )
                predictions[cache_key] = (raw[0].T, ratio, left, top, proto)
            prediction, ratio, left, top, proto = predictions[cache_key]
            class_ids = prediction[:, 4 : 4 + len(spec["labels"])].argmax(axis=1)
            scores = prediction[np.arange(len(prediction)), 4 + class_ids]
            mask = (scores >= spec["confidence"]) & np.isin(class_ids, spec["classes"])
            rows, scores, class_ids = prediction[mask], scores[mask], class_ids[mask]
            boxes = np.empty((len(rows), 4), dtype=np.float32)
            boxes[:, :2] = rows[:, :2] - rows[:, 2:4] / 2
            boxes[:, 2:] = rows[:, :2] + rows[:, 2:4] / 2
            boxes[:, [0, 2]] = np.clip((boxes[:, [0, 2]] - left) / ratio, 0, width)
            boxes[:, [1, 3]] = np.clip((boxes[:, [1, 3]] - top) / ratio, 0, height)
            object_limit = 10 if proto is not None else 100
            keep = nms(boxes, scores, class_ids, spec["iou"], object_limit + 1)
            if len(keep) > object_limit:
                raise VisionInputError(
                    "Scene exceeds bounded object budget; cannot report a reliable count"
                )
            detections = []
            for index in keep:
                x1, y1, x2, y2 = map(float, boxes[index])
                if x2 <= x1 or y2 <= y1:
                    continue
                detections.append(
                    {
                        "class_id": int(class_ids[index]),
                        "label": spec["labels"][int(class_ids[index])],
                        "confidence": float(scores[index]),
                        "box": {
                            "x": x1 / width,
                            "y": y1 / height,
                            "width": min((x2 - x1) / width, 1.0 - x1 / width),
                            "height": min((y2 - y1) / height, 1.0 - y1 / height),
                        },
                    }
                )
                if proto is not None:
                    # Decode prototype mask, undo letterbox, then bounded 32x32 RLE.
                    from PIL import Image

                    logits = rows[index, 4 + len(spec["labels"]) :] @ proto[0].reshape(
                        32, -1
                    )
                    logits = logits.reshape(proto.shape[2:])
                    full = np.asarray(
                        Image.fromarray(logits).resize(
                            (spec["input_size"], spec["input_size"]),
                            Image.Resampling.BILINEAR,
                        )
                    )
                    crop = full[
                        top : top + round(height * ratio),
                        left : left + round(width * ratio),
                    ]
                    mask_image = (
                        np.asarray(
                            Image.fromarray(crop).resize(
                                (32, 32), Image.Resampling.BILINEAR
                            )
                        )
                        > 0
                    )
                    yy, xx = np.mgrid[0:32, 0:32]
                    mask_image &= (
                        ((xx + 0.5) / 32 >= x1 / width)
                        & ((xx + 0.5) / 32 <= x2 / width)
                        & ((yy + 0.5) / 32 >= y1 / height)
                        & ((yy + 0.5) / 32 <= y2 / height)
                    )
                    counts = []
                    last = False
                    run = 0
                    for bit in mask_image.ravel():
                        if bool(bit) == last:
                            run += 1
                        else:
                            counts.append(run)
                            run = 1
                            last = bool(bit)
                    counts.append(run)
                    detections[-1]["mask"] = {
                        "encoding": "RLE",
                        "width": 32,
                        "height": 32,
                        "counts": counts,
                    }
            score = max((v["confidence"] for v in detections), default=0.0)
            result = {
                "algorithm_id": algorithm_id,
                "algorithm_version": spec["version"],
                "model_sha256": spec["weights_sha256"],
                "simulated": False,
                "anomaly": bool(detections),
                "label": spec.get("label", algorithm_id),
                "score": score,
                "threshold": spec["confidence"],
                "confidence": score if detections else None,
                "severity": "medium" if detections else "none",
                "boxes": [v["box"] for v in detections],
                "measurements": [
                    {
                        "name": "detection_count",
                        "value": len(detections),
                        "unit": "count",
                    }
                ],
                "detections": detections,
                "image_sha256": image_sha,
            }
            if spec.get("vision"):
                analysis = payload.get("analysis")
                if analysis is None:
                    raise VisionInputError(
                        "Visual v2 requires analysis scene and stream provenance"
                    )
                try:
                    visual = self.analytics.process(
                        algorithm_id, spec["vision"], detections, analysis
                    )
                except ValueError as exc:
                    raise VisionInputError(str(exc)) from exc
                result["vision"] = visual
                result["anomaly"] = (
                    any(r["alarming"] for r in visual["regions"])
                    if visual["regions"]
                    else bool(detections)
                )
                result["severity"] = "medium" if result["anomaly"] else "none"
                result["measurements"] += [
                    {
                        "name": r["regionId"] + "_count",
                        "value": r["count"],
                        "unit": "count",
                    }
                    for r in visual["regions"]
                ]
            model["count"] += 1
            results.append(result)
        return {
            "schema_version": "r2r.inference_response.v1",
            "ok": True,
            "simulated": False,
            "results": results,
            "runtime": self.snapshot(),
        }

    def close(self):
        self.models.clear()
