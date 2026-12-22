"""Deterministic, hardware-free inference backend for the example package."""
from __future__ import annotations

import copy
import hashlib
import json
import math
import os
import re
import time
import uuid
from pathlib import Path
from typing import Any, Dict, List, Mapping

_ID = re.compile(r"^[A-Za-z0-9_-]{1,64}$")
_MAX_ALGORITHMS = 32


class InferenceConfigError(ValueError):
    """Invalid model/algorithm configuration."""


class InferenceInputError(ValueError):
    """Invalid invocation payload."""


def _safe_id(value: Any, field: str) -> str:
    if not isinstance(value, str) or not _ID.fullmatch(value):
        raise InferenceConfigError("%s must match [A-Za-z0-9_-]{1,64}" % field)
    return value


def _relative_asset(package_dir: Path, value: Any) -> Path:
    if not isinstance(value, str) or not value.strip():
        raise InferenceConfigError("weights_asset must be a non-empty package-relative path")
    rel = Path(value)
    if rel.is_absolute() or ".." in rel.parts:
        raise InferenceConfigError("weights_asset must stay inside the primitive package")
    base = package_dir.resolve()
    path = (base / rel).resolve()
    if path != base and base not in path.parents:
        raise InferenceConfigError("weights_asset escapes the primitive package")
    if not path.is_file():
        raise InferenceConfigError("simulated weights asset not found: %s" % value)
    return path


def load_algorithms(package_dir: Path, descriptors: Any, cancelled=lambda: False) -> Dict[str, dict]:
    """Validate descriptors and load each small JSON mock-weight asset once."""
    if not isinstance(descriptors, list) or not descriptors:
        raise InferenceConfigError("algorithms must be a non-empty list")
    if len(descriptors) > _MAX_ALGORITHMS:
        raise InferenceConfigError("algorithms may contain at most %d entries" % _MAX_ALGORITHMS)

    try:
        descriptor_bytes = json.dumps(descriptors, ensure_ascii=False, allow_nan=False).encode("utf-8")
    except (TypeError, ValueError):
        raise InferenceConfigError("algorithm descriptors must contain finite JSON values")
    if len(descriptor_bytes) > 16384:
        raise InferenceConfigError("algorithm descriptors exceed 16 KiB control-plane budget")
    loaded: Dict[str, dict] = {}
    for index, descriptor in enumerate(descriptors):
        cancellable_delay(0, cancelled)
        prefix = "algorithms[%d]" % index
        if not isinstance(descriptor, dict):
            raise InferenceConfigError(prefix + " must be an object")
        required = {"id", "description", "version", "input_format", "output_format", "weights_asset"}
        missing = sorted(required - set(descriptor))
        if missing:
            raise InferenceConfigError("%s missing: %s" % (prefix, ", ".join(missing)))
        algorithm_id = _safe_id(descriptor["id"], prefix + ".id")
        if algorithm_id in loaded:
            raise InferenceConfigError("duplicate algorithm id: " + algorithm_id)
        for field in ("description", "version", "input_format", "output_format"):
            if (not isinstance(descriptor[field], str) or not descriptor[field].strip()
                    or len(descriptor[field]) > 512):
                raise InferenceConfigError(prefix + "." + field + " must be a non-empty string of at most 512 characters")
        if descriptor["input_format"] != "r2r.features.v1":
            raise InferenceConfigError(prefix + ".input_format must be r2r.features.v1 in this simulator")
        if descriptor["output_format"] != "r2r.anomaly.v1":
            raise InferenceConfigError(prefix + ".output_format must be r2r.anomaly.v1 in this simulator")

        if len(descriptor["version"].encode("utf-8")) > 64:
            raise InferenceConfigError(prefix + ".version must be at most 64 UTF-8 bytes")
        path = _relative_asset(package_dir, descriptor["weights_asset"])
        try:
            with path.open("rb") as stream:
                raw_weights = stream.read(65537)
            if len(raw_weights) > 65536:
                raise ValueError("mock weight asset exceeds 64 KiB")
            weights = json.loads(raw_weights.decode("utf-8"))
        except (OSError, ValueError) as exc:
            raise InferenceConfigError("cannot load simulated weights for %s (%s)" % (algorithm_id, type(exc).__name__))
        _validate_weights(algorithm_id, weights)
        loaded[algorithm_id] = {
            "descriptor": copy.deepcopy(descriptor),
            "weights": weights,
            "weights_sha256": hashlib.sha256(raw_weights).hexdigest(),
            "inference_count": 0,
        }
    return loaded


def _finite_number(value):
    try:
        return type(value) in (int, float) and math.isfinite(value)
    except (OverflowError, TypeError):
        return False


def _validate_weights(algorithm_id: str, weights: Any) -> None:
    if not isinstance(weights, dict):
        raise InferenceConfigError("mock weights for %s must be a JSON object" % algorithm_id)
    if weights.get("simulation_only") is not True:
        raise InferenceConfigError("mock weights must explicitly declare simulation_only=true")
    for field in ("feature", "unit", "severity"):
        if not isinstance(weights.get(field), str) or not 1 <= len(weights[field]) <= 64:
            raise InferenceConfigError("mock weights for %s require string %s" % (algorithm_id, field))
    for field in ("baseline", "scale", "anomaly_threshold"):
        value = weights.get(field)
        if not _finite_number(value):
            raise InferenceConfigError("mock weights for %s require finite numeric %s" % (algorithm_id, field))
    if weights["scale"] <= 0 or not 0 <= weights["anomaly_threshold"] <= 1:
        raise InferenceConfigError("mock weights for %s have invalid scale/threshold" % algorithm_id)


