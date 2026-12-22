"""Deterministic image + observation producer for milestone integration tests."""
import json
import os
import struct
import time
import uuid
import zlib

import r2r
from r2r import R2RPrimitiveBase


def png_1x1(rgb=(0, 200, 0)):
    raw = b"\x00" + bytes(rgb)
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


@r2r.primitive(name="R2R.Test.ImageObservation", cost=0.1, spec={
    "summary": "Produce a deterministic PNG and matching observation metadata",
    "args": [{"name": "artifact_dir", "type": "string", "required": True},
             {"name": "stage_id", "type": "string", "default": "green_marker"},
             {"name": "fault", "type": "string", "default": "none"}],
    "inputs": [],
    "outputs": [{"name": "frame", "type": "r2r_msgs/msg/Bytes", "method": "rpc", "required": True},
                {"name": "capture", "type": "r2r_msgs/msg/Json", "method": "rpc", "required": True}],
    "waits": [],
    "emits": [{"name": "captured", "summary": "Image and observation are available"}],
}, version="0.1.0", author="R2R Team")
class R2R_Test_ImageObservation(R2RPrimitiveBase):
    def execute(self):
        image = png_1x1()
        captured_ms = time.time_ns() // 1_000_000
        observation = {
            "schema_version": "r2r.observation.v1", "observation_id": "obs_" + uuid.uuid4().hex,
            "stage_id": self.params.get("stage_id", "green_marker"), "camera_id": "test-camera",
            "captured_at_unix_ms": captured_ms,
            "image_sha256": __import__("hashlib").sha256(image).hexdigest(),
        }
        fault = self.params.get("fault", "none")
        if fault == "stale": observation["captured_at_unix_ms"] -= 120_000
        if fault == "future": observation["captured_at_unix_ms"] += 120_000
        if fault == "wrong_hash": observation["image_sha256"] = "0" * 64
        if fault == "wrong_stage": observation["stage_id"] = "another_stage"
        if fault == "invalid_image": image = b"not an image"
        if fault == "missing_image": image = b""
        artifact_dir = self.params["artifact_dir"]
        os.makedirs(artifact_dir, exist_ok=True)
        with open(os.path.join(artifact_dir, "captured-observation.json"), "w") as f:
            json.dump(observation, f, indent=2)
        self.add_return_blob(image, name="frame.png", mime_type="image/png", port="frame")
        self.add_return_blob(json.dumps(observation).encode(), name="observation.json", mime_type="application/json", port="capture")
        self.emit_signal("captured", {"observation_id": observation["observation_id"], "stage_id": observation["stage_id"]})
        return self.create_result(True, "image observation captured")


UserPrimitive = R2R_Test_ImageObservation