def describe_algorithms(loaded: Mapping[str, dict]) -> List[dict]:
    return [
        {
            "id": algorithm_id,
            "description": model["descriptor"]["description"],
            "version": model["descriptor"]["version"],
            "input_format": model["descriptor"]["input_format"],
            "output_format": model["descriptor"]["output_format"],
            "weights_sha256": model["weights_sha256"],
            "inference_count": model["inference_count"],
            "simulated": True,
        }
        for algorithm_id, model in loaded.items()
    ]


def infer_one(algorithm_id: str, model: dict, observation: Any, metadata: Mapping[str, Any]) -> dict:
    if not isinstance(observation, dict) or not isinstance(observation.get("features"), dict):
        raise InferenceInputError("observation.features must be an object of numeric measurements")
    weights = model["weights"]
    feature = weights["feature"]
    if feature not in observation["features"]:
        raise InferenceInputError("algorithm %s requires feature '%s'" % (algorithm_id, feature))
    value = observation["features"][feature]
    if not _finite_number(value):
        raise InferenceInputError("observation.features.%s must be a finite number" % feature)

    # This is intentionally a simple deterministic scoring rule, not a trained model.
    score = min(1.0, abs(float(value) - float(weights["baseline"])) * float(weights["scale"]))
    threshold = float(weights["anomaly_threshold"])
    anomaly = score >= threshold
    result = {
        "schema_version": "r2r.anomaly.v1",
        "algorithm_id": algorithm_id,
        "algorithm_version": model["descriptor"]["version"],
        "simulated": True,
        "anomaly": anomaly,
        "score": round(score, 6),
        "threshold": threshold,
        "severity": weights["severity"] if anomaly else "none",
        "finding": {
            "feature": feature,
            "value": float(value),
            "baseline": float(weights["baseline"]),
            "unit": weights["unit"],
        },
        "evidence": dict(metadata),
    }
    model["inference_count"] += 1
    return result


class InferenceCancelled(Exception):
    """Cooperative cancellation while loading or simulating inference."""


def cancellable_delay(delay_ms, cancelled):
    deadline = time.monotonic() + delay_ms / 1000.0
    while True:
        if cancelled():
            raise InferenceCancelled("inference cancelled")
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return
        time.sleep(min(.02, remaining))


class InferenceEngine:
    """Own loaded models for one resident primitive instance, process serial calls."""
    def __init__(self, package_dir, descriptors, delay_ms=30, cancelled=lambda: False):
        if type(delay_ms) is not int or not 0 <= delay_ms <= 5000:
            raise InferenceConfigError("simulation_delay_ms must be an integer in 0..5000")
        self.cancelled = cancelled
        cancellable_delay(0, cancelled)
        self.models = load_algorithms(package_dir, descriptors, cancelled=cancelled)
        self.delay_ms = delay_ms
        self.load_id = uuid.uuid4().hex
        self.loaded_at_unix_ms = time.time_ns() // 1000000
        self.pid = os.getpid()

    def snapshot(self):
        return {"load_id": self.load_id, "load_count": 1, "worker_pid": self.pid,
                "loaded_at_unix_ms": self.loaded_at_unix_ms}

    def invoke(self, payload):
        cancellable_delay(0, self.cancelled)
        if not isinstance(payload, dict):
            raise InferenceInputError("operation payload must be an object")
        action = payload.get("action", "infer")
        if action == "list_algorithms":
            return {"ok": True, "simulated": True, "algorithms": describe_algorithms(self.models),
                    "runtime": self.snapshot()}
        if action != "infer":
            raise InferenceInputError("action must be 'infer' or 'list_algorithms'")
        ids = payload.get("algorithm_ids", list(self.models))
        if (not isinstance(ids, list) or not ids or len(ids) > _MAX_ALGORITHMS
                or any(not isinstance(item, str) for item in ids)):
            raise InferenceInputError("algorithm_ids must be a non-empty list of up to 32 ids")
        if len(set(ids)) != len(ids):
            raise InferenceInputError("algorithm_ids must not contain duplicates")
        unknown = [item for item in ids if item not in self.models]
        if unknown:
            raise InferenceInputError("unknown algorithm id(s): " + ", ".join(unknown))
        observation = payload.get("observation")
        metadata = payload.get("metadata", {})
        if not isinstance(metadata, dict):
            raise InferenceInputError("metadata must be an object")
        try:
            raw_metadata = json.dumps(metadata, ensure_ascii=False, allow_nan=False).encode("utf-8")
        except (TypeError, ValueError):
            raise InferenceInputError("metadata must contain finite JSON values")
        if len(raw_metadata) > 1024:
            raise InferenceInputError("metadata exceeds 1 KiB")
        # Validate every selected input before executing the first model. Invalid
        # requests must not partly increment counters or incur simulation work.
        if (not isinstance(observation, dict) or observation.get("schema_version") != "r2r.features.v1"
                or not isinstance(observation.get("features"), dict)):
            raise InferenceInputError("observation requires schema_version=r2r.features.v1 and features object")
        for item in ids:
            feature = self.models[item]["weights"]["feature"]
            value = observation["features"].get(feature)
            if not _finite_number(value):
                raise InferenceInputError("algorithm %s requires finite numeric feature '%s'" % (item, feature))
        results = []
        for item in ids:
            cancellable_delay(self.delay_ms, self.cancelled)
            results.append(infer_one(item, self.models[item], observation, metadata))
        return {"schema_version": "r2r.inference_response.v1", "ok": True, "simulated": True,
                "algorithm_count": len(results),
                "anomaly_count": sum(1 for item in results if item["anomaly"]),
                "results": results, "runtime": self.snapshot()}

    def close(self):
        # A real backend releases model/device resources here.
        self.models.clear()
